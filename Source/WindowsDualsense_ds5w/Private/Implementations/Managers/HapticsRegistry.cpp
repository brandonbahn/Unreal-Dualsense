// Copyright (c) 2025 Rafael Valoto/Publisher. All rights reserved.
// Created for: WindowsDualsense_ds5w - Plugin to support DualSense controller on Windows.
// Planned Release Year: 2025

#include "Implementations/Managers/HapticsRegistry.h"
#include "API/SonyGamepadProxyHelpers.h"
#include "API/Types/SonyGamepadAudioSettings.h"
#include "Async/Async.h"
#include "AudioDevice.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Sound/SoundSubmix.h"
#if PLATFORM_WINDOWS
#include "Implementations/Platforms/Windows/WindowsDeviceInfo.h"
#elif PLATFORM_LINUX
#include "Implementations/Platforms/Commons/CommonsDeviceInfo.h"
#elif PLATFORM_MAC
#include "Implementations/Platforms/Mac/MacDeviceInfo.h"
#endif
#include "Misc/App.h"
#include "Runtime/Launch/Resources/Version.h"

TSharedPtr<FHapticsRegistry> FHapticsRegistry::Instance;

namespace
{
	/**
	 * Writes the DualSense audio-control bytes into the device's pending output report so
	 * the next HID write actually changes the firmware's audio routing. Per dualsensectl
	 * (main.c command_speaker, lines 721-752):
	 *
	 *   valid_flag0 |= 0x80   // AUDIO_CONTROL_ENABLE — without this, audio_flags is ignored
	 *   audio_flags  = ToAudioFlagsByte(Route)   // bits 4-5 = output path
	 *
	 * Transport-agnostic — works identically over USB (report 0x02) and Bluetooth (report 0x31)
	 * because both transports carry the same `common` payload at Output[1] and Output[7].
	 */
	void ApplyAudioControl(int32 DeviceId, EDualSenseAudioRoute Route)
	{
		using namespace SonyGamepadProxyHelpers;
		ISonyGamepad* Gamepad = GetGamepad(DeviceId);
		if (!Gamepad)
		{
			return;
		}
		// Only meaningful on USB. On Bluetooth, audio reaches the controller via the 0x32 HID
		// audio passthrough report (enabled by the 0x91 0x07 0xFE init sequence at startup) —
		// NOT via the USB Audio Class stream. Writing audio_flags=0x30 in the 0x31 BT output
		// report tells the firmware to expect UAC audio (which doesn't exist on BT), so it
		// stops accepting the 0x32 passthrough and no audio reaches the speaker.
		if (Gamepad->GetConnectionType() != EDSDeviceConnection::Usb)
		{
			return;
		}
		FDeviceContext* Ctx = Gamepad->GetMutableDeviceContext();
		if (!Ctx)
		{
			return;
		}
		// OR-in the AUDIO_CONTROL_ENABLE bit; preserve the other flag bits the plugin's
		// normal output-report stream needs (vibration, volumes, etc.).
		Ctx->Output.Feature.FeatureMode |= DualSenseAudioProtocol::kAudioControlEnableBit;
		Ctx->Output.Audio.Mode = DualSenseAudioProtocol::ToAudioFlagsByte(Route);
		UE_LOG(LogDualSense, Log,
			TEXT("[DualSense Audio] Controller %d route set: audio_flags=0x%02X, valid_flag0|=0x80."),
			DeviceId, Ctx->Output.Audio.Mode);
	}
}

FHapticsRegistry::~FHapticsRegistry()
{
	// Drop the ticker first so a late tick can't fire while we're tearing down.
	if (GameThreadTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(GameThreadTickerHandle);
		GameThreadTickerHandle.Reset();
	}

	// Unhook from world cleanup before we go away.
	if (WorldCleanupDelegateHandle.IsValid())
	{
		FWorldDelegates::OnWorldCleanup.Remove(WorldCleanupDelegateHandle);
		WorldCleanupDelegateHandle.Reset();
	}

	// During dylib unload on macOS, this dtor can run AFTER GEngine has been torn down.
	// Touching GEngine in that window segfaults — bail early if it's gone.
	if (!GEngine)
	{
		ControllerListeners.Empty();
		return;
	}

	RemoveAllListeners();
}

void FHapticsRegistry::Shutdown()
{
	if (Instance.IsValid())
	{
		if (Instance->GameThreadTickerHandle.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(Instance->GameThreadTickerHandle);
			Instance->GameThreadTickerHandle.Reset();
		}
		if (Instance->WorldCleanupDelegateHandle.IsValid())
		{
			FWorldDelegates::OnWorldCleanup.Remove(Instance->WorldCleanupDelegateHandle);
			Instance->WorldCleanupDelegateHandle.Reset();
		}
		Instance->RemoveAllListeners();
		Instance.Reset();
	}
}

