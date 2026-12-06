// Implementation of the "viper.control" binder service (see header).
//
// Wire protocol (ViperControlClient.kt):
//   transaction 1 (DISPATCH_PARAM): interface token, int32 param, byte[] payload
//                                   reply: int32 exception (0 = none), int32 handled
//   transaction 2 (GET_STATUS):     interface token
//                                   reply: int32 exception (0 = none), int32 present,
//                                          int32 handled, int32 enabled,
//                                          int32 sampleRate, int64 processedFrames,
//                                          int32 kernelId, int32 versionCode,
//                                          string versionName, string arch
//                                   (The client's getStatus() consumes "handled"
//                                   with an unlabeled readInt() before reading
//                                   enabled; omitting it shifts every following
//                                   field, readString() lands inside the
//                                   version-name payload and throws, and the
//                                   app concludes the driver is dead.)
//
// Payload decoding reuses the legacy vendor route verbatim: the payload is
// wrapped into an effect_param_t blob and handed to
// ViperContext::HandleCommand(EFFECT_CMD_SET_PARAM), whose DecodeParamValue()
// parses the same type/index/count header the app writes.
//
// The binder is hand-rolled over the libbinder_ndk C API (no AIDL generation:
// the interface exists only in the app's raw-Parcel client). libbinder_ndk's
// ABBinder::onTransact() consumes and validates the interface token against
// the class descriptor before the callback runs, so onTransact() starts at
// the transaction body. The reply's leading exception marker is a plain
// int32 write: Java's Parcel.readException() reads exactly that.
//
// Thread-safety: the DSP (viper::ViPER) is not thread-safe, so DISPATCH_PARAM
// never touches the DSP from the binder thread. Wrapped payloads go onto a
// service-global FIFO which every live effect drains inside its process()
// entry (audio thread, instance lock held) via DrainPending(). GET_STATUS
// reads are snapshots taken under each effect's handle mutex.

#define LOG_TAG "ViPER4Android"

#include "ViperControlService.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <android-base/thread_annotations.h>

#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_parcel_utils.h>

#include "ViperContext.h"
#include "log.h"
#include "ViPERParams.h"
#include "viper/constants.h"

#ifndef VERSION_NAME
#define VERSION_NAME "0.0.0"
#endif
#ifndef VERSION_CODE
#define VERSION_CODE 0
#endif

using viper::control::EffectStatus;
using viper::control::ViperEffectHandle;

