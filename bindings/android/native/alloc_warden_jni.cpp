#include <jni.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "alloc_warden/alloc_warden.h"

namespace {

static_assert(sizeof(jlong) >= sizeof(void*), "jlong must be able to hold a native pointer");

constexpr jsize kHandleArraySize = 1;
constexpr jsize kMemorySnapshotArraySize = 3;
constexpr jsize kMemoryEstimateArraySize = 3;
constexpr jsize kAdmissionSnapshotArraySize = 3;
constexpr jsize kTaskResultArraySize = 3;
constexpr jsize kCalibrationResultArraySize = 9;
constexpr jsize kMemoryObservationArraySize = 15;
constexpr jsize kPressureResultArraySize = 22;
constexpr jsize kManagerStatsArraySize = 11;
constexpr jsize kSchedulerStatsArraySize = 13;
constexpr jsize kPressureStateArraySize = 1;

// Memory observation layout returned by nativeSampleMemory / passed to nativeCalibrateMemory:
// [timestamp_ns, rss_bytes, rss_present, pss_bytes, pss_present,
//  peak_rss_bytes, peak_rss_present, swap_bytes, swap_present,
//  total_bytes, total_present, available_bytes, available_present,
//  resident_source, detail]
//
// Pressure result layout returned by nativeRefreshPressure:
// [pressure, observed_headroom, applied, admission_remaining,
//  admission_remaining_present, admission_revision, evicted, ...observation]
//
// Admission snapshot layout returned by nativeGetAdmission / nativeUpdateAdmission:
// [remaining_bytes, remaining_present, revision]
//
// Memory estimate layout returned by nativeGetResourceEstimate:
// [resident_bytes, initialization_extra_bytes, working_extra_bytes]
//
// Task result layout returned by nativeTaskWait:
// [task_status, acquire_status, callback_status]
//
// Calibration result layout returned by nativeCalibrateMemory:
// [error, has_observed, has_recommended,
//  observed_resident, observed_init_extra, observed_working_extra,
//  recommended_resident, recommended_init_extra, recommended_working_extra]
//
// Manager stats layout returned by nativeGetManagerStats:
// [acquire_hits, acquire_misses, loads_succeeded, loads_failed,
//  evictions_lru, evictions_manual, evictions_trim,
//  rejections_busy, rejections_budget, rejections_pressure, rejections_unknown]
//
// Scheduler stats layout returned by nativeGetSchedulerStats:
// [submitted, dispatched, completed, cancelled, failed, resource_unavailable,
//  queue_full, stopped, pending_current, running_current, pending_peak,
//  total_queue_wait_ns, max_queue_wait_ns]

struct CachedJniMethods final {
    jclass resource_adapter_class = nullptr;
    jmethodID resource_load = nullptr;
    jmethodID resource_destroy = nullptr;

    jclass cancellable_resource_adapter_class = nullptr;
    jmethodID cancellable_resource_load = nullptr;
    jmethodID cancellable_resource_destroy = nullptr;

    jclass task_callback_class = nullptr;
    jmethodID task_execute = nullptr;
    jmethodID task_on_complete = nullptr;

    jclass multi_task_callback_class = nullptr;
    jmethodID multi_task_execute = nullptr;
    jmethodID multi_task_on_complete = nullptr;

    jclass object_class = nullptr;

    jclass stop_callback_class = nullptr;
    jmethodID stop_on_stop = nullptr;
};

std::atomic<JavaVM*> g_jvm{nullptr};
std::shared_mutex g_cache_mutex;
bool g_cache_initialized = false;
CachedJniMethods g_cached_methods{};

void cache_optional_interface(JNIEnv* env, const char* class_name, jclass& out_class,
                              const char* m1_name, const char* m1_sig, jmethodID& out_m1,
                              const char* m2_name, const char* m2_sig, jmethodID& out_m2) noexcept {
    jclass local_cls = env->FindClass(class_name);
    if (env->ExceptionCheck() || local_cls == nullptr) {
        env->ExceptionClear();
        if (local_cls != nullptr) {
            env->DeleteLocalRef(local_cls);
        }
        return;
    }

    jmethodID m1 = env->GetMethodID(local_cls, m1_name, m1_sig);
    if (env->ExceptionCheck() || m1 == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(local_cls);
        return;
    }

    jmethodID m2 = nullptr;
    if (m2_name != nullptr) {
        m2 = env->GetMethodID(local_cls, m2_name, m2_sig);
        if (env->ExceptionCheck() || m2 == nullptr) {
            env->ExceptionClear();
            env->DeleteLocalRef(local_cls);
            return;
        }
    }

    jobject global_cls = env->NewGlobalRef(local_cls);
    env->DeleteLocalRef(local_cls);
    if (env->ExceptionCheck() || global_cls == nullptr) {
        env->ExceptionClear();
        if (global_cls != nullptr) {
            env->DeleteGlobalRef(global_cls);
        }
        return;
    }

    out_class = static_cast<jclass>(global_cls);
    out_m1 = m1;
    out_m2 = m2;
}

void init_cached_methods(JNIEnv* env) noexcept {
    if (env == nullptr) {
        return;
    }
    std::unique_lock lock(g_cache_mutex);
    if (g_cache_initialized) {
        return;
    }
    if (g_cached_methods.resource_adapter_class == nullptr) {
        cache_optional_interface(env, "io/github/tomasmaciej/allocwarden/NativeResourceAdapter",
                                 g_cached_methods.resource_adapter_class, "load",
                                 "()Ljava/lang/Object;", g_cached_methods.resource_load, "destroy",
                                 "(Ljava/lang/Object;)V", g_cached_methods.resource_destroy);
    }
    if (g_cached_methods.cancellable_resource_adapter_class == nullptr) {
        cache_optional_interface(
            env, "io/github/tomasmaciej/allocwarden/NativeCancellableResourceAdapter",
            g_cached_methods.cancellable_resource_adapter_class, "load", "(J)Ljava/lang/Object;",
            g_cached_methods.cancellable_resource_load, "destroy", "(Ljava/lang/Object;)V",
            g_cached_methods.cancellable_resource_destroy);
    }
    if (g_cached_methods.task_callback_class == nullptr) {
        cache_optional_interface(env, "io/github/tomasmaciej/allocwarden/NativeTaskCallback",
                                 g_cached_methods.task_callback_class, "execute",
                                 "(Ljava/lang/Object;J)I", g_cached_methods.task_execute,
                                 "onComplete", "(III)V", g_cached_methods.task_on_complete);
    }
    if (g_cached_methods.multi_task_callback_class == nullptr) {
        cache_optional_interface(env, "io/github/tomasmaciej/allocwarden/NativeMultiTaskCallback",
                                 g_cached_methods.multi_task_callback_class, "execute",
                                 "([Ljava/lang/Object;J)I", g_cached_methods.multi_task_execute,
                                 "onComplete", "(III)V", g_cached_methods.multi_task_on_complete);
    }
    if (g_cached_methods.object_class == nullptr) {
        jclass local_obj = env->FindClass("java/lang/Object");
        if (env->ExceptionCheck() || local_obj == nullptr) {
            env->ExceptionClear();
            if (local_obj != nullptr) {
                env->DeleteLocalRef(local_obj);
            }
        } else {
            jobject global_obj = env->NewGlobalRef(local_obj);
            env->DeleteLocalRef(local_obj);
            if (env->ExceptionCheck() || global_obj == nullptr) {
                env->ExceptionClear();
                if (global_obj != nullptr) {
                    env->DeleteGlobalRef(global_obj);
                }
            } else {
                g_cached_methods.object_class = static_cast<jclass>(global_obj);
            }
        }
    }
    if (g_cached_methods.stop_callback_class == nullptr) {
        jmethodID unused = nullptr;
        cache_optional_interface(env, "io/github/tomasmaciej/allocwarden/NativeStopCallback",
                                 g_cached_methods.stop_callback_class, "onStop", "()V",
                                 g_cached_methods.stop_on_stop, nullptr, nullptr, unused);
    }
    g_cache_initialized = true;
}

void clear_cached_methods(JNIEnv* env) noexcept {
    std::unique_lock lock(g_cache_mutex);
    if (env != nullptr) {
        if (g_cached_methods.resource_adapter_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.resource_adapter_class);
        }
        if (g_cached_methods.cancellable_resource_adapter_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.cancellable_resource_adapter_class);
        }
        if (g_cached_methods.task_callback_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.task_callback_class);
        }
        if (g_cached_methods.multi_task_callback_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.multi_task_callback_class);
        }
        if (g_cached_methods.object_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.object_class);
        }
        if (g_cached_methods.stop_callback_class != nullptr) {
            env->DeleteGlobalRef(g_cached_methods.stop_callback_class);
        }
    }
    g_cached_methods = {};
    g_cache_initialized = false;
}

JavaVM* capture_jvm(JNIEnv* env) noexcept {
    JavaVM* vm = g_jvm.load(std::memory_order_acquire);
    if (vm != nullptr || env == nullptr) {
        return vm;
    }
    if (env->GetJavaVM(&vm) == JNI_OK && vm != nullptr) {
        g_jvm.store(vm, std::memory_order_release);
        init_cached_methods(env);
        return vm;
    }
    return nullptr;
}

class ThreadLocalJniAttachment final {
   public:
    ThreadLocalJniAttachment() = default;

    ~ThreadLocalJniAttachment() {
        if (attached_ && vm_ != nullptr && vm_ == g_jvm.load(std::memory_order_acquire)) {
            vm_->DetachCurrentThread();
        }
    }

    ThreadLocalJniAttachment(const ThreadLocalJniAttachment&) = delete;
    ThreadLocalJniAttachment& operator=(const ThreadLocalJniAttachment&) = delete;