bool FHapticsRegistry::HasListenerForDevice(int32 DeviceId) const
{
	return ControllerListeners.Contains(DeviceId);
}

void FHapticsRegistry::HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool /*bCleanupResources*/)
{
	// We only care about play sessions ending — editor world reloads / streaming sublevel
	// unloads / etc. fire OnWorldCleanup too, and we don't want to drop listeners then.
	if (!bSessionEnded || !World)
	{
		return;
	}

	// Only act on PIE worlds (and standalone game worlds). Skip editor / preview worlds.
	const EWorldType::Type WorldType = World->WorldType;
	if (WorldType != EWorldType::PIE && WorldType != EWorldType::Game)
	{
		return;
	}

	if (ControllerListeners.Num() == 0)
	{
		return;
	}

	UE_LOG(LogDualSense, Log,
		TEXT("[HapticsRegistry] World '%s' (type=%d) ending — clearing %d listener(s) so the next PIE registers fresh."),
		*World->GetName(), static_cast<int>(WorldType), ControllerListeners.Num());

	RemoveAllListeners();
}

TSharedPtr<FHapticsRegistry> FHapticsRegistry::Get()
{
	if (!Instance)
	{
		check(IsInGameThread());
		Instance = MakeShared<FHapticsRegistry>();

		Instance->GameThreadTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		    FTickerDelegate::CreateSP(Instance.Get(), &FHapticsRegistry::Tick));

		// Subscribe to world cleanup so we proactively tear down listeners when a PIE world
		// ends. Without this, the listener stays attached to a dying audio device and either
		// drains an empty queue forever or — if the editor's audio device is reused — keeps
		// pumping silent buffers through WriteHapticData. Either way, the user's next Register
		// call would also be operating on stale state.
		Instance->WorldCleanupDelegateHandle = FWorldDelegates::OnWorldCleanup.AddSP(
		    Instance.ToSharedRef(), &FHapticsRegistry::HandleWorldCleanup);
	}
	return Instance;
}

void FHapticsRegistry::CreateListenerForDevice(int32 DeviceId, USoundSubmix* Submix)
{
	CreateListenerForDevice(DeviceId, Submix, FSonyGamepadAudioSettings());
}

