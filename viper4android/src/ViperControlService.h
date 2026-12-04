// viper.control binder service backing the ViPER4Android app (llsl fork).
//
// The app's AidlTransport (ViperControlClient.kt) talks to the driver through
// a plain binder service instead of the effect command queue:
//
//   service name : "viper.control"
//   descriptor   : "viper.fx.IViperControl"
//   T1 DISPATCH_PARAM : int32 param, byte[] typed payload
//   T2 GET_STATUS     : aggregated driver status
//
// The typed payload carries exactly the 12-byte header (type, index, count)
// understood by DecodeParamValue()/viper::ParamValue in the DSP dispatch
// chain, so the control service feeds straight into the same code path as
// the legacy EFFECT_CMD_SET_PARAM vendor-extension route.
//
// On sdm845 the effect lives in the classic HIDL@6.0 audio HAL: the AELI
// wrapper (src/ViPER4Android.cpp) calls EnsureStarted() when the library is
// loaded by /vendor/bin/hw/android.hardware.audio.service and models each
// live effect through the ViperEffectHandle bridge below. Vendor sepolicy
// (device/oneplus/sdm845-common/sepolicy) labels viper.control and lets
// hal_audio_default add it while priv_app may find it.

#pragma once

#include <cstddef>
#include <cstdint>

class ViperContext;

namespace viper::control {

// Aggregated driver status, mirroring the app's DriverStatus record.
struct EffectStatus {
    bool enabled = false;
    uint32_t sample_rate = 0;
    uint64_t processed_frames = 0;
    int32_t kernel_id = 0;
};

// A live classic effect instance. Implemented by the AELI wrapper: it pairs
// one ViperContext with a mutex, since the DSP is not thread-safe. The
// control service must hold Lock()/Unlock() around every DSP call it makes
// from a binder thread; the audio-thread process()/command() entry points
// take the same lock.
struct ViperEffectHandle {
    virtual ~ViperEffectHandle() = default;
    virtual void Lock() = 0;
    virtual void Unlock() = 0;
    virtual ViperContext *context() = 0;
};

// Register the "viper.control" service once per process (called when the
// audio HAL loads libv4a_re.so and whenever an effect is created).
void EnsureStarted();

// Live-effect registry, driven by the AELI create_effect/release_effect
// wrappers. AddEffect also starts the service.
void AddEffect(ViperEffectHandle *effect);
void RemoveEffect(ViperEffectHandle *effect);

// Apply and consume the service-global pending parameter FIFO on one effect.
// Called from the classic effect's process() entry (audio thread).
size_t DrainPending(ViperEffectHandle *effect);

// Replay the last kSetFullParams snapshot onto a freshly created effect so
// parameters dispatched before the effect existed are applied.
void ApplyMasterSnapshot(ViperEffectHandle *effect);

}  // namespace viper::control