    JNIEnv* acquire(JavaVM* vm) noexcept {
        if (vm == nullptr) {
            return nullptr;
        }
        void* raw_env = nullptr;
        const jint status = vm->GetEnv(&raw_env, JNI_VERSION_1_6);
        if (status == JNI_OK) {
            return static_cast<JNIEnv*>(raw_env);
        }
        if (status == JNI_EDETACHED) {
#if defined(__ANDROID__)
            JNIEnv* attached_env = nullptr;
            if (vm->AttachCurrentThreadAsDaemon(&attached_env, nullptr) == JNI_OK) {
                vm_ = vm;
                attached_ = true;
                return attached_env;
            }
#else
            void* attached_env = nullptr;
            if (vm->AttachCurrentThreadAsDaemon(&attached_env, nullptr) == JNI_OK) {
                vm_ = vm;
                attached_ = true;
                return static_cast<JNIEnv*>(attached_env);
            }
#endif
        }
        return nullptr;
    }

   private:
    JavaVM* vm_ = nullptr;
    bool attached_ = false;
};

JNIEnv* get_jni_env(JavaVM* vm) noexcept {
    thread_local ThreadLocalJniAttachment attachment;
    return attachment.acquire(vm);
}

class ScopedLocalFrame final {
   public:
    ScopedLocalFrame(JNIEnv* env, jint capacity) noexcept : env_(env) {
        if (env_ != nullptr) {
            if (env_->PushLocalFrame(capacity) == JNI_OK) {
                pushed_ = true;
            } else if (env_->ExceptionCheck()) {
                env_->ExceptionClear();
            }
        }
    }

    ~ScopedLocalFrame() {
        if (pushed_ && env_ != nullptr) {
            env_->PopLocalFrame(nullptr);
        }
    }

    ScopedLocalFrame(const ScopedLocalFrame&) = delete;
    ScopedLocalFrame& operator=(const ScopedLocalFrame&) = delete;

    bool ok() const noexcept {
        return pushed_;
    }

   private:
    JNIEnv* env_ = nullptr;
    bool pushed_ = false;
};

class ScopedLocalRef final {
   public:
    ScopedLocalRef(JNIEnv* env, jobject ref) noexcept : env_(env), ref_(ref) {}

    ~ScopedLocalRef() {
        if (env_ != nullptr && ref_ != nullptr) {
            env_->DeleteLocalRef(ref_);
        }
    }

    ScopedLocalRef(const ScopedLocalRef&) = delete;
    ScopedLocalRef& operator=(const ScopedLocalRef&) = delete;

    jobject get() const noexcept {
        return ref_;
    }

   private:
    JNIEnv* env_ = nullptr;
    jobject ref_ = nullptr;
};

class ScopedUtfChars final {
   public:
    ScopedUtfChars(JNIEnv* env, jstring value) noexcept : env_(env), value_(value) {
        if (env_ != nullptr && value_ != nullptr) {
            chars_ = env_->GetStringUTFChars(value_, nullptr);
            if (env_->ExceptionCheck()) {
                env_->ExceptionClear();
                chars_ = nullptr;
            }
            if (chars_ != nullptr) {
                const auto* bytes = reinterpret_cast<const unsigned char*>(chars_);
                for (std::size_t i = 0; bytes[i] != 0; ++i) {
                    if (bytes[i] == 0xC0u && bytes[i + 1] == 0x80u) {
                        env_->ReleaseStringUTFChars(value_, chars_);
                        chars_ = nullptr;
                        break;
                    }
                }
            }
        }
    }

    ~ScopedUtfChars() {
        if (env_ != nullptr && value_ != nullptr && chars_ != nullptr) {
            env_->ReleaseStringUTFChars(value_, chars_);
        }
    }

    ScopedUtfChars(const ScopedUtfChars&) = delete;
    ScopedUtfChars& operator=(const ScopedUtfChars&) = delete;

    const char* get() const noexcept {
        return chars_;
    }

   private:
    JNIEnv* env_ = nullptr;
    jstring value_ = nullptr;
    const char* chars_ = nullptr;
};

struct JniLoadedResource final {
    jobject global_ref = nullptr;
};

struct JniResourceContext final {
    JavaVM* vm = nullptr;
    jobject adapter_ref = nullptr;
    jmethodID load_method = nullptr;
    jmethodID destroy_method = nullptr;

    ~JniResourceContext() {
        if (adapter_ref != nullptr && vm != nullptr) {
            JNIEnv* env = get_jni_env(vm);
            if (env != nullptr) {
                env->DeleteGlobalRef(adapter_ref);
            }
        }
    }
};

struct JniManagerState final {
    std::mutex mutex;
    std::unordered_map<std::string, std::unique_ptr<JniResourceContext>> contexts;
};

struct JniManagerHandle final {
    aw_manager* manager = nullptr;
    std::shared_ptr<JniManagerState> state;

    ~JniManagerHandle() {
        // Destroy aw_manager before releasing state so idle resource destroy callbacks
        // still see valid JniResourceContext entries and global JNI references.
        aw_manager_destroy(manager);
    }
};

struct JniLeaseHandle final {
    aw_lease* lease = nullptr;
    std::shared_ptr<JniManagerState> manager_state;

    ~JniLeaseHandle() {
        aw_lease_destroy(lease);
    }
};

struct JniSharedLeaseHandle final {
    aw_shared_lease* lease = nullptr;
    std::shared_ptr<JniManagerState> manager_state;

    ~JniSharedLeaseHandle() {
        aw_shared_lease_destroy(lease);
    }
};

struct JniTaskContext final {
    JavaVM* vm = nullptr;
    jobject callback_ref = nullptr;
    jmethodID execute_method = nullptr;
    jmethodID on_complete_method = nullptr;

    ~JniTaskContext() {
        if (callback_ref != nullptr && vm != nullptr) {
            JNIEnv* env = get_jni_env(vm);
            if (env != nullptr) {
                env->DeleteGlobalRef(callback_ref);
            }
        }
    }
};

struct JniSchedulerHandle final {
    aw_scheduler* scheduler = nullptr;
    std::shared_ptr<JniManagerState> manager_state;

    ~JniSchedulerHandle() {
        // Joins all worker threads and finishes all pending jobs (invoking context_destroy)
        // before dropping the retained manager_state.
        aw_scheduler_destroy(scheduler);
    }
};

struct JniTaskHandle final {
    aw_task* task = nullptr;

    ~JniTaskHandle() {
        aw_task_destroy(task);
    }
};

struct JniStopCallbackContext final {
    JavaVM* vm = nullptr;
    jobject callback_ref = nullptr;
    jmethodID on_stop_method = nullptr;

    ~JniStopCallbackContext() {
        if (callback_ref != nullptr && vm != nullptr) {
            JNIEnv* env = get_jni_env(vm);
            if (env != nullptr) {
                env->DeleteGlobalRef(callback_ref);
            }
        }
    }
};

struct JniStopCallbackHandle final {
    aw_stop_callback* callback = nullptr;
    std::unique_ptr<JniStopCallbackContext> ctx;

    ~JniStopCallbackHandle() {
        // Destroy aw_stop_callback first to synchronize with any in-flight stop callback
        // before releasing the JNI global reference in ctx.
        aw_stop_callback_destroy(callback);
    }
};

template <typename T>
T* from_handle(jlong handle) noexcept {
    return reinterpret_cast<T*>(static_cast<std::uintptr_t>(handle));
}

template <typename T>
jlong to_handle(T* pointer) noexcept {
    return static_cast<jlong>(reinterpret_cast<std::uintptr_t>(pointer));
}

template <typename T>
jlong to_const_handle(const T* pointer) noexcept {
    return static_cast<jlong>(reinterpret_cast<std::uintptr_t>(pointer));
}

bool has_capacity(JNIEnv* env, jarray output, jsize required) noexcept {
    return output != nullptr && env->GetArrayLength(output) >= required;
}

