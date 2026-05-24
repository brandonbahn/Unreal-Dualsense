// Copyright (c) 2025 Rafael Valoto/Publisher. All rights reserved.
// Created for: WindowsDualsense_ds5w - Plugin to support DualSense controller on Windows.
// Planned Release Year: 2025
// Acknowledgement: USB Audio Haptics logic based on research and code shared by yncat (https://github.com/yncat)
// in Issue #105: https://github.com/rafaelvaloto/Unreal-Dualsense/issues/105

#include "Subsystems/AudioHapticsListener.h"
#include "API/SonyGamepadProxyHelpers.h"
#include "GCore/Interfaces/Segregations/IGamepadAudioHaptics.h"
#include "GCore/Types/Structs/Context/AudioContext.h"
#include "Helpers/DualSenseLog.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"

constexpr float kLowPassAlpha = 0.98f;
constexpr float one_minus_alpha = 1.0f - kLowPassAlpha;

FAudioHapticsListener::FAudioHapticsListener(int32 InDeviceId, USoundSubmix* InSubmix, bool bIsWireless)
    : FAudioHapticsListener(InDeviceId, InSubmix, bIsWireless, FSonyGamepadAudioSettings(), nullptr)
{
}

FAudioHapticsListener::FAudioHapticsListener(int32 InDeviceId, USoundSubmix* InSubmix, bool bIsWireless, const FSonyGamepadAudioSettings& InSettings)
    : FAudioHapticsListener(InDeviceId, InSubmix, bIsWireless, InSettings, nullptr)
{
}

FAudioHapticsListener::FAudioHapticsListener(int32 InDeviceId, USoundSubmix* InSubmix, bool bIsWireless, const FSonyGamepadAudioSettings& InSettings, std::shared_ptr<FAudioDeviceContext> InAudioContext)
    : Submix(InSubmix)
    , DeviceId(InDeviceId)
    , bIsWireless(bIsWireless)
    , Settings(InSettings)
    , DirectAudioContext(std::move(InAudioContext))
{
	AudioPacketQueue.Empty();
	AudioPacketQueueUSB.Empty();

	if (bIsWireless)
	{
		ResampledAudioBuffer.SetNumUninitialized(64);
	}
}

FAudioHapticsListener::~FAudioHapticsListener() = default;

void FAudioHapticsListener::SetSettings(const FSonyGamepadAudioSettings& InSettings)
{
	Settings = InSettings;
}

void FAudioHapticsListener::SetGain(float InGain)
{
	Settings.Gain = InGain;
}

