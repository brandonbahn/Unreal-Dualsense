// Copyright (c) 2025 Rafael Valoto/Publisher. All rights reserved.
// Created for: WindowsDualsense_ds5w - Plugin to support DualSense controller on Windows.
// Planned Release Year: 2025

#pragma once

#include "API/Types/SonyGamepadAudioSettings.h"
#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "SonyGamepadHapticsProxy.generated.h"

class USoundSubmix;

/**
 *
 */
UCLASS(Blueprintable, BlueprintType)
class WINDOWSDUALSENSE_DS5W_API USonyGamepadHapticsProxy : public UObject
{
	GENERATED_BODY()
public:
	/**
	 * @brief Registers a specific audio submix for a DualSense controller.
	 *
	 * Links a given sound submix to a connected PlayStation DualSense controller, identified by ControllerId.
	 * Enables audio haptics functionality to synchronize sound experiences with the controller's haptics capability.
	 *
	 * @param ControllerId The identifier for the connected DualSense controller.
	 * @param Submix The audio submix to be registered for haptic feedback on the controller.
	 */
	UFUNCTION(BlueprintCallable, Category = "SonyGamepadHaptics", meta = (DisplayName = "Register Submix for devices haptics"))
	static void RegisterSubmixForDevice(int32 ControllerId, USoundSubmix* Submix);
	/**
	 * @brief Unregisters a submix listener associated with the specified DualSense controller device.
	 *
	 * This function removes the haptics listener for the specified controller ID, ensuring
	 * that any previously registered submix for audio or haptic feedback is no longer active.
	 *
	 * @param ControllerId The ID of the DualSense controller for which the submix listener will be unregistered.
	 */
	UFUNCTION(BlueprintCallable, Category = "SonyGamepadHaptics", meta = (DisplayName = "Unregister Submix for devices haptics"))
	static void UnregisterSubmixForDevice(int32 ControllerId);

	/**
	 * @brief Registers a submix and applies full audio configuration (route, gain, ring buffer,
	 * Bluetooth filter) in one call.
	 *
	 * Equivalent to RegisterSubmixForDevice + SetAudioSettingsForDevice, but applied atomically
	 * at register time. Use this when you want a specific configuration (e.g. internal speaker
	 * route with high gain) from the moment the listener starts running.
	 *
	 * @param ControllerId The identifier for the connected DualSense controller.
	 * @param Submix       The audio submix whose buffers will be streamed to the controller.
	 * @param Settings     Full audio configuration to apply.
	 */
	UFUNCTION(BlueprintCallable, Category = "SonyGamepadHaptics", meta = (DisplayName = "Register Submix for device (with settings)"))
	static void RegisterSubmixForDeviceWithSettings(int32 ControllerId, USoundSubmix* Submix, FSonyGamepadAudioSettings Settings);

	/**
	 * @brief Updates the active audio settings on an already-registered controller. Safe to call
	 * at runtime; new settings take effect on the next audio buffer. Changing the USB ring-buffer
	 * size triggers a brief reconfigure (~10-30 ms audio gap).
	 *
	 * @param ControllerId The identifier for the connected DualSense controller.
	 * @param Settings     New audio configuration.
	 */
	UFUNCTION(BlueprintCallable, Category = "SonyGamepadHaptics", meta = (DisplayName = "Set audio settings for device"))
	static void SetAudioSettingsForDevice(int32 ControllerId, FSonyGamepadAudioSettings Settings);

	/**
	 * @brief Convenience setter for just the pre-clamp linear gain on the audio stream.
	 *
	 * @param ControllerId The identifier for the connected DualSense controller.
	 * @param Gain         Linear gain. 1.0 = unity, 2.0 = +6 dB. Clamped to [0, 8].
	 */
	UFUNCTION(BlueprintCallable, Category = "SonyGamepadHaptics", meta = (DisplayName = "Set audio gain for device"))
	static void SetAudioGainForDevice(int32 ControllerId, float Gain);

	/**
	 * @brief Reads the active audio settings for a controller. Returns defaults if no submix
	 * is registered for the given controller.
	 */
	UFUNCTION(BlueprintCallable, BlueprintPure, Category = "SonyGamepadHaptics", meta = (DisplayName = "Get audio settings for device"))
	static FSonyGamepadAudioSettings GetAudioSettingsForDevice(int32 ControllerId);
};
