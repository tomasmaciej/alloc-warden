#include <jni.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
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
constexpr jsize kMemoryObservationArraySize = 15;
constexpr jsize kPressureResultArraySize = 22;

// Memory observation layout returned by nativeSampleMemory:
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

std::atomic<JavaVM*> g_jvm{nullptr};

JavaVM* capture_jvm(JNIEnv* env) noexcept {
    JavaVM* vm = g_jvm.load(std::memory_order_acquire);
    if (vm != nullptr || env == nullptr) {
        return vm;
    }
    if (env->GetJavaVM(&vm) == JNI_OK && vm != nullptr) {
        g_jvm.store(vm, std::memory_order_release);
        return vm;
    }
    return nullptr;
}

class ScopedJniEnv final {
   public:
    explicit ScopedJniEnv(JavaVM* vm) noexcept : vm_(vm) {
        if (vm_ == nullptr) {
            return;
        }
        void* raw_env = nullptr;
        const jint status = vm_->GetEnv(&raw_env, JNI_VERSION_1_6);
        if (status == JNI_OK) {
            env_ = static_cast<JNIEnv*>(raw_env);
            return;
        }
        if (status == JNI_EDETACHED) {
#if defined(__ANDROID__)
            JNIEnv* attached = nullptr;
            if (vm_->AttachCurrentThread(&attached, nullptr) == JNI_OK) {
                env_ = attached;
                attached_ = true;
            }
#else
            void* attached = nullptr;
            if (vm_->AttachCurrentThread(&attached, nullptr) == JNI_OK) {
                env_ = static_cast<JNIEnv*>(attached);
                attached_ = true;
            }
#endif
        }
    }

    ~ScopedJniEnv() {
        if (attached_ && vm_ != nullptr) {
            vm_->DetachCurrentThread();
        }
    }

    ScopedJniEnv(const ScopedJniEnv&) = delete;
    ScopedJniEnv& operator=(const ScopedJniEnv&) = delete;

    JNIEnv* get() const noexcept {
        return env_;
    }

   private:
    JavaVM* vm_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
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
            ScopedJniEnv env(vm);
            if (env.get() != nullptr) {
                env.get()->DeleteGlobalRef(adapter_ref);
            }
        }
    }
};

struct JniManagerState final {
    std::mutex mutex;
    std::vector<std::unique_ptr<JniResourceContext>> contexts;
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

struct JniSchedulerState;

struct JniTaskContext final {
    JavaVM* vm = nullptr;
    jobject callback_ref = nullptr;
    jmethodID execute_method = nullptr;
    std::shared_ptr<JniSchedulerState> scheduler_state;

    ~JniTaskContext() {
        if (callback_ref != nullptr && vm != nullptr) {
            ScopedJniEnv env(vm);
            if (env.get() != nullptr) {
                env.get()->DeleteGlobalRef(callback_ref);
            }
        }
    }
};

struct JniSchedulerState final {
    std::mutex mutex;
    std::unordered_map<JniTaskContext*, std::shared_ptr<JniTaskContext>> active_tasks;

    std::shared_ptr<JniTaskContext> detach_task(JniTaskContext* key) noexcept {
        std::lock_guard lock(mutex);
        const auto it = active_tasks.find(key);
        if (it == active_tasks.end()) {
            return nullptr;
        }
        auto owned = std::move(it->second);
        active_tasks.erase(it);
        return owned;
    }

    void clear_all_tasks() noexcept {
        std::unordered_map<JniTaskContext*, std::shared_ptr<JniTaskContext>> drained;
        {
            std::lock_guard lock(mutex);
            drained.swap(active_tasks);
        }
    }
};

struct JniSchedulerHandle final {
    aw_scheduler* scheduler = nullptr;
    std::shared_ptr<JniManagerState> manager_state;
    std::shared_ptr<JniSchedulerState> scheduler_state;

    ~JniSchedulerHandle() {
        // Joins all worker threads and drops the scheduler's retained ResourceManager first.
        aw_scheduler_destroy(scheduler);
        if (scheduler_state != nullptr) {
            scheduler_state->clear_all_tasks();
        }
    }
};

struct JniTaskHandle final {
    aw_task* task = nullptr;
    std::shared_ptr<JniSchedulerState> scheduler_state;
    JniTaskContext* context_key = nullptr;