void FAudioHapticsListener::OnNewSubmixBuffer(const USoundSubmix* OwningSubmix, float* AudioData, int32 NumSamples,
                                              int32 NumChannels, const int32 SampleRate, double AudioClock)
{
	// Track peak sample magnitude so the throttled log can report whether real signal is
	// flowing or just zero-filled buffers. If the listener gets buffers but peak stays 0,
	// the submix is being processed but no source is sending audio into it.
	for (int32 i = 0; i < NumSamples; ++i)
	{
		const float absSample = FMath::Abs(AudioData[i]);
		if (absSample > PeakSampleSinceLastLog)
		{
			PeakSampleSinceLastLog = absSample;
		}
	}
	++BuffersSeenSinceLastLog;
	const double NowSec = FPlatformTime::Seconds();
	if (NowSec - LastLoggedSubmixBufferTime >= 1.0)
	{
		UE_LOG(LogDualSense, Log,
			TEXT("[Listener %d] OnNewSubmixBuffer: %d buffers/sec, last=%d samples × %d ch, peak=%.4f (%s)"),
			DeviceId, BuffersSeenSinceLastLog, NumSamples, NumChannels, PeakSampleSinceLastLog,
			PeakSampleSinceLastLog > 0.0001f ? TEXT("AUDIBLE SIGNAL") : TEXT("silent / no source sending to this submix"));
		LastLoggedSubmixBufferTime = NowSec;
		PeakSampleSinceLastLog = 0.0f;
		BuffersSeenSinceLastLog = 0;
	}

	if (!bIsWireless) // USB
	{
		if (NumSamples <= 0)
		{
			return;
		}

		// Snapshot gain so the inner loop sees a consistent value even if the game thread
		// mutates settings mid-buffer.
		const float SampleGain = Settings.Gain;

		// Direct path: build the entire interleaved int16 buffer once and write it to the
		// AudioContext's ring buffer in a single call. This runs on the Unreal audio thread
		// (real-time) and feeds CoreAudio's DataCallback (also real-time) via miniaudio's
		// SPSC ring buffer — both ends are audio-rate paced, no game-thread bursts, no
		// 1024-per-buffer enqueue overhead. The old SPSC pair queue + ConsumeHapticsQueue
		// path is bypassed entirely on USB.
		if (DirectAudioContext)
		{
			const int32 NumFrames = NumSamples / NumChannels;
			std::vector<std::int16_t> Interleaved;
			Interleaved.resize(static_cast<size_t>(NumFrames) * 2);

			for (int32 frame = 0; frame < NumFrames; ++frame)
			{
				const int32 SrcIdx = frame * NumChannels;
				const float InLeft = AudioData[SrcIdx];
				const float InRight = (NumChannels > 1) ? AudioData[SrcIdx + 1] : InLeft;

				const float OutLeft = FMath::Clamp(InLeft * SampleGain, -1.0f, 1.0f);
				const float OutRight = FMath::Clamp(InRight * SampleGain, -1.0f, 1.0f);

				Interleaved[frame * 2 + 0] = static_cast<std::int16_t>(OutLeft * 32767.0f);
				Interleaved[frame * 2 + 1] = static_cast<std::int16_t>(OutRight * 32767.0f);
			}

			DirectAudioContext->WriteHapticData(Interleaved);
			return;
		}

		// Fallback (no AudioContext available — shouldn't happen post-registration for USB).
		// Preserve the legacy per-pair enqueue path so the consume thread can still drain.
		std::vector<std::int16_t> StereoPair;
		StereoPair.resize(2);
		for (int32 i = 0; i < NumSamples; i += NumChannels)
		{
			const float InLeft = AudioData[i];
			const float InRight = (NumChannels > 1) ? AudioData[i + 1] : InLeft;

			const float OutLeft = FMath::Clamp(InLeft * SampleGain, -1.0f, 1.0f);
			const float OutRight = FMath::Clamp(InRight * SampleGain, -1.0f, 1.0f);

			StereoPair[0] = static_cast<std::int16_t>(OutLeft * 32767.0f);
			StereoPair[1] = static_cast<std::int16_t>(OutRight * 32767.0f);
			AudioPacketQueueUSB.Enqueue(StereoPair);
		}
		return;
	}

	if (!ResamplerImpl.IsValid())
	{
		const float Ratio = 3000.0f / SampleRate;
		ResamplerImpl = MakeUnique<Audio::FResampler>();
		ResamplerImpl->Init(
		    Audio::EResamplingMethod::BestSinc,
		    Ratio,
		    NumChannels);
	}

	const int32 NumInputFrames = NumSamples / NumChannels; // (2048 samples / 2 channels = 1024 frames)

	// (1024 frames * (3000/48000)) = 64 frames.
	const int32 ExpectedOutputFrames = FMath::CeilToInt(static_cast<float>(NumInputFrames) * (3000.0f / SampleRate));
	ResampledAudioBuffer.SetNumUninitialized((ExpectedOutputFrames + 32) * NumChannels);

	int32 OutputFramesWritten = 0;
	ResamplerImpl->ProcessAudio(
	    AudioData,
	    NumInputFrames,
	    false,
	    ResampledAudioBuffer.GetData(),
	    ResampledAudioBuffer.Num() / NumChannels,
	    OutputFramesWritten);

	if (OutputFramesWritten != 64)
	{
		return;
	}

	float* Data = ResampledAudioBuffer.GetData();
	const int32 NumFrames = OutputFramesWritten; // 64 frames

	// Snapshot settings once per buffer for consistent inner-loop reads.
	const EBluetoothAudioFilterMode FilterMode = Settings.BluetoothFilter;
	const float Alpha = FMath::Clamp(Settings.BluetoothFilterAlpha, 0.0f, 0.99f);
	const float OneMinusAlpha = 1.0f - Alpha;
	const bool bForceMono = Settings.bForceMonoBluetooth;
	const float SampleGain = Settings.Gain;

	for (int32 i = 0; i < NumFrames; ++i)
	{
		const int32 DataIndex = i * NumChannels; // (i * 2)

		float InLeft = Data[DataIndex];
		float InRight = Data[DataIndex + 1];

		if (bForceMono)
		{
			const float Mono = (InLeft + InRight) * 0.5f;
			InLeft = Mono;
			InRight = Mono;
		}

		// y_lp[n] = (1 - alpha) * x[n] + alpha * y_lp[n-1]
		LowPassState_Left = OneMinusAlpha * InLeft + Alpha * LowPassState_Left;
		LowPassState_Right = OneMinusAlpha * InRight + Alpha * LowPassState_Right;

		float OutLeft;
		float OutRight;
		switch (FilterMode)
		{
		case EBluetoothAudioFilterMode::LowPass:
			OutLeft = LowPassState_Left;
			OutRight = LowPassState_Right;
			break;
		case EBluetoothAudioFilterMode::Bypass:
			OutLeft = InLeft;
			OutRight = InRight;
			break;
		case EBluetoothAudioFilterMode::HighPass:
		default:
			// y_hp[n] = x[n] - y_lp[n]
			OutLeft = InLeft - LowPassState_Left;
			OutRight = InRight - LowPassState_Right;
			break;
		}

		OutLeft *= SampleGain;
		OutRight *= SampleGain;

		Data[DataIndex] = OutLeft;
		Data[DataIndex + 1] = OutRight;
	}

	const float* ResampledData = ResampledAudioBuffer.GetData();
	TArray<int8> Packet1, Packet2;
	Packet1.SetNumUninitialized(64);
	Packet2.SetNumUninitialized(64);

	for (int32 i = 0; i < 32; ++i)
	{
		const int32 DataIndex = i * 2;

		const float LeftSample = ResampledData[DataIndex];      // L
		const float RightSample = ResampledData[DataIndex + 1]; // R

		const int8 LeftSampleInt8 = static_cast<int8>(FMath::Clamp(FMath::RoundToInt(LeftSample * 127.0f), -128, 127));
		const int8 RightSampleInt8 = static_cast<int8>(FMath::Clamp(FMath::RoundToInt(RightSample * 127.0f), -128, 127));

		Packet1[DataIndex] = LeftSampleInt8;      // L
		Packet1[DataIndex + 1] = RightSampleInt8; // R
	}

	// (Frames 32-63)
	for (int32 i = 0; i < 32; ++i)
	{
		// Freame 32 (i + 32) * 2
		const int32 DataIndex = (i + 32) * 2; // ResampledData (64, 66, 68...)

		const float LeftSample = ResampledData[DataIndex];
		const float RightSample = ResampledData[DataIndex + 1];

		const int8 LeftSampleInt8 = static_cast<int8>(FMath::Clamp(FMath::RoundToInt(LeftSample * 127.0f), -128, 127));
		const int8 RightSampleInt8 = static_cast<int8>(FMath::Clamp(FMath::RoundToInt(RightSample * 127.0f), -128, 127));

		// Index *Packet 2* (Packet2)
		const int32 PacketIndex = i * 2;            // (0, 2, 4...)
		Packet2[PacketIndex] = LeftSampleInt8;      // L
		Packet2[PacketIndex + 1] = RightSampleInt8; // R
	}

	AudioPacketQueue.Enqueue(Packet1);
	AudioPacketQueue.Enqueue(Packet2);
}