void FHapticsRegistry::CreateListenerForDevice(int32 DeviceId, USoundSubmix* Submix, const FSonyGamepadAudioSettings& Settings)
{
	if (!Submix)
	{
		UE_LOG(LogDualSense, Warning, TEXT("[CreateListenerForDevice] Submix is null — no-op."));
		return;
	}

	using namespace SonyGamepadProxyHelpers;
	ISonyGamepad* Gamepad = GetGamepad(DeviceId);
	if (!Gamepad)
	{
		UE_LOG(LogDualSense, Warning,
			TEXT("[CreateListenerForDevice] GetGamepad(%d) returned null — controller not bound to PlatformUser yet."),
			DeviceId);
		return;
	}
	UE_LOG(LogDualSense, Log,
		TEXT("[CreateListenerForDevice] DeviceId=%d, ConnectionType=%s"),
		DeviceId,
		Gamepad->GetConnectionType() == EDSDeviceConnection::Usb ? TEXT("USB") :
		Gamepad->GetConnectionType() == EDSDeviceConnection::Bluetooth ? TEXT("Bluetooth") : TEXT("Unrecognized"));

	const bool bIsUsb = Gamepad->GetConnectionType() == EDSDeviceConnection::Usb;

	// USB-only: open the miniaudio UAC playback device so PCM can be streamed to it.
	// On BT there's no UAC device — audio goes through HID report 0x32 in the listener.
	if (bIsUsb)
	{
		if (Gamepad->GetIGamepadHaptics())
		{
			FDeviceContext* Ctx = Gamepad->GetMutableDeviceContext();
			if (!Ctx->AudioContext || !Ctx->AudioContext->IsValid())
			{
				Ctx->AudioContext = std::make_shared<FAudioDeviceContext>();
#if PLATFORM_WINDOWS
				FWindowsDeviceInfo::InitializeAudioDevice(Ctx);
#elif PLATFORM_LINUX
				FCommonsDeviceInfo::InitializeAudioDevice(Ctx);
#elif PLATFORM_MAC
				FMacDeviceInfo::InitializeAudioDevice(Ctx);
#endif
			}

			// Apply non-default ring buffer size only when the user asked for one — the
			// platform InitializeAudioDevice opens at the default 1000ms.
			if (Ctx->AudioContext && Ctx->AudioContext->IsValid()
				&& Settings.UsbRingBufferMs != Ctx->AudioContext->BufferSizeMs)
			{
				Ctx->AudioContext->ReconfigureRingBuffer(Settings.UsbRingBufferMs);
			}
		}
	}

	// Send the firmware audio-control bytes via the next HID output report. Works for
	// both USB and BT (transport-agnostic per dualsensectl). Without this, even successful
	// PCM streaming on USB goes to a /dev/null route inside the firmware.
	ApplyAudioControl(DeviceId, Settings.Route);

	// If a listener already exists for this device, tear it down before creating a fresh one.
	// This handles the PIE-restart case: each PIE session creates a brand-new FAudioDevice,
	// destroying the previous one along with its submix-listener registrations. Our stored
	// listener becomes orphaned — pointing at a dead audio device that no longer renders
	// buffers — so we must re-attach to the current FAudioDevice every time Register is called.
	if (ControllerListeners.Contains(DeviceId))
	{
		UE_LOG(LogDualSense, Log,
			TEXT("[CreateListenerForDevice] Controller %d already has a listener — replacing (likely PIE restart)."),
			DeviceId);
		RemoveListenerForDevice(DeviceId);
	}

	const bool IsWireless = !bIsUsb;
	// On USB, hand the listener a direct reference to the AudioContext so it can write to
	// the miniaudio ring buffer from the Unreal audio thread (real-time, audio-rate paced),
	// bypassing the game-thread SPSC + consume detour. On BT the AudioContext is null and
	// the listener falls back to the HID-based audio passthrough via ConsumeHapticsQueue.
	std::shared_ptr<FAudioDeviceContext> ListenerAudioContext;
	if (bIsUsb)
	{
		if (FDeviceContext* Ctx = Gamepad->GetMutableDeviceContext())
		{
			ListenerAudioContext = Ctx->AudioContext;
		}
	}
	const TSharedPtr<FAudioHapticsListener> Listener = MakeShared<FAudioHapticsListener>(
		DeviceId, Submix, IsWireless, Settings, ListenerAudioContext);
	if (FAudioDeviceHandle AudioDevice = GEngine->GetActiveAudioDevice())
	{
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION > 3
		AudioDevice->RegisterSubmixBufferListener(Listener.ToSharedRef(), *Submix);
#else
		AudioDevice->RegisterSubmixBufferListener(Listener.Get(), Submix);
#endif

		UE_LOG(LogDualSense, Log, TEXT("Controller %d Listener %s"), DeviceId, *Submix->GetName());
		ControllerListeners.Add(DeviceId, Listener);
	}
}

void FHapticsRegistry::SetSettingsForDevice(int32 DeviceId, const FSonyGamepadAudioSettings& Settings)
{
	TSharedPtr<FAudioHapticsListener>* ExistingListener = ControllerListeners.Find(DeviceId);
	if (!ExistingListener || !ExistingListener->IsValid())
	{
		return;
	}

	(*ExistingListener)->SetSettings(Settings);

	// USB ring buffer size needs the AudioContext on the gamepad — not stored on the listener.
	using namespace SonyGamepadProxyHelpers;
	if (ISonyGamepad* Gamepad = GetGamepad(DeviceId))
	{
		if (Gamepad->GetConnectionType() == EDSDeviceConnection::Usb)
		{
			if (FDeviceContext* Ctx = Gamepad->GetMutableDeviceContext())
			{
				if (Ctx->AudioContext && Ctx->AudioContext->IsValid()
					&& Settings.UsbRingBufferMs != Ctx->AudioContext->BufferSizeMs)
				{
					Ctx->AudioContext->ReconfigureRingBuffer(Settings.UsbRingBufferMs);
				}
			}
		}
	}

	// Re-apply the firmware audio-control bytes in case the route changed.
	ApplyAudioControl(DeviceId, Settings.Route);
}

void FHapticsRegistry::SetGainForDevice(int32 DeviceId, float Gain)
{
	TSharedPtr<FAudioHapticsListener>* ExistingListener = ControllerListeners.Find(DeviceId);
	if (!ExistingListener || !ExistingListener->IsValid())
	{
		return;
	}
	(*ExistingListener)->SetGain(Gain);
}

FSonyGamepadAudioSettings FHapticsRegistry::GetSettingsForDevice(int32 DeviceId) const
{
	if (const TSharedPtr<FAudioHapticsListener>* ExistingListener = ControllerListeners.Find(DeviceId))
	{
		if (ExistingListener->IsValid())
		{
			return (*ExistingListener)->GetSettings();
		}
	}
	return FSonyGamepadAudioSettings();
}

