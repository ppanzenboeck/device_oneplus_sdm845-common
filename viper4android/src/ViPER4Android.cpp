// Classic audio-effect library entry for the ViPER DSP (libv4a_re.so).
//
// The HIDL@6.0 effect factory's libeffects dlopens this library and dlsyms
// AUDIO_EFFECT_LIBRARY_INFO_SYM ("AELI"), then drives the create/release/
// get_descriptor hooks below. The wrapper also owns the viper.control
// bridge: EnsureStarted() exposes the control service when the audio HAL
// loads the library, and every live instance is modelled by a locked
// ViperEffectHandle so binder-thread control never races the audio thread
// (the DSP is not thread-safe).

#include "ViperContext.h"
#include "ViperControlService.h"
#include "essential.h"
#include "log.h"
#include "viper/constants.h"

#include <mutex>

namespace {

// Pairs one ViperContext with the mutex serializing the control service's
// binder-thread DSP calls against the process()/command() audio path.
class ViperControlBridge : public viper::control::ViperEffectHandle {
  public:
    explicit ViperControlBridge(ViperContext *context) : context_(context) {}

    void Lock() override { mutex_.lock(); }
    void Unlock() override { mutex_.unlock(); }
    ViperContext *context() override { return context_; }

  private:
    ViperContext *context_;
    std::mutex mutex_;
};

}  // namespace

extern "C" {
struct ViperHandle {
    const effect_interface_s *interface; // Always keep as first member
    ViperContext *context;
    viper::control::ViperEffectHandle *control;
};

static const effect_descriptor_t kViperDescriptor = {
    .type = *EFFECT_UUID_NULL,
    .uuid = {0x90380da3, 0x8536, 0x4744, 0xa6a3, {0x57, 0x31, 0x97, 0x0e, 0x64, 0x0f}},
    .api_version = EFFECT_CONTROL_API_VERSION,
    .flags = EFFECT_FLAG_OUTPUT_DIRECT | EFFECT_FLAG_INPUT_DIRECT
             | EFFECT_FLAG_INSERT_LAST | EFFECT_FLAG_TYPE_INSERT,
    .cpu_load = 8, // In 0.1 MIPS units as estimated on an ARM9E core (ARMv5TE) with 0 WS
    .memory_usage = 1, // In KB and includes only dynamically allocated memory
    .name = VIPER_NAME,
    .implementor = VIPER_AUTHORS
};

static int32_t ViperInterfaceProcess(
    effect_handle_t self, audio_buffer_t *in_buffer, audio_buffer_t *out_buffer
) {
    const auto viper_handle = reinterpret_cast<ViperHandle *>(self);
    if (viper_handle == nullptr) return -EINVAL;

    // Apply parameters dispatched via viper.control (binder thread) here on
    // the audio thread; HandleCommand calls run under the instance lock.
    viper::control::DrainPending(viper_handle->control);
    viper_handle->control->Lock();
    const int32_t result = viper_handle->context->Process(in_buffer, out_buffer);
    viper_handle->control->Unlock();
    return result;
}

static int32_t ViperInterfaceCommand(
    effect_handle_t self,
    const uint32_t cmd_code,
    const uint32_t cmd_size,
    void *cmd_data,
    uint32_t *reply_size,
    void *reply_data
) {
    const auto viper_handle = reinterpret_cast<ViperHandle *>(self);
    if (viper_handle == nullptr) return -EINVAL;

    viper_handle->control->Lock();
    const int32_t result = viper_handle->context->HandleCommand(
        cmd_code, cmd_size, cmd_data, reply_size, reply_data
    );
    viper_handle->control->Unlock();
    return result;
}

static int32_t ViperInterfaceGetDescriptor(
    effect_handle_t self, effect_descriptor_t *descriptor
) {
    if (descriptor == nullptr) return -EINVAL;
    *descriptor = kViperDescriptor;
    return 0;
}

static constexpr effect_interface_s kViperInterface = {
    .process = ViperInterfaceProcess,
    .command = ViperInterfaceCommand,
    .get_descriptor = ViperInterfaceGetDescriptor
};

static int32_t ViperLibraryCreate(
    const effect_uuid_t *uuid, int32_t session_id, int32_t io_id, effect_handle_t *handle
) {
    if (uuid == nullptr || handle == nullptr) return -EINVAL;
    if (memcmp(uuid, &kViperDescriptor.uuid, sizeof(effect_uuid_t)) != 0) return -ENOENT;

    viper::control::EnsureStarted();

    auto *viper_handle = new ViperHandle();
    viper_handle->interface = &kViperInterface;
    viper_handle->context = new ViperContext();
    viper_handle->control = new ViperControlBridge(viper_handle->context);
    viper::control::AddEffect(viper_handle->control);
    // Parameters the app pushed while no effect existed arrive on the next
    // process() drain.
    viper::control::ApplyMasterSnapshot(viper_handle->control);
    *handle = reinterpret_cast<effect_handle_t>(viper_handle);
    VIPER_LOGI(
        "ViperLibraryCreate: session_id=%d, io_id=%d, context=%p, control=%p",
        session_id,
        io_id,
        viper_handle->context,
        viper_handle->control
    );
    return 0;
}

static int32_t ViperLibraryRelease(effect_handle_t handle) {
    const auto viper_handle = reinterpret_cast<ViperHandle *>(handle);
    if (viper_handle == nullptr) return -EINVAL;

    VIPER_LOGI("ViperLibraryRelease: context=%p", viper_handle->context);
    viper::control::RemoveEffect(viper_handle->control);
    delete viper_handle->control;
    delete viper_handle->context;
    return 0;
}

static int32_t ViperLibraryGetDescriptor(
    const effect_uuid_t *uuid, effect_descriptor_t *descriptor
) {
    if (uuid == nullptr || descriptor == nullptr) return -EINVAL;
    if (memcmp(uuid, &kViperDescriptor.uuid, sizeof(effect_uuid_t)) != 0) return -ENOENT;

    // The audio service calls this while validating audio_effects.xml at
    // library load: the earliest point to expose viper.control, mirroring
    // the AIDL queryEffect trigger on newer platforms.
    viper::control::EnsureStarted();

    *descriptor = kViperDescriptor;
    return 0;
}

__attribute__((visibility("default"))) audio_effect_library_t
    AUDIO_EFFECT_LIBRARY_INFO_SYM = {
        .tag = AUDIO_EFFECT_LIBRARY_TAG,
        .version = EFFECT_LIBRARY_API_VERSION,
        .name = VIPER_NAME,
        .implementor = VIPER_AUTHORS,
        .create_effect = ViperLibraryCreate,
        .release_effect = ViperLibraryRelease,
        .get_descriptor = ViperLibraryGetDescriptor,
};
} // extern "C"