void FAudioHapticsListener::ConsumeHapticsQueue(IGamepadAudioHaptics* AudioHaptics)
{
	// Re-entrancy / concurrency guard. The packet queues are EQueueMode::Spsc — only one
	// consumer is allowed at a time. Without this, the registry's per-tick AsyncTask dispatch
	// can pile up on a slow hid_write and produce concurrent dequeues, which corrupts the
	// queue and crashes inside memmove. The exchange returns the previous value, so the first
	// caller proceeds and any subsequent re-entrant caller bails out.
	const bool bWasInFlight = bConsumeInFlight.exchange(true, std::memory_order_acq_rel);
	if (bWasInFlight)
	{
		return;
	}
	ON_SCOPE_EXIT
	{
		bConsumeInFlight.store(false, std::memory_order_release);
	};

	if (AudioHaptics && bIsWireless)
	{
		// BT writes block for ~5-20ms each on hid_write. Without a cap, draining a queue of
		// 50+ packets back-to-back pins this background thread for hundreds of ms per consume
		// call, starving Unreal's render thread and causing visible screen distortion.
		//
		// Strategy: drain everything, but only KEEP the most recent N packets — discard older
		// ones. This caps per-call CPU/IO to N hid_writes regardless of queue depth, and ensures
		// we always send the freshest audio (older packets are stale anyway by the time we'd
		// write them on a saturated BT link). For walkie-talkie content (3 kHz mono band-limited)
		// occasional dropped packets are acceptable — audio gets a tiny gap, not a meltdown.
		constexpr int32 MaxPacketsPerConsume = 4;

		TArray<TArray<int8>> RecentPackets;
		RecentPackets.Reserve(MaxPacketsPerConsume);

		TArray<int8> PacketToProcess;
		while (AudioPacketQueue.Dequeue(PacketToProcess))
		{
			if (PacketToProcess.Num() == 0)
			{
				continue;
			}
			if (RecentPackets.Num() >= MaxPacketsPerConsume)
			{
				// Drop oldest to make room for the newer one.
				RecentPackets.RemoveAt(0, EAllowShrinking::No);
			}
			RecentPackets.Add(MoveTemp(PacketToProcess));
		}

		std::vector<std::uint8_t> Samples;
		for (TArray<int8>& Packet : RecentPackets)
		{
			Samples.clear();
			Samples.reserve(Packet.Num());
			const int8* RawData = Packet.GetData();
			const std::uint8_t* RawDataUnsigned = reinterpret_cast<const std::uint8_t*>(RawData);
			Samples.insert(Samples.end(), RawDataUnsigned, RawDataUnsigned + Packet.Num());
			AudioHaptics->AudioHapticUpdate(Samples);
		}
	}
	else if (AudioHaptics && !bIsWireless)
	{
		std::vector<std::int16_t> QSamplePair;
		QSamplePair.reserve(2);

		std::vector<std::int16_t> Samples;
		Samples.clear();
		Samples.reserve(2048 * 2);
		while (AudioPacketQueueUSB.Dequeue(QSamplePair))
		{
			if (QSamplePair.size() < 2)
			{
				continue;
			}

			std::int16_t SampleLeft = QSamplePair[0];
			std::int16_t SampleRight = QSamplePair[1];

			Samples.push_back(SampleLeft);
			Samples.push_back(SampleRight);
		}

		PacketsConsumedSinceLastLog += static_cast<int32>(Samples.size() / 2);

		if (!Samples.empty() && AudioHaptics)
		{
			AudioHaptics->AudioHapticUpdate(Samples);
		}

		const double NowSec = FPlatformTime::Seconds();
		if (NowSec - LastLoggedConsumeTime >= 1.0)
		{
			UE_LOG(LogDualSense, Log,
				TEXT("[Listener %d] ConsumeHapticsQueue: %d frames drained to WriteHapticData (%s)"),
				DeviceId, PacketsConsumedSinceLastLog,
				PacketsConsumedSinceLastLog > 0 ? TEXT("data flowing to ring buffer") : TEXT("queue empty — no buffers from submix"));
			LastLoggedConsumeTime = NowSec;
			PacketsConsumedSinceLastLog = 0;
		}
	}
}
