// Copyright (c) 2025 Rafael Valoto/Publisher. All rights reserved.
// Created for: WindowsDualsense_ds5w - Plugin to support DualSense controller on Windows.
// Audio routing additions by Brandon Bahn.
//
// Protocol reference: dualsensectl (https://github.com/nowrep/dualsensectl), MIT licensed.
// See main.c lines 62-102 for flag bit definitions and lines 721-752 for the canonical
// speaker-enable sequence we reproduce here.

#pragma once

#include "CoreMinimal.h"
#include "SonyGamepadAudioSettings.generated.h"

/**
 * Where the DualSense firmware should route audio it receives over USB Audio Class
 * (channels 1+2) or via Bluetooth HID audio passthrough.
 *
 * Channels 3+4 on the USB Audio Class device always drive the L2/R2 trigger haptic
 * actuators independently of this route — those are not controlled by audio_flags.
 *
 * Implemented via the `audio_flags` byte at Output[7] of the standard HID output
 * report, with bits 4-5 controlling the output path. See dualsensectl main.c:721-752.
 * The firmware ignores this byte unless `valid_flag0` bit 7 (AUDIO_CONTROL_ENABLE)
 * is also set in the same report — that's what the ApplyAudioControl helper handles.
 */
UENUM(BlueprintType)
enum class EDualSenseAudioRoute : uint8
{
	/** Stereo to the 3.5mm headphone jack on the bottom of the controller. Firmware default. */
	Headphones      = 0 UMETA(DisplayName = "Headphones (3.5mm jack)"),

	/** Mono to the on-board controller speaker. This is the path used for walkie-talkie style effects. */
	InternalSpeaker = 1 UMETA(DisplayName = "Internal Speaker"),

	/** Left channel to headphone jack, right channel to internal speaker. PS5-style mirroring. */
	Both            = 2 UMETA(DisplayName = "Both (split L→jack, R→speaker)"),
};

/**
 * Filter mode applied to the Bluetooth audio-passthrough path before packing PCM into the
 * 0x32 HID audio report. Bluetooth audio is 3 kHz mono — band-limited by design.
 */
UENUM(BlueprintType)
enum class EBluetoothAudioFilterMode : uint8
{
	/** Subtract a running low-pass from the input (the prior plugin default). Emphasizes transients;
	    good for impact/haptic content, removes warmth from voice. */
	HighPass = 0 UMETA(DisplayName = "High Pass (impacts / haptic)"),

	/** Pass the low-passed signal through. Good for voice / radio chatter / walkie-talkie content. */
	LowPass  = 1 UMETA(DisplayName = "Low Pass (voice / radio)"),

	/** No filtering applied beyond the resampler. Use when filtering is already baked into the submix. */
	Bypass   = 2 UMETA(DisplayName = "Bypass (pre-filtered submix)"),
};

namespace DualSenseAudioProtocol
{
	/** Bit in Output[1] (valid_flag0) that gates the firmware reading Output[7] (audio_flags). */
	constexpr uint8 kAudioControlEnableBit = 0x80;

	/** Maps a high-level route choice to the corresponding `audio_flags` byte per dualsensectl. */
	constexpr uint8 ToAudioFlagsByte(EDualSenseAudioRoute Route)
	{
		switch (Route)
		{
			case EDualSenseAudioRoute::Headphones:      return 0x00; // 0 << OUTPUT_PATH_SHIFT
			case EDualSenseAudioRoute::InternalSpeaker: return 0x30; // 3 << OUTPUT_PATH_SHIFT
			case EDualSenseAudioRoute::Both:            return 0x20; // 2 << OUTPUT_PATH_SHIFT
		}
		return 0x00;
	}
}

/**
 * Configuration applied per-controller when registering a submix listener.
 * Defaults match the plugin's pre-existing behavior so RegisterSubmixForDevice (no settings)
 * continues to work identically — every field below is opt-in.
 */
USTRUCT(BlueprintType)
struct FSonyGamepadAudioSettings
{
	GENERATED_BODY()

	/** Where the firmware routes audio. Only meaningful when the listener is actually streaming audio
	    (i.e. you've put something on the registered submix). Headphones is the firmware default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio")
	EDualSenseAudioRoute Route = EDualSenseAudioRoute::Headphones;

	/** Pre-clamp linear gain applied to every sample before packing into the HID report (BT) or
	    miniaudio ring buffer (USB). 1.0 = unity, 2.0 = +6 dB. Clamped to [0, 8]. Default unity. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio", meta = (ClampMin = "0.0", ClampMax = "8.0", UIMin = "0.0", UIMax = "4.0"))
	float Gain = 1.0f;

	/** USB only: ring buffer size in milliseconds. Smaller = lower latency, higher underrun risk under load.
	    1000 ms matches original behavior; 100–300 ms is good for tight game sync. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio|USB", meta = (ClampMin = "20", ClampMax = "2000", UIMin = "50", UIMax = "1000"))
	int32 UsbRingBufferMs = 1000;

	/** Bluetooth only: filter mode for the 3 kHz audio passthrough path. HighPass is the historical
	    default (good for impact haptic content); use LowPass for voice / radio chatter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio|Bluetooth")
	EBluetoothAudioFilterMode BluetoothFilter = EBluetoothAudioFilterMode::HighPass;

	/** Bluetooth only: low-pass smoothing coefficient. 0.0 = no smoothing, 0.99 = very heavy smoothing.
	    Default 0.50 matches original behavior. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio|Bluetooth", meta = (ClampMin = "0.0", ClampMax = "0.99", UIMin = "0.0", UIMax = "0.95"))
	float BluetoothFilterAlpha = 0.50f;

	/** Bluetooth only: sum the resampled L+R to mono before packing. The controller speaker is mono,
	    so this gives you a deterministic downmix rather than relying on firmware behavior. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Audio|Bluetooth")
	bool bForceMonoBluetooth = false;
};