void FHapticsRegistry::RemoveAllListeners()
{
	if (GEngine)
	{
		if (FAudioDeviceHandle AudioDevice = GEngine->GetActiveAudioDevice())
		{
			for (auto& Pair : ControllerListeners)
			{
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION > 3
				AudioDevice->UnregisterSubmixBufferListener(Pair.Value.ToSharedRef(), *Pair.Value.ToSharedRef()->GetSubmix());
#else
				AudioDevice->UnregisterSubmixBufferListener(Pair.Value.Get());
#endif
			}
		}
	}
	ControllerListeners.Empty();
}

bool FHapticsRegistry::Tick(float DeltaTime)
{
	// Throttle: read the AudioContext's underrun counters at most once per second per device.
	// Done from the game thread because GetGamepad is game-thread-only.
	const double NowSec = FPlatformTime::Seconds();
	const bool bFirstTickAfterStartup = (LastUnderrunLogTime == 0.0);
	if (bFirstTickAfterStartup)
	{
		LastUnderrunLogTime = NowSec;
	}
	const bool bShouldLogUnderruns = (NowSec - LastUnderrunLogTime) >= 1.0;
	if (bShouldLogUnderruns)
	{
		LastUnderrunLogTime = NowSec;
	}

	for (auto& Pair : ControllerListeners)
	{
		if (Pair.Value.IsValid())
		{
			// Game-thread-safe peek at the underrun + drop counters for this listener's device.
			// On the very first tick we reset the counters without logging — any underruns
			// before this point are accumulated since AudioContext creation (often startup
			// transients before listeners were even registered) and would otherwise show as
			// an enormous, misleading "first second" report.
			if (bShouldLogUnderruns || bFirstTickAfterStartup)
			{
				if (ISonyGamepad* Gamepad = SonyGamepadProxyHelpers::GetGamepad(Pair.Key))
				{
					if (FDeviceContext* Ctx = Gamepad->GetMutableDeviceContext())
					{
						if (Ctx->AudioContext)
						{
							const int64_t UnderrunEvents = Ctx->AudioContext->UnderrunEventCount;
							const int64_t UnderrunFrames = Ctx->AudioContext->UnderrunSampleCount;
							const int64_t DropEvents = Ctx->AudioContext->DropEventCount;
							const int64_t DropFrames = Ctx->AudioContext->DropSampleCount;
							if (!bFirstTickAfterStartup && UnderrunEvents > 0)
							{
								UE_LOG(LogDualSense, Warning,
									TEXT("[Listener %d] Ring buffer UNDERRUN in last second: %lld events, %lld zero-filled frames (audible pops)."),
									Pair.Key, (long long)UnderrunEvents, (long long)UnderrunFrames);
							}
							if (!bFirstTickAfterStartup && DropEvents > 0)
							{
								UE_LOG(LogDualSense, Warning,
									TEXT("[Listener %d] Ring buffer DROP in last second: %lld events, %lld frames dropped (= producer outran consumer, audible glitches)."),
									Pair.Key, (long long)DropEvents, (long long)DropFrames);
							}
							Ctx->AudioContext->UnderrunEventCount = 0;
							Ctx->AudioContext->UnderrunSampleCount = 0;
							Ctx->AudioContext->DropEventCount = 0;
							Ctx->AudioContext->DropSampleCount = 0;
						}
					}
				}
			}

			// Skip dispatch if a prior consume on this listener is still running on a
			// background thread. Without this, slow hid_write calls cause AsyncTask
			// pileups and concurrent consumers on the SPSC packet queue — which corrupts
			// the queue and crashes inside memmove.
			if (Pair.Value->IsConsumeInFlight())
			{
				continue;
			}
			TSharedPtr<FAudioHapticsListener> Context = Pair.Value;
			if (IGamepadAudioHaptics* HapiticsInterface = SonyGamepadProxyHelpers::GetAudioHapticsInterface(Pair.Key))
			{
				AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [NewContext = MoveTemp(Context), NewHapiticsInterface = MoveTemp(HapiticsInterface)]() {
					NewContext->ConsumeHapticsQueue(NewHapiticsInterface);
				});
			}
		}
	}
	return true;
}

void FHapticsRegistry::RemoveListenerForDevice(int32 DeviceId)
{
	if (const TSharedPtr<FAudioHapticsListener>* ExistingListener = ControllerListeners.Find(DeviceId))
	{
		if (GEngine)
		{
			if (FAudioDeviceHandle AudioDevice = GEngine->GetActiveAudioDevice())
			{
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION > 3
				AudioDevice->UnregisterSubmixBufferListener(ExistingListener->ToSharedRef(), *ExistingListener->ToSharedRef()->GetSubmix());
#else
				AudioDevice->UnregisterSubmixBufferListener(ExistingListener->Get());
#endif
			}
		}
		ControllerListeners.Remove(DeviceId);
	}
}