namespace {

// Typed payload parameter id mirrored from the app's ViperParams.kt.
constexpr int32_t kSetFullParams = 0x10102;

// The app's ViperParamsLayout.kt (generated from the same ViPERParams.h)
// fixes the serialized struct at 1156 bytes; fail the build on drift.
static_assert(sizeof(viper::ViPERParams) == 1156, "ViPERParams layout drifted from app");

constexpr size_t kParamPayloadHeaderSize =
        sizeof(uint32_t) + sizeof(int32_t) + sizeof(uint32_t);

constexpr char kServiceName[] = "viper.control";
constexpr char kDescriptor[] = "viper.fx.IViperControl";

constexpr transaction_code_t kTransactionDispatchParam = FIRST_CALL_TRANSACTION;
constexpr transaction_code_t kTransactionGetStatus = FIRST_CALL_TRANSACTION + 1;

// Build the legacy effect_param_t blob carrying a typed payload.
std::vector<uint8_t> WrapParam(int32_t param, const uint8_t *payload, size_t size) {
    std::vector<uint8_t> blob(sizeof(effect_param_t) + sizeof(int32_t) + size, 0);
    auto *ep = reinterpret_cast<effect_param_t *>(blob.data());
    ep->psize = sizeof(int32_t);
    ep->vsize = static_cast<uint32_t>(size);
    *reinterpret_cast<int32_t *>(ep->data) = param;
    memcpy(ep->data + sizeof(int32_t), payload, size);
    return blob;
}

// GET parameter ids mirrored from ViperContext.cpp's private constants,
// used by the viper.control status snapshot below.
constexpr int32_t kGetEnabled = 1;
constexpr int32_t kGetProcessedFrames = 3;
constexpr int32_t kGetSamplingRate = 4;
constexpr int32_t kGetConvolutionKernelId = 5;

// Ask one DSP context for a small GET parameter. HandleCommand answers with
// the raw value placed after the padded cmd, mirroring the legacy HAL.
template <typename T>
bool QueryGetParam(ViperContext &viper, int32_t what, T *out) {
    std::vector<uint8_t> buf(sizeof(effect_param_t) + sizeof(int32_t) + sizeof(T), 0);
    auto *ep = reinterpret_cast<effect_param_t *>(buf.data());
    ep->psize = sizeof(int32_t);
    ep->vsize = 0;
    *reinterpret_cast<int32_t *>(ep->data) = what;
    uint32_t replySize = static_cast<uint32_t>(buf.size());
    if (viper.HandleCommand(EFFECT_CMD_GET_PARAM, static_cast<uint32_t>(buf.size()), ep,
                            &replySize, ep) != 0) {
        return false;
    }
    const uint32_t offset = ((ep->psize + 3u) / 4u) * 4u;
    if (ep->vsize < sizeof(T) || offset + sizeof(T) > buf.size()) return false;
    memcpy(out, ep->data + offset, sizeof(T));
    return true;
}

// Snapshot one effect's DSP state; called with the handle lock held so the
// queries serialize against process()/commands.
void GetControlStatus(ViperEffectHandle *effect, EffectStatus *status) {
    ViperContext *context = effect->context();
    if (context == nullptr) return;
    int32_t enabled = 0;
    uint32_t rate = 0;
    uint64_t frames = 0;
    int32_t kernel = 0;
    QueryGetParam(*context, kGetEnabled, &enabled);
    QueryGetParam(*context, kGetSamplingRate, &rate);
    QueryGetParam(*context, kGetProcessedFrames, &frames);
    QueryGetParam(*context, kGetConvolutionKernelId, &kernel);
    status->enabled = enabled != 0;
    status->sample_rate = rate;
    status->processed_frames = frames;
    status->kernel_id = kernel;
}

std::mutex g_registry_mutex;
std::vector<ViperEffectHandle *> g_effects GUARDED_BY(g_registry_mutex);

std::mutex g_master_mutex;
std::optional<viper::ViPERParams> g_master_params GUARDED_BY(g_master_mutex);

// Pending legacy effect_param_t blobs awaiting the audio thread.
constexpr size_t kMaxPendingParams = 4096;
std::mutex g_pending_mutex;
std::vector<std::vector<uint8_t>> g_pending GUARDED_BY(g_pending_mutex);

uint64_t g_dispatch_count = 0;

class ViperControlService {
  public:
    void dispatchParam(int32_t param, const uint8_t *payload, size_t size) {
        if (param == kSetFullParams && size == sizeof(viper::ViPERParams)) {
            std::lock_guard<std::mutex> lock(g_master_mutex);
            viper::ViPERParams snapshot;
            memcpy(&snapshot, payload, sizeof(snapshot));
            g_master_params = snapshot;
            VIPER_LOGI("control: full state received (%zu bytes)", size);
        }
        std::vector<ViperEffectHandle *> effects;
        {
            std::lock_guard<std::mutex> lock(g_registry_mutex);
            effects = g_effects;
        }
        const auto blob = WrapParam(param, payload, size);
        size_t queued = 0;
        {
            std::lock_guard<std::mutex> lock(g_pending_mutex);
            // Global queue: the app's binder proxy may point at an effect
            // instance that was recreated driver-side, and ViPER parameters
            // are global state anyway. Every live effect drains this FIFO.
            if (g_pending.size() < kMaxPendingParams) {
                g_pending.emplace_back(std::move(blob));
                queued = 1;
            }
        }
        // Sparse trace: the app emits bursts of tens of dispatches per UI change.
        if (++g_dispatch_count % 64 == 1) {
            VIPER_LOGI("control: dispatch obj=0x%x size=%zu effects=%zu queued=%zu", param, size,
                       effects.size(), queued);
        }
    }

    bool collectStatus(EffectStatus *out) {
        std::lock_guard<std::mutex> lock(g_registry_mutex);
        if (g_effects.empty()) return false;
        for (ViperEffectHandle *effect : g_effects) {
            EffectStatus st{};
            // Serialize against process()/commands: the DSP is not
            // thread-safe.
            effect->Lock();
            GetControlStatus(effect, &st);
            effect->Unlock();
            out->enabled = out->enabled || st.enabled;
            out->processed_frames += st.processed_frames;
            if (out->sample_rate == 0) out->sample_rate = st.sample_rate;
            if (st.kernel_id != 0) out->kernel_id = st.kernel_id;
        }
        return true;
    }

