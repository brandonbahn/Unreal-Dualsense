// Copyright (c) 2025 Rafael Valoto/Publisher. All rights reserved.
// Created for: WindowsDualsense_ds5w - Plugin to support DualSense controller on Windows.
// Planned Release Year: 2025

#include "API/SonyGamepadHapticsProxy.h"
#include "API/SonyGamepadProxyHelpers.h"
#include "Helpers/DualSenseLog.h"
#include "Implementations/Managers/HapticsRegistry.h"
#include "Sound/SoundSubmix.h"

using namespace SonyGamepadProxyHelpers;

namespace
{
	// Log + check that controller is currently bound and ready. Returns true if so; logs why if not.
	bool VerifyHapticsAvailable(int32 ControllerId, const TCHAR* CallSite)
	{
		if (GetAudioHapticsInterface(ControllerId) != nullptr)
		{
			return true;
		}
		UE_LOG(LogDualSense, Warning,
			TEXT("[%s] Controller %d not bound or audio haptics unavailable — call is a no-op. "
			     "This usually means the controller hasn't been mapped to PlatformUser yet "
			     "(call from a later moment, or after first input)."),
			CallSite, ControllerId);
		return false;
	}
}

void USonyGamepadHapticsProxy::RegisterSubmixForDevice(int32 ControllerId, USoundSubmix* Submix)
{
	UE_LOG(LogDualSense, Log, TEXT("[RegisterSubmixForDevice] called: ControllerId=%d, Submix=%s"),
		ControllerId, Submix ? *Submix->GetName() : TEXT("null"));
	if (VerifyHapticsAvailable(ControllerId, TEXT("RegisterSubmixForDevice")))
	{
		FHapticsRegistry::Get()->CreateListenerForDevice(ControllerId, Submix);
	}
}

void USonyGamepadHapticsProxy::UnregisterSubmixForDevice(int32 ControllerId)
{
	if (VerifyHapticsAvailable(ControllerId, TEXT("UnregisterSubmixForDevice")))
	{
		FHapticsRegistry::Get()->RemoveListenerForDevice(ControllerId);
	}
}

void USonyGamepadHapticsProxy::RegisterSubmixForDeviceWithSettings(int32 ControllerId, USoundSubmix* Submix, FSonyGamepadAudioSettings Settings)
{
	UE_LOG(LogDualSense, Log, TEXT("[RegisterSubmixForDeviceWithSettings] called: ControllerId=%d, Submix=%s, Route=%d, Gain=%.2f"),
		ControllerId, Submix ? *Submix->GetName() : TEXT("null"),
		static_cast<int>(Settings.Route), Settings.Gain);
	if (VerifyHapticsAvailable(ControllerId, TEXT("RegisterSubmixForDeviceWithSettings")))
	{
		FHapticsRegistry::Get()->CreateListenerForDevice(ControllerId, Submix, Settings);
	}
}

void USonyGamepadHapticsProxy::SetAudioSettingsForDevice(int32 ControllerId, FSonyGamepadAudioSettings Settings)
{
	if (VerifyHapticsAvailable(ControllerId, TEXT("SetAudioSettingsForDevice")))
	{
		FHapticsRegistry::Get()->SetSettingsForDevice(ControllerId, Settings);
	}
}

void USonyGamepadHapticsProxy::SetAudioGainForDevice(int32 ControllerId, float Gain)
{
	if (VerifyHapticsAvailable(ControllerId, TEXT("SetAudioGainForDevice")))
	{
		FHapticsRegistry::Get()->SetGainForDevice(ControllerId, Gain);
	}
}

FSonyGamepadAudioSettings USonyGamepadHapticsProxy::GetAudioSettingsForDevice(int32 ControllerId)
{
	if (VerifyHapticsAvailable(ControllerId, TEXT("GetAudioSettingsForDevice")))
	{
		return FHapticsRegistry::Get()->GetSettingsForDevice(ControllerId);
	}
	return FSonyGamepadAudioSettings();
}