    ~JniTaskHandle() {
        if (task != nullptr && scheduler_state != nullptr && context_key != nullptr) {
            aw_task_result ignored{};
            if (aw_task_wait(task, 0u, &ignored) == AW_OK) {
                scheduler_state->detach_task(context_key);
            }
        }
        aw_task_destroy(task);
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

bool encode_admission(const aw_admission_snapshot& snapshot,
                      std::array<jlong, kAdmissionSnapshotArraySize>& output) noexcept {
    if (!encode_optional(snapshot.remaining, output[0], output[1])) {
        return false;
    }
    output[2] = static_cast<jlong>(snapshot.revision);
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

    ScopedJniEnv scoped_env(ctx->vm);
    JNIEnv* env = scoped_env.get();
    if (env == nullptr) {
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
    env->DeleteLocalRef(local_resource);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (global_resource != nullptr) {
            env->DeleteGlobalRef(global_resource);
        }
        delete holder;
        return nullptr;
    }
    if (global_resource == nullptr) {
        delete holder;
        return nullptr;
    }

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
        ScopedJniEnv scoped_env(ctx->vm);
        JNIEnv* env = scoped_env.get();
        if (env != nullptr) {
            if (ctx->adapter_ref != nullptr && ctx->destroy_method != nullptr) {
                env->CallVoidMethod(ctx->adapter_ref, ctx->destroy_method, holder->global_ref);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                }
            }
            env->DeleteGlobalRef(holder->global_ref);
        }
    }

