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
// The service is registered by the effect library inside audioserver and
// must be labeled through vendor sepolicy (device/oneplus/sm8850-common/
// sepolicy/vendor): viper_control_service in service.te + service_contexts,
// audioserver allowed to add it, priv_app allowed to find it.

#pragma once

#include <cstddef>
#include <cstdint>

namespace aidl::android::hardware::audio::effect {
class ViperEffect;
}

namespace viper::control {

// Aggregated driver status, mirroring the app's DriverStatus record.
struct EffectStatus {
    bool enabled = false;
    uint32_t sample_rate = 0;
    uint64_t processed_frames = 0;
    int32_t kernel_id = 0;
};

// Register the "viper.control" service once per process (called from
// createEffect/queryEffect, i.e. when the HAL loads libv4a_aidl.so).
void EnsureStarted();

// Live-effect registry, called from the ViperEffect ctor/dtor.
void AddEffect(aidl::android::hardware::audio::effect::ViperEffect *effect);
void RemoveEffect(aidl::android::hardware::audio::effect::ViperEffect *effect);

// Replay the last kParamSetFullParams snapshot onto a freshly created
// effect so parameters dispatched before the effect existed are applied.
void ApplyMasterSnapshot(aidl::android::hardware::audio::effect::ViperEffect *effect);

}  // namespace viper::control