    static ViperControlService &instance() {
        static ViperControlService service;
        return service;
    }
};

// --- NDK C-API plumbing -----------------------------------------------------

void *onCreate(void* /*args*/) { return &ViperControlService::instance(); }

void onDestroy(void */*context*/) {}

binder_status_t onTransact(AIBinder */*binder*/, transaction_code_t code, const AParcel *in,
                         AParcel *out) {
    if (in == nullptr || out == nullptr) return EX_ILLEGAL_ARGUMENT;
    switch (code) {
        case kTransactionDispatchParam: {
            int32_t param = 0;
            if (AParcel_readInt32(in, &param) != EX_NONE) {
                AParcel_writeInt32(out, EX_ILLEGAL_ARGUMENT);  // readException() marker
                return EX_NONE;
            }
            std::vector<uint8_t> payload;
            if (ndk::AParcel_readVector(in, &payload) != EX_NONE || payload.empty()) {
                AParcel_writeInt32(out, EX_ILLEGAL_ARGUMENT);
                return EX_NONE;
            }
            ViperControlService::instance().dispatchParam(param, payload.data(), payload.size());
            AParcel_writeInt32(out, EX_NONE);  // readException(): 0 = none
            AParcel_writeInt32(out, 1);        // handled
            return EX_NONE;
        }
        case kTransactionGetStatus: {
            AParcel_writeInt32(out, EX_NONE);  // readException(): 0 = none
            EffectStatus status{};
            const bool present = ViperControlService::instance().collectStatus(&status);
            AParcel_writeInt32(out, present ? 1 : 0);
            if (present) {
                // The app's ViperControlClient.getStatus() consumes this
                // "handled" marker with an unlabeled readInt() before the
                // enabled flag; both Parcels align the int64 identically, so
                // every field stays aligned on both sides only when it exists.
                AParcel_writeInt32(out, 1);    // handled
                AParcel_writeInt32(out, status.enabled ? 1 : 0);
                AParcel_writeInt32(out, static_cast<int32_t>(status.sample_rate));
                AParcel_writeInt64(out, static_cast<int64_t>(status.processed_frames));
                AParcel_writeInt32(out, status.kernel_id);
                AParcel_writeInt32(out, VERSION_CODE);
                AParcel_writeString(out, VERSION_NAME, strlen(VERSION_NAME));
                AParcel_writeString(out, VIPER_ARCHITECTURE, strlen(VIPER_ARCHITECTURE));
            }
            return EX_NONE;
        }
        default:
            AParcel_writeInt32(out, EX_ILLEGAL_ARGUMENT);
            return EX_NONE;
    }
}

}  // namespace

namespace viper::control {

void EnsureStarted() {
    static std::once_flag once;
    std::call_once(once, [] {
        AIBinder_Class *clazz =
                AIBinder_Class_define(kDescriptor, onCreate, onDestroy, onTransact);
        if (clazz == nullptr) {
            VIPER_LOGE("control: AIBinder_Class_define failed");
            return;
        }
        // Intentionally process-lifetime: servicemanager holds only a proxy,
        // the strong reference must stay ours.
        static ndk::SpAIBinder binder(AIBinder_new(clazz, nullptr));
        if (!binder.get()) {
            VIPER_LOGE("control: AIBinder_new failed");
            return;
        }
        const binder_exception_t res = AServiceManager_addService(binder.get(), kServiceName);
        if (res != EX_NONE) {
            VIPER_LOGE("control: AServiceManager_addService(%s) failed: %d", kServiceName, res);
        } else {
            VIPER_LOGI("control: %s registered", kServiceName);
        }
    });
}

void AddEffect(ViperEffectHandle *effect) {
    EnsureStarted();
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    g_effects.push_back(effect);
}

void RemoveEffect(ViperEffectHandle *effect) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    g_effects.erase(std::remove(g_effects.begin(), g_effects.end(), effect), g_effects.end());
}

size_t TakePendingParams(std::vector<std::vector<uint8_t>> *out) {
    std::lock_guard<std::mutex> lock(g_pending_mutex);
    if (g_pending.empty()) return 0;
    out->swap(g_pending);
    return out->size();
}

size_t DrainPending(ViperEffectHandle *effect) {
    std::vector<std::vector<uint8_t>> pending;
    if (TakePendingParams(&pending) == 0) return 0;
    size_t applied = 0;
    effect->Lock();
    ViperContext *context = effect->context();
    if (context != nullptr) {
        for (auto &blob : pending) {
            int32_t status = 0;
            uint32_t reply_size = sizeof(status);
            if (context->HandleCommand(EFFECT_CMD_SET_PARAM,
                                       static_cast<uint32_t>(blob.size()), blob.data(),
                                       &reply_size, &status) == 0 &&
                status == 0) {
                applied++;
            }
        }
    }
    effect->Unlock();
    if (applied < pending.size()) {
        VIPER_LOGI("control: drained=%zu applied=%zu", pending.size(), applied);
    }
    return applied;
}

void ApplyMasterSnapshot(ViperEffectHandle *effect) {
    std::vector<uint8_t> payload;
    {
        std::lock_guard<std::mutex> lock(g_master_mutex);
        if (!g_master_params.has_value()) return;
        const auto &params = *g_master_params;
        payload.resize(kParamPayloadHeaderSize + sizeof(params), 0);
        uint32_t *header = reinterpret_cast<uint32_t *>(payload.data());
        header[0] = 5;  // kBytes
        reinterpret_cast<int32_t *>(payload.data())[1] = -1;  // no index
        header[2] = static_cast<uint32_t>(sizeof(params));
        memcpy(payload.data() + kParamPayloadHeaderSize, &params, sizeof(params));
    }
    const auto blob = WrapParam(kSetFullParams, payload.data(), payload.size());
    std::lock_guard<std::mutex> lock(g_pending_mutex);
    if (g_pending.size() < kMaxPendingParams) {
        g_pending.insert(g_pending.begin(), blob);
        VIPER_LOGI("control: master snapshot queued for new effect %p", effect);
    }
}

}  // namespace viper::control