    delete holder;
}

aw_status jni_task_execute(void* context, void* resource, const aw_stop_token* stop) noexcept {
    auto* raw_ctx = static_cast<JniTaskContext*>(context);
    if (raw_ctx == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    std::shared_ptr<JniTaskContext> keep_alive;
    if (raw_ctx->scheduler_state != nullptr) {
        keep_alive = raw_ctx->scheduler_state->detach_task(raw_ctx);
    }

    auto* loaded = static_cast<JniLoadedResource*>(resource);
    if (loaded == nullptr || loaded->global_ref == nullptr || raw_ctx->vm == nullptr ||
        raw_ctx->callback_ref == nullptr || raw_ctx->execute_method == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    ScopedJniEnv scoped_env(raw_ctx->vm);
    JNIEnv* env = scoped_env.get();
    if (env == nullptr) {
        return AW_INTERNAL_ERROR;
    }

    const jint result = env->CallIntMethod(raw_ctx->callback_ref, raw_ctx->execute_method,
                                           loaded->global_ref, to_const_handle(stop));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return AW_INTERNAL_ERROR;
    }
    return static_cast<aw_status>(result);
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    g_jvm.store(vm, std::memory_order_release);
    return JNI_VERSION_1_6;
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
        return AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
    }

    aw_memory_probe* probe = nullptr;
    const auto status = aw_memory_probe_create(&probe);
    if (status != AW_OK) {
        return static_cast<jint>(status);
    }

    const jlong handle = to_handle(probe);
    if (!write_values(env, out_handle, std::array<jlong, 1>{handle})) {
        aw_memory_probe_destroy(probe);
        return AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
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
    return write_values(env, out_observation, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRefreshPressure(
    JNIEnv* env, jclass, jlong manager_handle, jlong probe_handle, jlong safety_reserve,
    jlong low_headroom, jint max_sample_age_ms, jboolean trim_on_critical, jlongArray out_result) {
    if (!has_capacity(env, out_result, kPressureResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kPressureResultArraySize>(env, out_result)) {
        return AW_OUT_OF_MEMORY;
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
    values[0] = static_cast<jlong>(result.pressure);
    if (!encode_bytes(result.observed_headroom, values[1]) ||
        !encode_optional(result.admission.remaining, values[3], values[4]) ||
        !encode_bytes(result.evicted, values[6])) {
        return AW_INTERNAL_ERROR;
    }
    values[2] = static_cast<jlong>(result.applied);
    values[5] = static_cast<jlong>(result.admission.revision);

    std::array<jlong, kMemoryObservationArraySize> observation_values{};
    if (!encode_observation(result.observation, observation_values)) {
        return AW_INTERNAL_ERROR;
    }
    for (std::size_t index = 0; index < observation_values.size(); ++index) {
        values[7 + index] = observation_values[index];
    }
    return write_values(env, out_result, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetMemory(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kMemorySnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemorySnapshotArraySize>(env, out_snapshot)) {
        return AW_OUT_OF_MEMORY;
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
    return write_values(env, out_snapshot, values) ? AW_OK : AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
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
                                                                             : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRegisterResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes, jobject lifecycle_adapter) {
    JavaVM* vm = capture_jvm(env);
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (vm == nullptr || manager_wrapper == nullptr || manager_wrapper->manager == nullptr ||
        manager_wrapper->state == nullptr || id == nullptr || lifecycle_adapter == nullptr ||
        resident_bytes < 0 || initialization_extra_bytes < 0 || working_extra_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    jclass adapter_class = env->GetObjectClass(lifecycle_adapter);
    if (adapter_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return AW_INVALID_ARGUMENT;
    }

    jmethodID load_method = env->GetMethodID(adapter_class, "load", "()Ljava/lang/Object;");
    if (env->ExceptionCheck() || load_method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(adapter_class);
        return AW_INVALID_ARGUMENT;
    }

    jmethodID destroy_method = env->GetMethodID(adapter_class, "destroy", "(Ljava/lang/Object;)V");
    env->DeleteLocalRef(adapter_class);
    if (env->ExceptionCheck() || destroy_method == nullptr) {
        env->ExceptionClear();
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

    JniResourceContext* raw_ctx = nullptr;
    try {
        auto ctx = std::make_unique<JniResourceContext>();
        ctx->vm = vm;
        ctx->adapter_ref = adapter_ref;
        ctx->load_method = load_method;
        ctx->destroy_method = destroy_method;
        raw_ctx = ctx.get();

        std::lock_guard lock(manager_wrapper->state->mutex);
        manager_wrapper->state->contexts.push_back(std::move(ctx));
    } catch (const std::bad_alloc&) {
        if (raw_ctx == nullptr) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (raw_ctx == nullptr) {
            env->DeleteGlobalRef(adapter_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    const aw_resource_spec spec{
        id_utf.get(),
        {static_cast<std::uint64_t>(resident_bytes),
         static_cast<std::uint64_t>(initialization_extra_bytes),
         static_cast<std::uint64_t>(working_extra_bytes)},
        jni_resource_load,
        jni_resource_destroy,
        raw_ctx,
    };

    const auto status = aw_manager_register(manager_wrapper->manager, &spec);
    if (status != AW_OK) {
        std::unique_ptr<JniResourceContext> discarded;
        {
            std::lock_guard lock(manager_wrapper->state->mutex);
            auto& contexts = manager_wrapper->state->contexts;
            const auto it =
                std::find_if(contexts.begin(), contexts.end(),
                             [raw_ctx](const std::unique_ptr<JniResourceContext>& entry) {
                                 return entry.get() == raw_ctx;
                             });
            if (it != contexts.end()) {
                discarded = std::move(*it);
                contexts.erase(it);
            }
        }
    }
    return static_cast<jint>(status);
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeAcquireResource(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlongArray out_lease_handle) {
    if (!has_capacity(env, out_lease_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_lease_handle)) {
        return AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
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
        return AW_OUT_OF_MEMORY;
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
               : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetResourceEstimate(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlongArray out_estimate) {
    if (!has_capacity(env, out_estimate, kMemoryEstimateArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemoryEstimateArraySize>(env, out_estimate)) {
        return AW_OUT_OF_MEMORY;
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
    return write_values(env, out_estimate, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL
Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeRaiseResourceEstimate(
    JNIEnv* env, jclass, jlong manager_handle, jstring id, jlong resident_bytes,
    jlong initialization_extra_bytes, jlong working_extra_bytes) {
    auto* manager_wrapper = from_handle<JniManagerHandle>(manager_handle);
    if (manager_wrapper == nullptr || manager_wrapper->manager == nullptr || id == nullptr ||
        resident_bytes < 0 || initialization_extra_bytes < 0 || working_extra_bytes < 0) {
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
    return static_cast<jint>(
        aw_manager_raise_estimate(manager_wrapper->manager, id_utf.get(), minimum));
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeGetAdmission(
    JNIEnv* env, jclass, jlong manager_handle, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kAdmissionSnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kAdmissionSnapshotArraySize>(env, out_snapshot)) {
        return AW_OUT_OF_MEMORY;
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
    return write_values(env, out_snapshot, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeUpdateAdmission(
    JNIEnv* env, jclass, jlong manager_handle, jlong expected_revision, jlong headroom_bytes,
    jboolean has_headroom, jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kAdmissionSnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kAdmissionSnapshotArraySize>(env, out_snapshot)) {
        return AW_OUT_OF_MEMORY;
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
    return write_values(env, out_snapshot, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeCreateScheduler(
    JNIEnv* env, jclass, jlong manager_handle, jint max_concurrent_tasks, jint max_pending_tasks,
    jlongArray out_scheduler_handle) {
    capture_jvm(env);
    if (!has_capacity(env, out_scheduler_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_scheduler_handle)) {
        return AW_OUT_OF_MEMORY;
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
        auto scheduler_state = std::make_shared<JniSchedulerState>();
        wrapper =
            new JniSchedulerHandle{scheduler, manager_wrapper->state, std::move(scheduler_state)};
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
        return AW_OUT_OF_MEMORY;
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

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeSchedulerSubmit(
    JNIEnv* env, jclass, jlong scheduler_handle, jstring id, jint priority, jobject task_callback,
    jlongArray out_task_handle) {
    JavaVM* vm = capture_jvm(env);
    if (!has_capacity(env, out_task_handle, kHandleArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kHandleArraySize>(env, out_task_handle)) {
        return AW_OUT_OF_MEMORY;
    }
    auto* scheduler_wrapper = from_handle<JniSchedulerHandle>(scheduler_handle);
    if (vm == nullptr || scheduler_wrapper == nullptr || scheduler_wrapper->scheduler == nullptr ||
        scheduler_wrapper->scheduler_state == nullptr || id == nullptr ||
        task_callback == nullptr) {
        return AW_INVALID_ARGUMENT;
    }

    ScopedUtfChars id_utf(env, id);
    if (id_utf.get() == nullptr || *id_utf.get() == '\0') {
        return AW_INVALID_ARGUMENT;
    }

    jclass callback_class = env->GetObjectClass(task_callback);
    if (callback_class == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return AW_INVALID_ARGUMENT;
    }

    jmethodID execute_method =
        env->GetMethodID(callback_class, "execute", "(Ljava/lang/Object;J)I");
    env->DeleteLocalRef(callback_class);
    if (env->ExceptionCheck() || execute_method == nullptr) {
        env->ExceptionClear();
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

    std::shared_ptr<JniTaskContext> task_ctx;
    JniTaskContext* raw_ctx = nullptr;
    try {
        task_ctx = std::make_shared<JniTaskContext>();
        task_ctx->vm = vm;
        task_ctx->callback_ref = callback_ref;
        task_ctx->execute_method = execute_method;
        task_ctx->scheduler_state = scheduler_wrapper->scheduler_state;
        raw_ctx = task_ctx.get();

        std::lock_guard lock(scheduler_wrapper->scheduler_state->mutex);
        scheduler_wrapper->scheduler_state->active_tasks.emplace(raw_ctx, task_ctx);
    } catch (const std::bad_alloc&) {
        if (task_ctx == nullptr) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        if (task_ctx == nullptr) {
            env->DeleteGlobalRef(callback_ref);
        }
        return AW_INTERNAL_ERROR;
    }

    aw_task* task = nullptr;
    const auto status = aw_scheduler_submit(scheduler_wrapper->scheduler, id_utf.get(),
                                            static_cast<aw_task_priority>(priority),
                                            jni_task_execute, raw_ctx, &task);
    if (status != AW_OK) {
        scheduler_wrapper->scheduler_state->detach_task(raw_ctx);
        return static_cast<jint>(status);
    }

    JniTaskHandle* wrapper = nullptr;
    try {
        wrapper = new JniTaskHandle{task, scheduler_wrapper->scheduler_state, raw_ctx};
    } catch (const std::bad_alloc&) {
        aw_task_result ignored{};
        if (aw_task_wait(task, 0u, &ignored) == AW_OK) {
            scheduler_wrapper->scheduler_state->detach_task(raw_ctx);
        }
        aw_task_destroy(task);
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        aw_task_result ignored{};
        if (aw_task_wait(task, 0u, &ignored) == AW_OK) {
            scheduler_wrapper->scheduler_state->detach_task(raw_ctx);
        }
        aw_task_destroy(task);
        return AW_INTERNAL_ERROR;
    }

    const jlong handle = to_handle(wrapper);
    if (!write_values(env, out_task_handle, std::array<jlong, 1>{handle})) {
        delete wrapper;
        return AW_OUT_OF_MEMORY;
    }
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
        return AW_OUT_OF_MEMORY;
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
                                                                                : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeTaskWait(
    JNIEnv* env, jclass, jlong task_handle, jlong timeout_ms, jintArray out_result) {
    if (!has_capacity(env, out_result, kTaskResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_int_values<kTaskResultArraySize>(env, out_result)) {
        return AW_OUT_OF_MEMORY;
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

    if (task_wrapper->scheduler_state != nullptr && task_wrapper->context_key != nullptr) {
        task_wrapper->scheduler_state->detach_task(task_wrapper->context_key);
    }

    const std::array<jint, kTaskResultArraySize> values{
        static_cast<jint>(result.status),
        static_cast<jint>(result.acquire_status),
        static_cast<jint>(result.callback_status),
    };
    return write_int_values(env, out_result, values) ? AW_OK : AW_OUT_OF_MEMORY;
}

JNIEXPORT jint JNICALL Java_io_github_tomasmaciej_allocwarden_NativeBridge_nativeStopRequested(
    JNIEnv* env, jclass, jlong stop_token_handle, jbooleanArray out_requested) {
    if (!has_capacity(env, out_requested, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_bool_values<1>(env, out_requested)) {
        return AW_OUT_OF_MEMORY;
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
    return write_bool_values(env, out_requested, std::array<jboolean, 1>{value}) ? AW_OK
                                                                                 : AW_OUT_OF_MEMORY;
}

}  // extern "C"
