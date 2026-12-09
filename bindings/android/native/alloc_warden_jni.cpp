#include <jni.h>

#include <array>
#include <cstdint>
#include <limits>

#include "alloc_warden/alloc_warden.h"

namespace {

static_assert(sizeof(jlong) >= sizeof(void*), "jlong must be able to hold a native pointer");

constexpr jsize kHandleArraySize = 1;
constexpr jsize kMemorySnapshotArraySize = 3;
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

template <typename T>
T* from_handle(jlong handle) noexcept {
    return reinterpret_cast<T*>(static_cast<std::uintptr_t>(handle));
}

template <typename T>
jlong to_handle(T* pointer) noexcept {
    return static_cast<jlong>(reinterpret_cast<std::uintptr_t>(pointer));
}

bool has_capacity(JNIEnv* env, jlongArray output, jsize required) noexcept {
    return output != nullptr && env->GetArrayLength(output) >= required;
}

template <std::size_t Size>
bool write_values(JNIEnv* env, jlongArray output, const std::array<jlong, Size>& values) noexcept {
    env->SetLongArrayRegion(output, 0, static_cast<jsize>(Size), values.data());
    return !env->ExceptionCheck();
}

template <std::size_t Size>
bool clear_values(JNIEnv* env, jlongArray output) noexcept {
    return write_values(env, output, std::array<jlong, Size>{});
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

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeAbiVersion(JNIEnv*, jclass) {
    return static_cast<jint>(aw_abi_version());
}

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeCreateManager(
    JNIEnv* env, jclass, jlong budget_bytes, jint eviction_policy, jlongArray out_handle) {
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

    const jlong handle = to_handle(manager);
    if (!write_values(env, out_handle, std::array<jlong, 1>{handle})) {
        aw_manager_destroy(manager);
        return AW_OUT_OF_MEMORY;
    }
    return AW_OK;
}

JNIEXPORT void JNICALL
Java_dev_allocwarden_NativeBridge_nativeDestroyManager(JNIEnv*, jclass, jlong manager_handle) {
    aw_manager_destroy(from_handle<aw_manager>(manager_handle));
}

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeCreateMemoryProbe(
    JNIEnv* env, jclass, jlongArray out_handle) {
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

JNIEXPORT void JNICALL
Java_dev_allocwarden_NativeBridge_nativeDestroyMemoryProbe(JNIEnv*, jclass, jlong probe_handle) {
    aw_memory_probe_destroy(from_handle<aw_memory_probe>(probe_handle));
}

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeSampleMemory(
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

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeRefreshPressure(
    JNIEnv* env, jclass, jlong manager_handle, jlong probe_handle, jlong safety_reserve,
    jlong low_headroom, jint max_sample_age_ms, jboolean trim_on_critical, jlongArray out_result) {
    if (!has_capacity(env, out_result, kPressureResultArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kPressureResultArraySize>(env, out_result)) {
        return AW_OUT_OF_MEMORY;
    }
    if (!from_handle<aw_manager>(manager_handle) || !from_handle<aw_memory_probe>(probe_handle) ||
        safety_reserve < 0 || low_headroom < 0 || max_sample_age_ms <= 0 ||
        (trim_on_critical != JNI_FALSE && trim_on_critical != JNI_TRUE)) {
        return AW_INVALID_ARGUMENT;
    }

    const aw_pressure_options options{
        static_cast<std::uint64_t>(safety_reserve), static_cast<std::uint64_t>(low_headroom),
        static_cast<std::uint32_t>(max_sample_age_ms), trim_on_critical == JNI_TRUE ? 1u : 0u};
    aw_pressure_result result{};
    const auto status =
        aw_manager_refresh_pressure(from_handle<aw_manager>(manager_handle),
                                    from_handle<aw_memory_probe>(probe_handle), &options, &result);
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

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeGetMemory(JNIEnv* env, jclass,
                                                                         jlong manager_handle,
                                                                         jlongArray out_snapshot) {
    if (!has_capacity(env, out_snapshot, kMemorySnapshotArraySize)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<kMemorySnapshotArraySize>(env, out_snapshot)) {
        return AW_OUT_OF_MEMORY;
    }
    if (!from_handle<aw_manager>(manager_handle)) {
        return AW_INVALID_ARGUMENT;
    }

    aw_memory_snapshot snapshot{};
    const auto status = aw_manager_get_memory(from_handle<aw_manager>(manager_handle), &snapshot);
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

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeSetBudget(JNIEnv*, jclass,
                                                                         jlong manager_handle,
                                                                         jlong budget_bytes) {
    if (!from_handle<aw_manager>(manager_handle) || budget_bytes < 0) {
        return AW_INVALID_ARGUMENT;
    }
    return static_cast<jint>(aw_manager_set_budget(from_handle<aw_manager>(manager_handle),
                                                   static_cast<std::uint64_t>(budget_bytes)));
}

JNIEXPORT jint JNICALL Java_dev_allocwarden_NativeBridge_nativeTrimIdle(JNIEnv* env, jclass,
                                                                        jlong manager_handle,
                                                                        jlongArray out_count) {
    if (!has_capacity(env, out_count, 1)) {
        return AW_INVALID_ARGUMENT;
    }
    if (!clear_values<1>(env, out_count)) {
        return AW_OUT_OF_MEMORY;
    }
    if (!from_handle<aw_manager>(manager_handle)) {
        return AW_INVALID_ARGUMENT;
    }

    std::uint64_t count = 0;
    const auto status = aw_manager_trim_idle(from_handle<aw_manager>(manager_handle), &count);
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

}  // extern "C"