template <std::size_t Size>
bool write_values(JNIEnv* env, jlongArray output, const std::array<jlong, Size>& values) noexcept {
    env->SetLongArrayRegion(output, 0, static_cast<jsize>(Size), values.data());
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

template <std::size_t Size>
bool clear_values(JNIEnv* env, jlongArray output) noexcept {
    return write_values(env, output, std::array<jlong, Size>{});
}

template <std::size_t Size>
bool write_int_values(JNIEnv* env, jintArray output,
                      const std::array<jint, Size>& values) noexcept {
    env->SetIntArrayRegion(output, 0, static_cast<jsize>(Size), values.data());
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

template <std::size_t Size>
bool clear_int_values(JNIEnv* env, jintArray output) noexcept {
    return write_int_values(env, output, std::array<jint, Size>{});
}

template <std::size_t Size>
bool write_bool_values(JNIEnv* env, jbooleanArray output,
                       const std::array<jboolean, Size>& values) noexcept {
    env->SetBooleanArrayRegion(output, 0, static_cast<jsize>(Size), values.data());
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

template <std::size_t Size>
bool clear_bool_values(JNIEnv* env, jbooleanArray output) noexcept {
    return write_bool_values(env, output, std::array<jboolean, Size>{});
}

bool encode_bytes(std::uint64_t value, jlong& output) noexcept {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<jlong>::max())) {
        return false;
    }
    output = static_cast<jlong>(value);
    return true;
}

jlong encode_saturated_ns(std::uint64_t value) noexcept {
    constexpr auto kMaxJlong = static_cast<std::uint64_t>(std::numeric_limits<jlong>::max());
    return value > kMaxJlong ? std::numeric_limits<jlong>::max() : static_cast<jlong>(value);
}

bool encode_estimate_for_jlong(const aw_memory_estimate& estimate, jlong& out_resident,
                               jlong& out_init_extra, jlong& out_working_extra) noexcept {
    if (!encode_bytes(estimate.resident, out_resident) ||
        !encode_bytes(estimate.initialization_extra, out_init_extra) ||
        !encode_bytes(estimate.working_extra, out_working_extra)) {
        return false;
    }
    const jlong max_extra = std::max(out_init_extra, out_working_extra);
    return max_extra <= std::numeric_limits<jlong>::max() - out_resident;
}

bool encode_optional(aw_optional_bytes value, jlong& bytes, jlong& present) noexcept {
    if (value.present > 1) {
        return false;
    }
    present = static_cast<jlong>(value.present);
    if (!value.present) {
        bytes = 0;
        return true;
    }
    return encode_bytes(value.value, bytes);
}

bool decode_optional(jlong bytes, jlong present, aw_optional_bytes& output) noexcept {
    if (present != 0 && present != 1) {
        return false;
    }
    if (present == 1 && bytes < 0) {
        return false;
    }
    output.value = present == 1 ? static_cast<std::uint64_t>(bytes) : 0u;
    output.present = static_cast<std::uint32_t>(present);
    return true;
}

bool encode_observation(const aw_memory_observation& observation,
                        std::array<jlong, kMemoryObservationArraySize>& output) noexcept {
    output[0] = static_cast<jlong>(observation.sampled_at_ns);
    if (!encode_optional(observation.resident, output[1], output[2]) ||
        !encode_optional(observation.proportional, output[3], output[4]) ||
        !encode_optional(observation.peak_resident, output[5], output[6]) ||
        !encode_optional(observation.swap, output[7], output[8]) ||
        !encode_optional(observation.total, output[9], output[10]) ||
        !encode_optional(observation.available, output[11], output[12])) {
        return false;
    }
    output[13] = static_cast<jlong>(observation.resident_source);
    output[14] = static_cast<jlong>(observation.detail);
    return true;
}

bool encode_pressure_result(const aw_pressure_result& result,
                            std::array<jlong, kPressureResultArraySize>& values) noexcept {
    values[0] = static_cast<jlong>(result.pressure);
    if (!encode_bytes(result.observed_headroom, values[1]) ||
        !encode_optional(result.admission.remaining, values[3], values[4]) ||
        !encode_bytes(result.evicted, values[6])) {
        return false;
    }
    values[2] = static_cast<jlong>(result.applied);
    values[5] = static_cast<jlong>(result.admission.revision);

    std::array<jlong, kMemoryObservationArraySize> observation_values{};
    if (!encode_observation(result.observation, observation_values)) {
        return false;
    }
    for (std::size_t index = 0; index < observation_values.size(); ++index) {
        values[7 + index] = observation_values[index];
    }
    return true;
}

bool decode_observation(const jlong* input, aw_memory_observation& output) noexcept {
    if (input == nullptr) {
        return false;
    }
    output = {};
    output.sampled_at_ns = static_cast<int64_t>(input[0]);
    if (!decode_optional(input[1], input[2], output.resident) ||
        !decode_optional(input[3], input[4], output.proportional) ||
        !decode_optional(input[5], input[6], output.peak_resident) ||
        !decode_optional(input[7], input[8], output.swap) ||
        !decode_optional(input[9], input[10], output.total) ||
        !decode_optional(input[11], input[12], output.available)) {
        return false;
    }
    if (input[13] < AW_RESIDENT_UNAVAILABLE || input[13] > AW_RESIDENT_WINDOWS_PROCESS_MEMORY ||
        (input[14] != AW_MEMORY_BASIC && input[14] != AW_MEMORY_DETAILED)) {
        return false;
    }
    output.resident_source = static_cast<aw_resident_source>(input[13]);
    output.detail = static_cast<aw_memory_detail>(input[14]);
    return true;
}

bool encode_admission(const aw_admission_snapshot& snapshot,
                      std::array<jlong, kAdmissionSnapshotArraySize>& output) noexcept {
    if (!encode_optional(snapshot.remaining, output[0], output[1])) {
        return false;
    }
    output[2] = static_cast<jlong>(snapshot.revision);
    return true;
}

bool resolve_resource_methods(JNIEnv* env, jobject adapter, jmethodID& out_load,
                              jmethodID& out_destroy) noexcept {
    {
        std::shared_lock lock(g_cache_mutex);
        if (g_cached_methods.resource_adapter_class != nullptr) {
            if (env->IsInstanceOf(adapter, g_cached_methods.resource_adapter_class) == JNI_TRUE) {
                out_load = g_cached_methods.resource_load;
                out_destroy = g_cached_methods.resource_destroy;
                return true;
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    jclass adapter_class = env->GetObjectClass(adapter);
    if (adapter_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }

    jmethodID load_method = env->GetMethodID(adapter_class, "load", "()Ljava/lang/Object;");
    if (env->ExceptionCheck() || load_method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(adapter_class);
        return false;
    }

    jmethodID destroy_method = env->GetMethodID(adapter_class, "destroy", "(Ljava/lang/Object;)V");
    env->DeleteLocalRef(adapter_class);
    if (env->ExceptionCheck() || destroy_method == nullptr) {
        env->ExceptionClear();
        return false;
    }

    out_load = load_method;
    out_destroy = destroy_method;
    return true;
}

bool resolve_cancellable_resource_methods(JNIEnv* env, jobject adapter, jmethodID& out_load,
                                          jmethodID& out_destroy) noexcept {
    {
        std::shared_lock lock(g_cache_mutex);
        if (g_cached_methods.cancellable_resource_adapter_class != nullptr) {
            if (env->IsInstanceOf(adapter, g_cached_methods.cancellable_resource_adapter_class) ==
                JNI_TRUE) {
                out_load = g_cached_methods.cancellable_resource_load;
                out_destroy = g_cached_methods.cancellable_resource_destroy;
                return true;
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    jclass adapter_class = env->GetObjectClass(adapter);
    if (adapter_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }

    jmethodID load_method = env->GetMethodID(adapter_class, "load", "(J)Ljava/lang/Object;");
    if (env->ExceptionCheck() || load_method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(adapter_class);
        return false;
    }

    jmethodID destroy_method = env->GetMethodID(adapter_class, "destroy", "(Ljava/lang/Object;)V");
    env->DeleteLocalRef(adapter_class);
    if (env->ExceptionCheck() || destroy_method == nullptr) {
        env->ExceptionClear();
        return false;
    }

    out_load = load_method;
    out_destroy = destroy_method;
    return true;
}

bool resolve_task_methods(JNIEnv* env, jobject callback, jmethodID& out_execute,
                          jmethodID& out_on_complete) noexcept {
    {
        std::shared_lock lock(g_cache_mutex);
        if (g_cached_methods.task_callback_class != nullptr) {
            if (env->IsInstanceOf(callback, g_cached_methods.task_callback_class) == JNI_TRUE) {
                out_execute = g_cached_methods.task_execute;
                out_on_complete = g_cached_methods.task_on_complete;
                return true;
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    jclass callback_class = env->GetObjectClass(callback);
    if (callback_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }

    jmethodID execute_method =
        env->GetMethodID(callback_class, "execute", "(Ljava/lang/Object;J)I");
    if (env->ExceptionCheck() || execute_method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(callback_class);
        return false;
    }

    // onComplete(III)V is optional for standalone Java callers, always present in Kotlin.
    jmethodID complete_method = env->GetMethodID(callback_class, "onComplete", "(III)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        complete_method = nullptr;
    }
    env->DeleteLocalRef(callback_class);

    out_execute = execute_method;
    out_on_complete = complete_method;
    return true;
}

bool resolve_multi_task_methods(JNIEnv* env, jobject callback, jmethodID& out_execute,
                                jmethodID& out_on_complete) noexcept {
    {
        std::shared_lock lock(g_cache_mutex);
        if (g_cached_methods.multi_task_callback_class != nullptr) {
            if (env->IsInstanceOf(callback, g_cached_methods.multi_task_callback_class) ==
                JNI_TRUE) {
                out_execute = g_cached_methods.multi_task_execute;
                out_on_complete = g_cached_methods.multi_task_on_complete;
                return true;
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    jclass callback_class = env->GetObjectClass(callback);
    if (callback_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }

    jmethodID execute_method =
        env->GetMethodID(callback_class, "execute", "([Ljava/lang/Object;J)I");
    if (env->ExceptionCheck() || execute_method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(callback_class);
        return false;
    }

    jmethodID complete_method = env->GetMethodID(callback_class, "onComplete", "(III)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        complete_method = nullptr;
    }
    env->DeleteLocalRef(callback_class);

    out_execute = execute_method;
    out_on_complete = complete_method;
    return true;
}

bool resolve_stop_method(JNIEnv* env, jobject callback, jmethodID& out_on_stop) noexcept {
    {
        std::shared_lock lock(g_cache_mutex);
        if (g_cached_methods.stop_callback_class != nullptr) {
            if (env->IsInstanceOf(callback, g_cached_methods.stop_callback_class) == JNI_TRUE) {
                out_on_stop = g_cached_methods.stop_on_stop;
                return true;
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    jclass callback_class = env->GetObjectClass(callback);
    if (callback_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }

    jmethodID stop_method = env->GetMethodID(callback_class, "onStop", "()V");
    env->DeleteLocalRef(callback_class);
    if (env->ExceptionCheck() || stop_method == nullptr) {
        env->ExceptionClear();
        return false;
    }

    out_on_stop = stop_method;
    return true;
}

void* jni_resource_load(void* context) noexcept {
    auto* ctx = static_cast<JniResourceContext*>(context);
    if (ctx == nullptr || ctx->vm == nullptr || ctx->adapter_ref == nullptr ||
        ctx->load_method == nullptr) {
        return nullptr;
    }

    auto* holder = new (std::nothrow) JniLoadedResource{};
    if (holder == nullptr) {
        return nullptr;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        delete holder;
        return nullptr;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        delete holder;
        return nullptr;
    }

    jobject local_resource = env->CallObjectMethod(ctx->adapter_ref, ctx->load_method);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (local_resource != nullptr) {
            env->DeleteLocalRef(local_resource);
        }
        delete holder;
        return nullptr;
    }
    if (local_resource == nullptr) {
        delete holder;
        return nullptr;
    }

    jobject global_resource = env->NewGlobalRef(local_resource);
    const bool ref_failed = env->ExceptionCheck() == JNI_TRUE || global_resource == nullptr;
    if (ref_failed) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (global_resource != nullptr) {
            env->DeleteGlobalRef(global_resource);
        }
        // Clean up the successfully loaded JVM resource before returning NULL (C ABI contract).
        if (ctx->destroy_method != nullptr) {
            env->CallVoidMethod(ctx->adapter_ref, ctx->destroy_method, local_resource);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
        env->DeleteLocalRef(local_resource);
        delete holder;
        return nullptr;
    }

    env->DeleteLocalRef(local_resource);
    holder->global_ref = global_resource;
    return holder;
}

void* jni_resource_load_ex(void* context, const aw_stop_token* stop) noexcept {
    auto* ctx = static_cast<JniResourceContext*>(context);
    if (ctx == nullptr || stop == nullptr || ctx->vm == nullptr || ctx->adapter_ref == nullptr ||
        ctx->load_method == nullptr) {
        return nullptr;
    }

    auto* holder = new (std::nothrow) JniLoadedResource{};
    if (holder == nullptr) {
        return nullptr;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        delete holder;
        return nullptr;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        delete holder;
        return nullptr;
    }

    jobject local_resource =
        env->CallObjectMethod(ctx->adapter_ref, ctx->load_method, to_const_handle(stop));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (local_resource != nullptr) {
            env->DeleteLocalRef(local_resource);
        }
        delete holder;
        return nullptr;
    }
    if (local_resource == nullptr) {
        delete holder;
        return nullptr;
    }

    jobject global_resource = env->NewGlobalRef(local_resource);
    const bool ref_failed = env->ExceptionCheck() == JNI_TRUE || global_resource == nullptr;
    if (ref_failed) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (global_resource != nullptr) {
            env->DeleteGlobalRef(global_resource);
        }
        if (ctx->destroy_method != nullptr) {
            env->CallVoidMethod(ctx->adapter_ref, ctx->destroy_method, local_resource);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
        env->DeleteLocalRef(local_resource);
        delete holder;
        return nullptr;
    }

    env->DeleteLocalRef(local_resource);
    holder->global_ref = global_resource;
    return holder;
}

void jni_resource_destroy(void* context, void* resource) noexcept {
    auto* ctx = static_cast<JniResourceContext*>(context);
    auto* holder = static_cast<JniLoadedResource*>(resource);
    if (holder == nullptr) {
        return;
    }

    if (ctx != nullptr && ctx->vm != nullptr && holder->global_ref != nullptr) {
        JNIEnv* env = get_jni_env(ctx->vm);
        if (env != nullptr) {
            {
                // Best-effort local frame; never skip destroy_method on PushLocalFrame failure
                // under critical OOM because holder->global_ref is already a GlobalRef.
                ScopedLocalFrame local_frame(env, 16);
                if (ctx->adapter_ref != nullptr && ctx->destroy_method != nullptr) {
                    env->CallVoidMethod(ctx->adapter_ref, ctx->destroy_method, holder->global_ref);
                    if (env->ExceptionCheck()) {
                        env->ExceptionClear();
                    }
                }
            }
            env->DeleteGlobalRef(holder->global_ref);
        }
    }

    delete holder;
}

aw_status jni_task_execute(void* context, void* resource, const aw_stop_token* stop) noexcept {
    auto* ctx = static_cast<JniTaskContext*>(context);
    auto* loaded = static_cast<JniLoadedResource*>(resource);
    if (ctx == nullptr || loaded == nullptr || loaded->global_ref == nullptr ||
        ctx->vm == nullptr || ctx->callback_ref == nullptr || ctx->execute_method == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        return AW_INTERNAL_ERROR;
    }

    const jint result = env->CallIntMethod(ctx->callback_ref, ctx->execute_method,
                                           loaded->global_ref, to_const_handle(stop));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INTERNAL_ERROR;
    }
    return static_cast<aw_status>(result);
}

aw_status jni_multi_task_execute(void* context, void* const* resources, size_t resource_count,
                                 const aw_stop_token* stop) noexcept {
    auto* ctx = static_cast<JniTaskContext*>(context);
    if (ctx == nullptr || resources == nullptr || resource_count == 0 ||
        resource_count > static_cast<size_t>(std::numeric_limits<jsize>::max()) ||
        ctx->vm == nullptr || ctx->callback_ref == nullptr || ctx->execute_method == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        return AW_INTERNAL_ERROR;
    }

    jclass object_class = nullptr;
    {
        std::shared_lock lock(g_cache_mutex);
        object_class = g_cached_methods.object_class;
    }
    if (object_class == nullptr) {
        object_class = env->FindClass("java/lang/Object");
        if (env->ExceptionCheck() || object_class == nullptr) {
            env->ExceptionClear();
            return AW_INTERNAL_ERROR;
        }
    }

    jobjectArray resources_array =
        env->NewObjectArray(static_cast<jsize>(resource_count), object_class, nullptr);
    if (env->ExceptionCheck() || resources_array == nullptr) {
        env->ExceptionClear();
        return AW_OUT_OF_MEMORY;
    }

    for (size_t i = 0; i < resource_count; ++i) {
        auto* loaded = static_cast<JniLoadedResource*>(resources[i]);
        if (loaded == nullptr || loaded->global_ref == nullptr) {
            return AW_INTERNAL_ERROR;
        }
        env->SetObjectArrayElement(resources_array, static_cast<jsize>(i), loaded->global_ref);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return AW_INTERNAL_ERROR;
        }
    }

    const jint result = env->CallIntMethod(ctx->callback_ref, ctx->execute_method, resources_array,
                                           to_const_handle(stop));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INTERNAL_ERROR;
    }
    return static_cast<aw_status>(result);
}

void jni_task_complete(void* context, const aw_task_result* result) noexcept {
    auto* ctx = static_cast<JniTaskContext*>(context);
    if (ctx == nullptr || result == nullptr || ctx->on_complete_method == nullptr ||
        ctx->vm == nullptr || ctx->callback_ref == nullptr) {
        return;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        return;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        return;
    }

    env->CallVoidMethod(
        ctx->callback_ref, ctx->on_complete_method, static_cast<jint>(result->status),
        static_cast<jint>(result->acquire_status), static_cast<jint>(result->callback_status));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

void jni_task_context_destroy(void* context) noexcept {
    delete static_cast<JniTaskContext*>(context);
}

void jni_stop_callback_invoke(void* context) noexcept {
    auto* ctx = static_cast<JniStopCallbackContext*>(context);
    if (ctx == nullptr || ctx->vm == nullptr || ctx->callback_ref == nullptr ||
        ctx->on_stop_method == nullptr) {
        return;
    }

    JNIEnv* env = get_jni_env(ctx->vm);
    if (env == nullptr) {
        return;
    }

    ScopedLocalFrame local_frame(env, 16);
    if (!local_frame.ok()) {
        return;
    }

    env->CallVoidMethod(ctx->callback_ref, ctx->on_stop_method);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    g_jvm.store(vm, std::memory_order_release);
    void* raw_env = nullptr;
    if (vm != nullptr && vm->GetEnv(&raw_env, JNI_VERSION_1_6) == JNI_OK) {
        init_cached_methods(static_cast<JNIEnv*>(raw_env));
    }
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM* vm, void*) {
    void* raw_env = nullptr;
    if (vm != nullptr && vm->GetEnv(&raw_env, JNI_VERSION_1_6) == JNI_OK) {
        clear_cached_methods(static_cast<JNIEnv*>(raw_env));
    } else {
        clear_cached_methods(nullptr);
    }
    JavaVM* expected = vm;
    g_jvm.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeAbiVersion(JNIEnv* env, jclass) {
    capture_jvm(env);
    return static_cast<jint>(aw_abi_version());
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreateManager(
    JNIEnv* env, jclass, jlong budget_bytes, jint eviction_policy, jlongArray out_handle) {
    capture_jvm(env);
    if (!has_capacity(env, out_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_handle)) {
        return AW_INTERNAL_ERROR;
    }
    if (budget_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }

    aw_manager* manager = nullptr;
    const auto status =
        aw_manager_create(static_cast<std::uint64_t>(budget_bytes),
                          static_cast<aw_eviction_policy>(eviction_policy), &manager);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    JniManagerHandle* wrapper = nullptr;
    try {
        auto state = std::make_shared<JniManagerState>();
        wrapper = new JniManagerHandle{manager, std::move(state)};
    } catch (const std::bad_alloc&) {
        aw_manager_destroy(manager);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_manager_destroy(manager);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyManager(
    JNIEnv*, jclass, jlong manager_handle) {
    delete from_handle<JniManagerHandle>(manager_handle);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreateMemoryProbe(
    JNIEnv* env, jclass, jlongArray out_handle) {
    capture_jvm(env);
    if (!has_capacity(env, out_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_handle)) {
        return AW_INTERNAL_ERROR;
    }

    aw_memory_probe* probe = nullptr;
    const auto status = aw_memory_probe_create(&probe);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    const jlong handle = to_handle(probe);
    if (!write_values(env, out_handle, std::array<jlong, 1>{handle})) {
        aw_memory_probe_destroy(probe);
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyMemoryProbe(
    JNIEnv*, jclass, jlong probe_handle) {
    aw_memory_probe_destroy(from_handle<aw_memory_probe>(probe_handle));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSampleMemory(
    JNIEnv* env, jclass, jlong probe_handle, jint detail, jlongArray out_observation) {
    if (!has_capacity(env, out_observation, kMemoryObservationArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemoryObservationArraySize>(env, out_observation)) {
        return AW_INTERNAL_ERROR;
    }
    if (!from_handle<aw_memory_probe>(probe_handle)) {
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_observation observation{};
    const auto status = aw_memory_probe_sample(from_handle<aw_memory_probe>(probe_handle),
                                               static_cast<aw_memory_detail>(detail), &observation);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kMemoryObservationArraySize> values{};
    if (!encode_observation(observation, values)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_observation, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRefreshPressure(
    JNIEnv* env, jclass, jlong manager_handle, jlong probe_handle, jlong safety_reserve,
    jlong low_headroom, jint max_sample_age_ms, jboolean trim_on_critical, jlongArray out_result) {
    if (!has_capacity(env, out_result, kPressureResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kPressureResultArraySize>(env, out_result)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    auto* probe = from_handle<aw_memory_probe>(probe_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || probe == nullptr ||
        safety_reserve < 0 || low_headroom < 0 || max_sample_age_ms <= 0 ||
        (trim_on_critical != JNI_FALSE && trim_on_critical != JNI_TRUE)) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_pressure_options options{
        static_cast<std::uint64_t>(safety_reserve), static_cast<std::uint64_t>(low_headroom),
        static_cast<std::uint32_t>(max_sample_age_ms), trim_on_critical == JNI_TRUE ? 1u : 0u};
    aw_pressure_result result{};
    const auto status =
        aw_manager_refresh_pressure(manager_wrapper->manager, probe, &options, &result);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kPressureResultArraySize> values{};
    if (!encode_pressure_result(result, values)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_result, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreatePressureController(
    JNIEnv* env, jclass, jlong safety_reserve, jlong low_headroom, jlong hysteresis,
    jint max_sample_age_ms, jboolean trim_on_critical, jlongArray out_handle) {
    if (!has_capacity(env, out_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_handle)) {
        return AW_INTERNAL_ERROR;
    }
    if (safety_reserve < 0 || low_headroom < 0 || hysteresis < 0 || max_sample_age_ms <= 0 ||
        (trim_on_critical != JNI_FALSE && trim_on_critical != JNI_TRUE)) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_pressure_controller_options options{
        static_cast<std::uint64_t>(safety_reserve), static_cast<std::uint64_t>(low_headroom),
        static_cast<std::uint64_t>(hysteresis),     static_cast<std::uint32_t>(max_sample_age_ms),
        trim_on_critical == JNI_TRUE ? 1u : 0u,
    };
    aw_pressure_controller* controller = nullptr;
    const auto status = aw_pressure_controller_create(&options, &controller);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    if (!write_values(env, out_handle, std::array<jlong, 1>{to_handle(controller)})) {
        aw_pressure_controller_destroy(controller);
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyPressureController(
    JNIEnv*, jclass, jlong controller_handle) {
    aw_pressure_controller_destroy(from_handle<aw_pressure_controller>(controller_handle));
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativePressureControllerLastPressure(
    JNIEnv* env, jclass, jlong controller_handle, jintArray out_pressure) {
    if (!has_capacity(env, out_pressure, kPressureStateArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_int_values<kPressureStateArraySize>(env, out_pressure)) {
        return AW_INTERNAL_ERROR;
    }
    auto* controller = from_handle<aw_pressure_controller>(controller_handle);
    if (controller == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_pressure pressure = AW_PRESSURE_UNKNOWN;
    const auto status = aw_pressure_controller_last_pressure(controller, &pressure);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    return write_int_values(env, out_pressure, std::array<jint, 1>{static_cast<jint>(pressure)})
               ? AW_OK
               : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativePressureControllerRefresh(
    JNIEnv* env, jclass, jlong controller_handle, jlong manager_handle, jlong probe_handle,
    jlongArray out_result) {
    if (!has_capacity(env, out_result, kPressureResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kPressureResultArraySize>(env, out_result)) {
        return AW_INTERNAL_ERROR;
    }
    auto* controller = from_handle<aw_pressure_controller>(controller_handle);
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    auto* probe = from_handle<aw_memory_probe>(probe_handle);
    if (controller == nullptr || manager_wrapper == nullptr ||
        manager_wrapper->manager == nullptr || probe == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_pressure_result result{};
    const auto status =
        aw_pressure_controller_refresh(controller, manager_wrapper->manager, probe, &result);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kPressureResultArraySize> values{};
    if (!encode_pressure_result(result, values)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_result, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetMemory(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kMemorySnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemorySnapshotArraySize>(env, out_snapshot)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_snapshot snapshot{};
    const auto status = aw_manager_get_memory(manager_wrapper->manager, &snapshot);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kMemorySnapshotArraySize> values{};
    if (!encode_bytes(snapshot.budget, values[0]) || !encode_bytes(snapshot.reserved, values[1]) ||
        !encode_bytes(snapshot.available, values[2])) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_snapshot, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSetBudget(
    JNIEnv*, jclass, jlong manager_handle, jlong budget_bytes) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || budget_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }
    return static_cast<jint>(
        aw_manager_set_budget(manager_wrapper->manager, static_cast<std::uint64_t>(budget_bytes)));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeTrimIdle(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_count) {
    if (!has_capacity(env, out_count, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<1>(env, out_count)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    std::uint64_t count = 0;
    const auto status = aw_manager_trim_idle(manager_wrapper->manager, &count);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    jlong encoded_count = 0;
    if (!encode_bytes(count, encoded_count)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_count, std::array<jlong, 1>{encoded_count}) ? AW_OK
                                                                             : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRegisterResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes, jobject lifecycle_adapter) {
    JavaVM* vm = capture_jvm(env);
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (vm == nullptr || manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr || lifecycle_adapter == nullptr ||
        resident_bytes < 0 || initialization_extra_bytes < 0 || working_extra_bytes < 0 ||
        std::max(initialization_extra_bytes, working_extra_bytes) >
            std::numeric_limits<jlong>::max() - resident_bytes) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    jmethodID load_method = nullptr;
    jmethodID destroy_method = nullptr;
    if (!resolve_resource_methods(env, lifecycle_adapter, load_method, destroy_method)) {
        return AW_INVALID_ARGUMENT;
    }

    jobject adapter_ref = env->NewGlobalRef(lifecycle_adapter);
    if (env->ExceptionCheck() || adapter_ref == nullptr) {
        env->ExceptionClear();
        if (adapter_ref != nullptr) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_OUT_OF_MEMORY;
    }

    std::unique_ptr<JniResourceContext> ctx;
    std::string key;
    try {
        ctx = std::make_unique<JniResourceContext>();
        ctx->vm = vm;
        ctx->adapter_ref = adapter_ref;
        ctx->load_method = load_method;
        ctx->destroy_method = destroy_method;
        key = id_utf.get();
    } catch (const std::bad_alloc&) {
        if (!ctx) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (!ctx) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    aw_status status = AW_OK;
    std::unique_ptr<JniResourceContext> discarded;
    try {
        std::lock_guard lock(manager_wrapper->state->mutex);
        auto [it, inserted] = manager_wrapper->state->contexts.try_emplace(std::move(key), nullptr);
        if (!inserted) {
            // Destroy ctx outside state->mutex.
            discarded = std::move(ctx);
            status = AW_ALREADY_REGISTERED;
        } else {
            JniResourceContext* raw_ctx = ctx.get();
            it->second = std::move(ctx);
            const aw_resource_spec spec{
                id_utf.get(),
                {static_cast<std::uint64_t>(resident_bytes),
                 static_cast<std::uint64_t>(initialization_extra_bytes),
                 static_cast<std::uint64_t>(working_extra_bytes)},
                jni_resource_load,
                jni_resource_destroy,
                raw_ctx,
            };
            status = aw_manager_register(manager_wrapper->manager, &spec);
            if (status != AW_OK) {
                discarded = std::move(it->second);
                manager_wrapper->state->contexts.erase(it);
            }
        }
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }
    return static_cast<jint>(status);
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRegisterCancellableResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes, jobject lifecycle_adapter) {
    JavaVM* vm = capture_jvm(env);
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (vm == nullptr || manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr || lifecycle_adapter == nullptr ||
        resident_bytes < 0 || initialization_extra_bytes < 0 || working_extra_bytes < 0 ||
        std::max(initialization_extra_bytes, working_extra_bytes) >
            std::numeric_limits<jlong>::max() - resident_bytes) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    jmethodID load_method = nullptr;
    jmethodID destroy_method = nullptr;
    if (!resolve_cancellable_resource_methods(env, lifecycle_adapter, load_method,
                                              destroy_method)) {
        return AW_INVALID_ARGUMENT;
    }

    jobject adapter_ref = env->NewGlobalRef(lifecycle_adapter);
    if (env->ExceptionCheck() || adapter_ref == nullptr) {
        env->ExceptionClear();
        if (adapter_ref != nullptr) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_OUT_OF_MEMORY;
    }

    std::unique_ptr<JniResourceContext> ctx;
    std::string key;
    try {
        ctx = std::make_unique<JniResourceContext>();
        ctx->vm = vm;
        ctx->adapter_ref = adapter_ref;
        ctx->load_method = load_method;
        ctx->destroy_method = destroy_method;
        key = id_utf.get();
    } catch (const std::bad_alloc&) {
        if (!ctx) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (!ctx) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    aw_status status = AW_OK;
    std::unique_ptr<JniResourceContext> discarded;
    try {
        std::lock_guard lock(manager_wrapper->state->mutex);
        auto [it, inserted] = manager_wrapper->state->contexts.try_emplace(std::move(key), nullptr);
        if (!inserted) {
            discarded = std::move(ctx);
            status = AW_ALREADY_REGISTERED;
        } else {
            JniResourceContext* raw_ctx = ctx.get();
            it->second = std::move(ctx);
            const aw_resource_spec_ex spec{
                id_utf.get(),
                {static_cast<std::uint64_t>(resident_bytes),
                 static_cast<std::uint64_t>(initialization_extra_bytes),
                 static_cast<std::uint64_t>(working_extra_bytes)},
                jni_resource_load_ex,
                jni_resource_destroy,
                raw_ctx,
            };
            status = aw_manager_register_ex(manager_wrapper->manager, &spec);
            if (status != AW_OK) {
                discarded = std::move(it->second);
                manager_wrapper->state->contexts.erase(it);
            }
        }
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }
    return static_cast<jint>(status);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeUnregisterResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    std::string key;
    try {
        key = id_utf.get();
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }

    std::unique_ptr<JniResourceContext> removed;
    aw_status status = AW_OK;
    {
        std::lock_guard lock(manager_wrapper->state->mutex);
        status = aw_manager_unregister(manager_wrapper->manager, id_utf.get());
        if (status == AW_OK) {
            auto& contexts = manager_wrapper->state->contexts;
            const auto it = contexts.find(key);
            if (it != contexts.end()) {
                removed = std::move(it->second);
                contexts.erase(it);
            }
        }
    }
    // Destroy removed JniResourceContext (DeleteGlobalRef) outside state->mutex.
    return static_cast<jint>(status);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeAcquireResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlongArray out_lease_handle) {
    if (!has_capacity(env, out_lease_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_lease_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    aw_lease* lease = nullptr;
    const auto status = aw_manager_acquire(manager_wrapper->manager, id_utf.get(), &lease);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    JniLeaseHandle* wrapper = nullptr;
    try {
        wrapper = new JniLeaseHandle{lease, manager_wrapper->state};
    } catch (const std::bad_alloc&) {
        aw_lease_destroy(lease);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_lease_destroy(lease);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_lease_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeLeaseGet(
    JNIEnv* env, jclass, jlong lease_handle, jobjectArray out_resource) {
    if (!has_capacity(env, out_resource, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    env->SetObjectArrayElement(out_resource, 0, nullptr);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }

    auto* lease_wrapper = from_handle<JniLeaseHandle>(lease_handle);
    if (lease_wrapper == nullptr || lease_wrapper->lease == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    void* raw_resource = nullptr;
    const auto status = aw_lease_get(lease_wrapper->lease, &raw_resource);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    auto* holder = static_cast<JniLoadedResource*>(raw_resource);
    if (holder == nullptr || holder->global_ref == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    env->SetObjectArrayElement(out_resource, 0, holder->global_ref);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyLease(
    JNIEnv*, jclass, jlong lease_handle) {
    delete from_handle<JniLeaseHandle>(lease_handle);
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeAcquireSharedResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlongArray out_lease_handle) {
    if (!has_capacity(env, out_lease_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_lease_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    aw_shared_lease* lease = nullptr;
    const auto status = aw_manager_acquire_shared(manager_wrapper->manager, id_utf.get(), &lease);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    JniSharedLeaseHandle* wrapper = nullptr;
    try {
        wrapper = new JniSharedLeaseHandle{lease, manager_wrapper->state};
    } catch (const std::bad_alloc&) {
        aw_shared_lease_destroy(lease);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_shared_lease_destroy(lease);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_lease_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSharedLeaseGet(
    JNIEnv* env, jclass, jlong lease_handle, jobjectArray out_resource) {
    if (!has_capacity(env, out_resource, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    env->SetObjectArrayElement(out_resource, 0, nullptr);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }

    auto* lease_wrapper = from_handle<JniSharedLeaseHandle>(lease_handle);
    if (lease_wrapper == nullptr || lease_wrapper->lease == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    const void* raw_resource = nullptr;
    const auto status = aw_shared_lease_get(lease_wrapper->lease, &raw_resource);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    const auto* holder = static_cast<const JniLoadedResource*>(raw_resource);
    if (holder == nullptr || holder->global_ref == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    env->SetObjectArrayElement(out_resource, 0, holder->global_ref);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroySharedLease(
    JNIEnv*, jclass, jlong lease_handle) {
    delete from_handle<JniSharedLeaseHandle>(lease_handle);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSetResourcePinned(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jboolean pinned) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr ||
        (pinned != JNI_FALSE && pinned != JNI_TRUE)) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }
    const std::uint32_t flag = pinned == JNI_TRUE ? 1u : 0u;
    return static_cast<jint>(aw_manager_set_pinned(manager_wrapper->manager, id_utf.get(), flag));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeIsResourcePinned(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jbooleanArray out_pinned) {
    if (!has_capacity(env, out_pinned, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_bool_values<1>(env, out_pinned)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    std::uint32_t pinned = 0;
    const auto status = aw_manager_is_pinned(manager_wrapper->manager, id_utf.get(), &pinned);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    const jboolean value = pinned != 0 ? JNI_TRUE : JNI_FALSE;
    return write_bool_values(env, out_pinned, std::array<jboolean, 1>{value}) ? AW_OK
                                                                              : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSetResourceEvictionWeight(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jint weight) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr ||
        weight < 0) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }
    return static_cast<jint>(aw_manager_set_eviction_weight(manager_wrapper->manager, id_utf.get(),
                                                            static_cast<std::uint32_t>(weight)));
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetResourceEvictionWeight(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jintArray out_weight) {
    if (!has_capacity(env, out_weight, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_int_values<1>(env, out_weight)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    std::uint32_t weight = 0;
    const auto status =
        aw_manager_get_eviction_weight(manager_wrapper->manager, id_utf.get(), &weight);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    if (weight > static_cast<std::uint32_t>(std::numeric_limits<jint>::max())) {
        return AW_INTERNAL_ERROR;
    }
    return write_int_values(env, out_weight, std::array<jint, 1>{static_cast<jint>(weight)})
               ? AW_OK
               : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeUnloadResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }
    return static_cast<jint>(aw_manager_unload(manager_wrapper->manager, id_utf.get()));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetResourceState(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jintArray out_state) {
    if (!has_capacity(env, out_state, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_int_values<1>(env, out_state)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    aw_resource_state state = 0;
    const auto status = aw_manager_get_state(manager_wrapper->manager, id_utf.get(), &state);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    return write_int_values(env, out_state, std::array<jint, 1>{static_cast<jint>(state)})
               ? AW_OK
               : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetResourceEstimate(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlongArray out_estimate) {
    if (!has_capacity(env, out_estimate, kMemoryEstimateArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemoryEstimateArraySize>(env, out_estimate)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_estimate estimate{};
    const auto status = aw_manager_get_estimate(manager_wrapper->manager, id_utf.get(), &estimate);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kMemoryEstimateArraySize> values{};
    if (!encode_bytes(estimate.resident, values[0]) ||
        !encode_bytes(estimate.initialization_extra, values[1]) ||
        !encode_bytes(estimate.working_extra, values[2])) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_estimate, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRaiseResourceEstimate(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr || resident_bytes < 0 ||
        initialization_extra_bytes < 0 || working_extra_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    const aw_memory_estimate minimum{
        static_cast<std::uint64_t>(resident_bytes),
        static_cast<std::uint64_t>(initialization_extra_bytes),
        static_cast<std::uint64_t>(working_extra_bytes),
    };

    // Serialize merged jlong-range check with raise_estimate across JNI callers so merged
    // resident + max(init_extra, working_extra) can never exceed INT64_MAX.
    std::lock_guard lock(manager_wrapper->state->mutex);
    aw_memory_estimate current{};
    const auto est_status =
        aw_manager_get_estimate(manager_wrapper->manager, id_utf.get(), &current);
    if (est_status != AW_OK) {
        return static_cast<jint>(est_status);
    }
    aw_resource_state state = AW_RESOURCE_UNLOADED;
    const auto state_status = aw_manager_get_state(manager_wrapper->manager, id_utf.get(), &state);
    if (state_status != AW_OK) {
        return static_cast<jint>(state_status);
    }
    if (state != AW_RESOURCE_UNLOADED) {
        return AW_BUSY;
    }
    const aw_memory_estimate merged{
        std::max(current.resident, minimum.resident),
        std::max(current.initialization_extra, minimum.initialization_extra),
        std::max(current.working_extra, minimum.working_extra),
    };
    jlong check_resident = 0;
    jlong check_init = 0;
    jlong check_working = 0;
    if (!encode_estimate_for_jlong(merged, check_resident, check_init, check_working)) {
        return AW_ESTIMATE_REJECTED;
    }
    return static_cast<jint>(
        aw_manager_raise_estimate(manager_wrapper->manager, id_utf.get(), minimum));
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSetResourceEstimate(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr || resident_bytes < 0 ||
        initialization_extra_bytes < 0 || working_extra_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    const aw_memory_estimate estimate{
        static_cast<std::uint64_t>(resident_bytes),
        static_cast<std::uint64_t>(initialization_extra_bytes),
        static_cast<std::uint64_t>(working_extra_bytes),
    };

    jlong check_resident = 0;
    jlong check_init = 0;
    jlong check_working = 0;
    if (!encode_estimate_for_jlong(estimate, check_resident, check_init, check_working)) {
        return AW_ESTIMATE_REJECTED;
    }
    // Serialize with nativeRaiseResourceEstimate so concurrent estimate mutations cannot race
    // with its jlong-range read-check-raise sequence.
    std::lock_guard lock(manager_wrapper->state->mutex);
    return static_cast<jint>(
        aw_manager_set_estimate(manager_wrapper->manager, id_utf.get(), estimate));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetManagerStats(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_stats) {
    if (!has_capacity(env, out_stats, kManagerStatsArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kManagerStatsArraySize>(env, out_stats)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_manager_stats stats{};
    const auto status = aw_manager_get_stats(manager_wrapper->manager, &stats);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kManagerStatsArraySize> values{};
    if (!encode_bytes(stats.acquire_hits, values[0]) ||
        !encode_bytes(stats.acquire_misses, values[1]) ||
        !encode_bytes(stats.loads_succeeded, values[2]) ||
        !encode_bytes(stats.loads_failed, values[3]) ||
        !encode_bytes(stats.evictions_lru, values[4]) ||
        !encode_bytes(stats.evictions_manual, values[5]) ||
        !encode_bytes(stats.evictions_trim, values[6]) ||
        !encode_bytes(stats.rejections_busy, values[7]) ||
        !encode_bytes(stats.rejections_budget, values[8]) ||
        !encode_bytes(stats.rejections_pressure, values[9]) ||
        !encode_bytes(stats.rejections_unknown, values[10])) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_stats, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetAdmission(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kAdmissionSnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kAdmissionSnapshotArraySize>(env, out_snapshot)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_admission_snapshot snapshot{};
    const auto status = aw_manager_get_admission(manager_wrapper->manager, &snapshot);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kAdmissionSnapshotArraySize> values{};
    if (!encode_admission(snapshot, values)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_snapshot, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeUpdateAdmission(
    JNIEnv* env, jclass, jlong manager_handle, jlong expected_revision, jlong headroom_bytes,
    jboolean has_headroom, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kAdmissionSnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kAdmissionSnapshotArraySize>(env, out_snapshot)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        (has_headroom != JNI_FALSE && has_headroom != JNI_TRUE) ||
        (has_headroom == JNI_TRUE && headroom_bytes < 0)) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_optional_bytes headroom{
        has_headroom == JNI_TRUE ? static_cast<std::uint64_t>(headroom_bytes) : 0u,
        has_headroom == JNI_TRUE ? 1u : 0u,
        0u,
    };
    aw_admission_snapshot snapshot{};
    const auto status = aw_manager_update_admission(manager_wrapper->manager,
                                                    static_cast<std::uint64_t>(expected_revision),
                                                    headroom, &snapshot);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kAdmissionSnapshotArraySize> values{};
    if (!encode_admission(snapshot, values)) {
        return AW_INTERNAL_ERROR;
    }
    return write_values(env, out_snapshot, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreateScheduler(
    JNIEnv* env, jclass, jlong manager_handle, jint max_concurrent_tasks, jint max_pending_tasks,
    jlongArray out_scheduler_handle) {
    capture_jvm(env);
    if (!has_capacity(env, out_scheduler_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_scheduler_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        max_concurrent_tasks <= 0 || max_pending_tasks <= 0) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_scheduler_options options{
        static_cast<std::uint32_t>(max_concurrent_tasks),
        static_cast<std::uint32_t>(max_pending_tasks),
    };
    aw_scheduler* scheduler = nullptr;
    const auto status = aw_scheduler_create(manager_wrapper->manager, &options, &scheduler);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    JniSchedulerHandle* wrapper = nullptr;
    try {
        wrapper = new JniSchedulerHandle{scheduler, manager_wrapper->state};
    } catch (const std::bad_alloc&) {
        aw_scheduler_destroy(scheduler);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_scheduler_destroy(scheduler);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_scheduler_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreateSchedulerEx(
    JNIEnv* env, jclass, jlong manager_handle, jint max_concurrent_tasks, jint max_pending_tasks,
    jlong aging_interval_ms, jlongArray out_scheduler_handle) {
    capture_jvm(env);
    if (!has_capacity(env, out_scheduler_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_scheduler_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        max_concurrent_tasks <= 0 || max_pending_tasks <= 0 || aging_interval_ms < 0) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_scheduler_options_ex options{
        static_cast<std::uint32_t>(max_concurrent_tasks),
        static_cast<std::uint32_t>(max_pending_tasks),
        static_cast<std::uint64_t>(aging_interval_ms),
    };
    aw_scheduler* scheduler = nullptr;
    const auto status = aw_scheduler_create_ex(manager_wrapper->manager, &options, &scheduler);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    JniSchedulerHandle* wrapper = nullptr;
    try {
        wrapper = new JniSchedulerHandle{scheduler, manager_wrapper->state};
    } catch (const std::bad_alloc&) {
        aw_scheduler_destroy(scheduler);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_scheduler_destroy(scheduler);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_scheduler_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyScheduler(
    JNIEnv*, jclass, jlong scheduler_handle) {
    delete from_handle<JniSchedulerHandle>(scheduler_handle);
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSchedulerRequestStop(
    JNIEnv*, jclass, jlong scheduler_handle) {
    auto* scheduler_wrapper = from_handle<JniSchedulerHandle>(scheduler_handle);
    if (scheduler_wrapper == nullptr || scheduler_wrapper->scheduler == nullptr) {
        return AW_INVALID_ARGUMENT;
    }
    return static_cast<jint>(aw_scheduler_request_stop(scheduler_wrapper->scheduler));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetSchedulerStats(
    JNIEnv* env, jclass, jlong scheduler_handle, jlongArray out_stats) {
    if (!has_capacity(env, out_stats, kSchedulerStatsArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kSchedulerStatsArraySize>(env, out_stats)) {
        return AW_INTERNAL_ERROR;
    }
    auto* scheduler_wrapper = from_handle<JniSchedulerHandle>(scheduler_handle);
    if (scheduler_wrapper == nullptr || scheduler_wrapper->scheduler == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    aw_scheduler_stats stats{};
    const auto status = aw_scheduler_get_stats(scheduler_wrapper->scheduler, &stats);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kSchedulerStatsArraySize> values{};
    if (!encode_bytes(stats.submitted, values[0]) || !encode_bytes(stats.dispatched, values[1]) ||
        !encode_bytes(stats.completed, values[2]) || !encode_bytes(stats.cancelled, values[3]) ||
        !encode_bytes(stats.failed, values[4]) ||
        !encode_bytes(stats.resource_unavailable, values[5]) ||
        !encode_bytes(stats.queue_full, values[6]) || !encode_bytes(stats.stopped, values[7]) ||
        !encode_bytes(stats.pending_current, values[8]) ||
        !encode_bytes(stats.running_current, values[9]) ||
        !encode_bytes(stats.pending_peak, values[10])) {
        return AW_INTERNAL_ERROR;
    }
    values[11] = encode_saturated_ns(stats.total_queue_wait_ns);
    values[12] = encode_saturated_ns(stats.max_queue_wait_ns);
    return write_values(env, out_stats, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSchedulerSubmit(
    JNIEnv* env, jclass, jlong scheduler_handle, jstring id, jint priority, jobject task_callback,
    jlongArray out_task_handle) {
    JavaVM* vm = capture_jvm(env);
    if (!has_capacity(env, out_task_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_task_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* scheduler_wrapper = from_handle<JniSchedulerHandle>(scheduler_handle);
    if (vm == nullptr || scheduler_wrapper == nullptr || scheduler_wrapper->scheduler == nullptr ||
        id == nullptr || task_callback == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    jmethodID execute_method = nullptr;
    jmethodID on_complete_method = nullptr;
    if (!resolve_task_methods(env, task_callback, execute_method, on_complete_method)) {
        return AW_INVALID_ARGUMENT;
    }

    jobject callback_ref = env->NewGlobalRef(task_callback);
    if (env->ExceptionCheck() || callback_ref == nullptr) {
        env->ExceptionClear();
        if (callback_ref != nullptr) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    }

    std::unique_ptr<JniTaskContext> task_ctx;
    std::unique_ptr<JniTaskHandle> wrapper;
    try {
        task_ctx = std::make_unique<JniTaskContext>();
        task_ctx->vm = vm;
        task_ctx->callback_ref = callback_ref;
        task_ctx->execute_method = execute_method;
        task_ctx->on_complete_method = on_complete_method;
        wrapper = std::make_unique<JniTaskHandle>();
    } catch (const std::bad_alloc&) {
        if (!task_ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (!task_ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    aw_task* task = nullptr;
    const auto status = aw_scheduler_submit_ex(
        scheduler_wrapper->scheduler, id_utf.get(), static_cast<aw_task_priority>(priority),
        jni_task_execute, on_complete_method != nullptr ? jni_task_complete : nullptr,
        jni_task_context_destroy, task_ctx.get(), &task);
    if (status != AW_OK) {
        // C ABI guarantees context_destroy was not invoked on non-AW_OK return.
        return static_cast<jint>(status);
    }

    // Ownership of task_ctx has transferred to C ABI (freed by jni_task_context_destroy).
    (void)task_ctx.release();
    wrapper->task = task;

    const jlong handle = to_handle(wrapper.get());
    if (!write_values(env, out_task_handle, std::array<jlong, 1>{handle})) {
        std::uint32_t accepted = 0;
        (void)aw_task_cancel(wrapper->task, &accepted);
        return AW_INTERNAL_ERROR;
    }
    (void)wrapper.release();
    return AW_OK;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSchedulerSubmitMulti(
    JNIEnv* env, jclass, jlong scheduler_handle, jobjectArray ids, jint priority,
    jobject task_callback, jlongArray out_task_handle) {
    JavaVM* vm = capture_jvm(env);
    if (!has_capacity(env, out_task_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_task_handle)) {
        return AW_INTERNAL_ERROR;
    }
    auto* scheduler_wrapper = from_handle<JniSchedulerHandle>(scheduler_handle);
    if (vm == nullptr || scheduler_wrapper == nullptr || scheduler_wrapper->scheduler == nullptr ||
        ids == nullptr || task_callback == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    const jsize id_count = env->GetArrayLength(ids);
    if (id_count <= 0) {
        return AW_INVALID_ARGUMENT;
    }

    std::vector<std::string> id_strings;
    std::vector<const char*> c_ids;
    try {
        id_strings.reserve(static_cast<std::size_t>(id_count));
        c_ids.reserve(static_cast<std::size_t>(id_count));
        for (jsize i = 0; i < id_count; ++i) {
            ScopedLocalRef elem(env, env->GetObjectArrayElement(ids, i));
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return AW_INVALID_ARGUMENT;
            }
            if (elem.get() == nullptr) {
                return AW_INVALID_ARGUMENT;
            }
            // Destroyed in reverse order: ReleaseStringUTFChars runs before DeleteLocalRef,
            // including on bad_alloc from emplace_back().
            ScopedUtfChars id_utf(env, static_cast<jstring>(elem.get()));
            if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
                return AW_INVALID_ARGUMENT;
            }
            id_strings.emplace_back(id_utf.get());
        }
        for (const auto& str : id_strings) {
            c_ids.push_back(str.c_str());
        }
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }

    jmethodID execute_method = nullptr;
    jmethodID on_complete_method = nullptr;
    if (!resolve_multi_task_methods(env, task_callback, execute_method, on_complete_method)) {
        return AW_INVALID_ARGUMENT;
    }

    jobject callback_ref = env->NewGlobalRef(task_callback);
    if (env->ExceptionCheck() || callback_ref == nullptr) {
        env->ExceptionClear();
        if (callback_ref != nullptr) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    }

    std::unique_ptr<JniTaskContext> task_ctx;
    std::unique_ptr<JniTaskHandle> wrapper;
    try {
        task_ctx = std::make_unique<JniTaskContext>();
        task_ctx->vm = vm;
        task_ctx->callback_ref = callback_ref;
        task_ctx->execute_method = execute_method;
        task_ctx->on_complete_method = on_complete_method;
        wrapper = std::make_unique<JniTaskHandle>();
    } catch (const std::bad_alloc&) {
        if (!task_ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (!task_ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    aw_task* task = nullptr;
    const auto status = aw_scheduler_submit_multi_ex(
        scheduler_wrapper->scheduler, c_ids.data(), c_ids.size(),
        static_cast<aw_task_priority>(priority), jni_multi_task_execute,
        on_complete_method != nullptr ? jni_task_complete : nullptr, jni_task_context_destroy,
        task_ctx.get(), &task);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    (void)task_ctx.release();
    wrapper->task = task;

    const jlong handle = to_handle(wrapper.get());
    if (!write_values(env, out_task_handle, std::array<jlong, 1>{handle})) {
        std::uint32_t accepted = 0;
        (void)aw_task_cancel(wrapper->task, &accepted);
        return AW_INTERNAL_ERROR;
    }
    (void)wrapper.release();
    return AW_OK;
}

JNIEXPORT void JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyTask(
    JNIEnv*, jclass, jlong task_handle) {
    delete from_handle<JniTaskHandle>(task_handle);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeTaskCancel(
    JNIEnv* env, jclass, jlong task_handle, jbooleanArray out_accepted) {
    if (!has_capacity(env, out_accepted, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_bool_values<1>(env, out_accepted)) {
        return AW_INTERNAL_ERROR;
    }
    auto* task_wrapper = from_handle<JniTaskHandle>(task_handle);
    if (task_wrapper == nullptr || task_wrapper->task == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    std::uint32_t accepted = 0;
    const auto status = aw_task_cancel(task_wrapper->task, &accepted);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    const jboolean value = accepted != 0 ? JNI_TRUE : JNI_FALSE;
    return write_bool_values(env, out_accepted, std::array<jboolean, 1>{value}) ? AW_OK
                                                                                : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeTaskWait(
    JNIEnv* env, jclass, jlong task_handle, jlong timeout_ms, jintArray out_result) {
    if (!has_capacity(env, out_result, kTaskResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_int_values<kTaskResultArraySize>(env, out_result)) {
        return AW_INTERNAL_ERROR;
    }
    auto* task_wrapper = from_handle<JniTaskHandle>(task_handle);
    if (task_wrapper == nullptr || task_wrapper->task == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    std::uint32_t native_timeout = 0;
    if (timeout_ms == -1) {
        native_timeout = std::numeric_limits<std::uint32_t>::max();
    } else if (timeout_ms >= 0 &&
               static_cast<std::uint64_t>(timeout_ms) <
                   static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
        native_timeout = static_cast<std::uint32_t>(timeout_ms);
    } else {
        return AW_INVALID_ARGUMENT;
    }

    aw_task_result result{};
    const auto status = aw_task_wait(task_wrapper->task, native_timeout, &result);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    const std::array<jint, kTaskResultArraySize> values{
        static_cast<jint>(result.status),
        static_cast<jint>(result.acquire_status),
        static_cast<jint>(result.callback_status),
    };
    return write_int_values(env, out_result, values) ? AW_OK : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeStopRequested(
    JNIEnv* env, jclass, jlong stop_token_handle, jbooleanArray out_requested) {
    if (!has_capacity(env, out_requested, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_bool_values<1>(env, out_requested)) {
        return AW_INTERNAL_ERROR;
    }
    const auto* stop = from_handle<const aw_stop_token>(stop_token_handle);
    if (stop == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    std::uint32_t requested = 0;
    const auto status = aw_stop_requested(stop, &requested);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    const jboolean value = requested != 0 ? JNI_TRUE : JNI_FALSE;
    return write_bool_values(env, out_requested, std::array<jboolean, 1>{value})
               ? AW_OK
               : AW_INTERNAL_ERROR;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRegisterStopCallback(
    JNIEnv* env, jclass, jlong stop_token_handle, jobject stop_callback,
    jlongArray out_callback_handle) {
    JavaVM* vm = capture_jvm(env);
    if (!has_capacity(env, out_callback_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_callback_handle)) {
        return AW_INTERNAL_ERROR;
    }
    const auto* stop = from_handle<const aw_stop_token>(stop_token_handle);
    if (vm == nullptr || stop == nullptr || stop_callback == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    jmethodID on_stop_method = nullptr;
    if (!resolve_stop_method(env, stop_callback, on_stop_method)) {
        return AW_INVALID_ARGUMENT;
    }

    jobject callback_ref = env->NewGlobalRef(stop_callback);
    if (env->ExceptionCheck() || callback_ref == nullptr) {
        env->ExceptionClear();
        if (callback_ref != nullptr) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    }

    std::unique_ptr<JniStopCallbackContext> ctx;
    std::unique_ptr<JniStopCallbackHandle> wrapper;
    try {
        ctx = std::make_unique<JniStopCallbackContext>();
        ctx->vm = vm;
        ctx->callback_ref = callback_ref;
        ctx->on_stop_method = on_stop_method;
        wrapper = std::make_unique<JniStopCallbackHandle>();
    } catch (const std::bad_alloc&) {
        if (!ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (!ctx) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_INTERNAL_ERROR;
    }
    wrapper->ctx = std::move(ctx);

    aw_stop_callback* native_cb = nullptr;
    const auto status =
        aw_stop_callback_register(stop, jni_stop_callback_invoke, wrapper->ctx.get(), &native_cb);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }
    wrapper->callback = native_cb;

    const jlong handle = to_handle(wrapper.get());
    if (!write_values(env, out_callback_handle, std::array<jlong, 1>{handle})) {
        return AW_INTERNAL_ERROR;
    }
    (void)wrapper.release();
    return AW_OK;
}

JNIEXPORT void JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeDestroyStopCallback(
    JNIEnv*, jclass, jlong callback_handle) {
    delete from_handle<JniStopCallbackHandle>(callback_handle);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCalibrateMemory(
    JNIEnv* env, jclass, jlongArray baseline_observation, jlongArray loading_observations,
    jint loading_count, jlongArray resident_observation, jlongArray working_observations,
    jint working_count, jlong floor_resident, jlong floor_init_extra, jlong floor_working_extra,
    jint metric, jint safety_margin_percent, jlongArray out_result) {
    if (!has_capacity(env, out_result, kCalibrationResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kCalibrationResultArraySize>(env, out_result)) {
        return AW_INTERNAL_ERROR;
    }
    if (!has_capacity(env, baseline_observation, kMemoryObservationArraySize) ||
        !has_capacity(env, resident_observation, kMemoryObservationArraySize) ||
        loading_count < 0 || working_count < 0 || floor_resident < 0 || floor_init_extra < 0 ||
        floor_working_extra < 0 || safety_margin_percent < 0) {
        return AW_INVALID_ARGUMENT;
    }

    const jsize max_samples = std::numeric_limits<jsize>::max() / kMemoryObservationArraySize;
    if (loading_count > max_samples || working_count > max_samples) {
        return AW_INVALID_ARGUMENT;
    }
    const jsize loading_len = loading_count * kMemoryObservationArraySize;
    const jsize working_len = working_count * kMemoryObservationArraySize;
    if ((loading_count > 0 && !has_capacity(env, loading_observations, loading_len)) ||
        (working_count > 0 && !has_capacity(env, working_observations, working_len))) {
        return AW_INVALID_ARGUMENT;
    }

    std::array<jlong, kMemoryObservationArraySize> baseline_raw{};
    std::array<jlong, kMemoryObservationArraySize> resident_raw{};
    env->GetLongArrayRegion(baseline_observation, 0, kMemoryObservationArraySize,
                            baseline_raw.data());
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }
    env->GetLongArrayRegion(resident_observation, 0, kMemoryObservationArraySize,
                            resident_raw.data());
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_observation baseline{};
    aw_memory_observation resident{};
    if (!decode_observation(baseline_raw.data(), baseline) ||
        !decode_observation(resident_raw.data(), resident)) {
        return AW_INVALID_ARGUMENT;
    }

    std::vector<aw_memory_observation> loading;
    std::vector<aw_memory_observation> working;
    try {
        if (loading_count > 0) {
            std::vector<jlong> raw(static_cast<std::size_t>(loading_len));
            env->GetLongArrayRegion(loading_observations, 0, loading_len, raw.data());
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return AW_INVALID_ARGUMENT;
            }
            loading.resize(static_cast<std::size_t>(loading_count));
            for (std::size_t i = 0; i < loading.size(); ++i) {
                const std::size_t offset =
                    i * static_cast<std::size_t>(kMemoryObservationArraySize);
                if (!decode_observation(raw.data() + offset, loading[i])) {
                    return AW_INVALID_ARGUMENT;
                }
            }
        }
        if (working_count > 0) {
            std::vector<jlong> raw(static_cast<std::size_t>(working_len));
            env->GetLongArrayRegion(working_observations, 0, working_len, raw.data());
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return AW_INVALID_ARGUMENT;
            }
            working.resize(static_cast<std::size_t>(working_count));
            for (std::size_t i = 0; i < working.size(); ++i) {
                const std::size_t offset =
                    i * static_cast<std::size_t>(kMemoryObservationArraySize);
                if (!decode_observation(raw.data() + offset, working[i])) {
                    return AW_INVALID_ARGUMENT;
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }

    const aw_calibration_run run{
        baseline,
        loading.empty() ? nullptr : loading.data(),
        static_cast<std::uint64_t>(loading.size()),
        resident,
        working.empty() ? nullptr : working.data(),
        static_cast<std::uint64_t>(working.size()),
    };
    const aw_memory_estimate floor_est{
        static_cast<std::uint64_t>(floor_resident),
        static_cast<std::uint64_t>(floor_init_extra),
        static_cast<std::uint64_t>(floor_working_extra),
    };
    const aw_calibration_options options{
        static_cast<aw_calibration_metric>(metric),
        static_cast<std::uint32_t>(safety_margin_percent),
    };
    aw_calibration_result result{};
    const auto status = aw_calibrate_memory(&run, floor_est, &options, &result);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    std::array<jlong, kCalibrationResultArraySize> out{};
    out[0] = static_cast<jlong>(result.error);
    out[1] = static_cast<jlong>(result.has_observed);
    out[2] = static_cast<jlong>(result.has_recommended);
    if (result.has_observed) {
        if (!encode_estimate_for_jlong(result.observed, out[3], out[4], out[5])) {
            out[0] = static_cast<jlong>(AW_CALIBRATION_OVERFLOW);
            out[1] = 0;
            out[2] = 0;
            out[3] = 0;
            out[4] = 0;
            out[5] = 0;
            return write_values(env, out_result, out) ? AW_OK : AW_INTERNAL_ERROR;
        }
    }
    if (result.has_recommended) {
        if (!encode_estimate_for_jlong(result.recommended, out[6], out[7], out[8])) {
            out[0] = static_cast<jlong>(AW_CALIBRATION_OVERFLOW);
            out[2] = 0;
            out[6] = 0;
            out[7] = 0;
            out[8] = 0;
        }
    }
    return write_values(env, out_result, out) ? AW_OK : AW_INTERNAL_ERROR;
}

}  // extern "C"
