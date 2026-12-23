cmake_minimum_required(VERSION 3.22)
project(AllocWarden VERSION 0.3.0 LANGUAGES C CXX)

option(ALLOC_WARDEN_ENABLE_SANITIZERS "Enable ASan and UBSan (GCC/Clang)" OFF)
option(ALLOC_WARDEN_ENABLE_TSAN "Enable ThreadSanitizer (GCC/Clang)" OFF)
option(ALLOC_WARDEN_BUILD_SHARED "Build AllocWarden shared C ABI library (AllocWarden::CShared)" OFF)
option(ALLOC_WARDEN_BUILD_TESTS "Build AllocWarden test suite" ${PROJECT_IS_TOP_LEVEL})
option(ALLOC_WARDEN_BUILD_JNI_TESTS "Build desktop JVM JNI smoke tests when JDK is available" ON)
option(ALLOC_WARDEN_BUILD_BENCHMARKS "Build AllocWarden microbenchmarks" OFF)
option(ALLOC_WARDEN_INSTALL "Generate CMake install, export, and pkg-config targets" ${PROJECT_IS_TOP_LEVEL})

find_package(Threads REQUIRED)
set(ALLOC_WARDEN_SOURCES
    src/alloc_warden/alloc_warden.cpp
    src/alloc_warden/memory_governor.cpp
    src/alloc_warden/resource_manager.cpp
    src/alloc_warden/task_scheduler.cpp
    src/alloc_warden/memory_probe.cpp
    src/alloc_warden/memory_pressure.cpp
    src/alloc_warden/memory_calibration.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    # Android shares the Linux procfs memory interfaces used by this backend.
    list(APPEND ALLOC_WARDEN_SOURCES src/alloc_warden/linux_memory_probe.cpp)
elseif(APPLE)
    list(APPEND ALLOC_WARDEN_SOURCES src/alloc_warden/apple_memory_probe.cpp)
elseif(WIN32)
    list(APPEND ALLOC_WARDEN_SOURCES src/alloc_warden/windows_memory_probe.cpp)
endif()

add_library(alloc_warden STATIC ${ALLOC_WARDEN_SOURCES})
add_library(AllocWarden::Runtime ALIAS alloc_warden)
target_compile_features(alloc_warden PUBLIC cxx_std_20)
target_include_directories(alloc_warden PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>")
target_link_libraries(alloc_warden PUBLIC Threads::Threads)

set(AW_NEEDS_EXPERIMENTAL_LIBRARY OFF)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
    include(CheckCXXSourceCompiles)
    set(_aw_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
    set(_aw_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
    set(_aw_jthread_probe_code "
        #include <stop_token>
        #include <thread>
        int main() {
            std::stop_source src;
            std::stop_token tok = src.get_token();
            std::jthread t([] {});
            return tok.stop_requested() ? 1 : 0;
        }
    ")
    list(APPEND CMAKE_REQUIRED_LIBRARIES Threads::Threads)
    set(CMAKE_REQUIRED_FLAGS "${_aw_saved_required_flags} -std=c++20")
    check_cxx_source_compiles("${_aw_jthread_probe_code}" AW_HAS_JTHREAD_STOP_TOKEN)
    if(NOT AW_HAS_JTHREAD_STOP_TOKEN)
        set(CMAKE_REQUIRED_FLAGS "${_aw_saved_required_flags} -std=c++20 -fexperimental-library")
        check_cxx_source_compiles("${_aw_jthread_probe_code}" AW_HAS_JTHREAD_EXPERIMENTAL)
        if(AW_HAS_JTHREAD_EXPERIMENTAL)
            set(AW_NEEDS_EXPERIMENTAL_LIBRARY ON)
        endif()
    endif()
    set(CMAKE_REQUIRED_FLAGS "${_aw_saved_required_flags}")
    set(CMAKE_REQUIRED_LIBRARIES "${_aw_saved_required_libraries}")
endif()
if(AW_NEEDS_EXPERIMENTAL_LIBRARY)
    target_compile_options(alloc_warden PUBLIC -fexperimental-library)
    target_link_options(alloc_warden PUBLIC -fexperimental-library)
endif()

set_target_properties(alloc_warden PROPERTIES
    EXPORT_NAME Runtime
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    target_compile_definitions(alloc_warden PRIVATE ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE=1)
elseif(APPLE)
    target_compile_definitions(alloc_warden PRIVATE ALLOC_WARDEN_HAS_APPLE_MEMORY_PROBE=1)
elseif(WIN32)
    target_compile_definitions(alloc_warden PRIVATE ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE=1)
endif()
if(MSVC)
    target_compile_options(alloc_warden PRIVATE /W4)
else()
    target_compile_options(alloc_warden PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
endif()

if(ALLOC_WARDEN_BUILD_SHARED)
    # Stable C ABI shared library exporting strictly AW_API symbols.
    # C++ consumers and internal C++ tests link against static AllocWarden::Runtime.
    add_library(alloc_warden_shared SHARED ${ALLOC_WARDEN_SOURCES})
    add_library(AllocWarden::CShared ALIAS alloc_warden_shared)
    target_compile_features(alloc_warden_shared PRIVATE cxx_std_20)
    target_include_directories(alloc_warden_shared PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>")
    target_link_libraries(alloc_warden_shared PRIVATE Threads::Threads)
    target_compile_definitions(alloc_warden_shared PRIVATE AW_SHARED_BUILD INTERFACE AW_SHARED)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
        target_compile_definitions(alloc_warden_shared PRIVATE ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE=1)
    elseif(APPLE)
        target_compile_definitions(alloc_warden_shared PRIVATE ALLOC_WARDEN_HAS_APPLE_MEMORY_PROBE=1)
    elseif(WIN32)
        target_compile_definitions(alloc_warden_shared PRIVATE ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE=1)
    endif()
    set_target_properties(alloc_warden_shared PROPERTIES
        OUTPUT_NAME alloc_warden_c
        EXPORT_NAME CShared
        VERSION ${PROJECT_VERSION}
        SOVERSION 1
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    if(AW_NEEDS_EXPERIMENTAL_LIBRARY)
        target_compile_options(alloc_warden_shared PRIVATE -fexperimental-library)
        target_link_options(alloc_warden_shared PRIVATE -fexperimental-library)
    endif()
    if(MSVC)
        target_compile_options(alloc_warden_shared PRIVATE /W4)
    else()
        target_compile_options(alloc_warden_shared PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
            set(ALLOC_WARDEN_C_VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/alloc_warden/alloc_warden_c.version")
            target_link_options(alloc_warden_shared PRIVATE "-Wl,--version-script=${ALLOC_WARDEN_C_VERSION_SCRIPT}")
            set_target_properties(alloc_warden_shared PROPERTIES LINK_DEPENDS "${ALLOC_WARDEN_C_VERSION_SCRIPT}")
        elseif(APPLE)
            set(ALLOC_WARDEN_C_EXPORTS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/src/alloc_warden/alloc_warden_c.exports")
            target_link_options(alloc_warden_shared PRIVATE "-Wl,-exported_symbols_list,${ALLOC_WARDEN_C_EXPORTS_FILE}")
            set_target_properties(alloc_warden_shared PROPERTIES LINK_DEPENDS "${ALLOC_WARDEN_C_EXPORTS_FILE}")
        endif()
    endif()
endif()

if(ALLOC_WARDEN_ENABLE_SANITIZERS AND ALLOC_WARDEN_ENABLE_TSAN)
    message(FATAL_ERROR "ASan/UBSan and TSan cannot be enabled simultaneously")
endif()
if(ALLOC_WARDEN_ENABLE_SANITIZERS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
        target_compile_options(alloc_warden PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(alloc_warden PUBLIC -fsanitize=address,undefined)
        if(ALLOC_WARDEN_BUILD_SHARED)
            target_compile_options(alloc_warden_shared PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(alloc_warden_shared PUBLIC -fsanitize=address,undefined)
        endif()
    else()
        message(FATAL_ERROR "Sanitizer option requires GCC or Clang with GNU-style flags")
    endif()
elseif(ALLOC_WARDEN_ENABLE_TSAN)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
        target_compile_options(alloc_warden PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(alloc_warden PUBLIC -fsanitize=thread)
        if(ALLOC_WARDEN_BUILD_SHARED)
            target_compile_options(alloc_warden_shared PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
            target_link_options(alloc_warden_shared PUBLIC -fsanitize=thread)
        endif()
    else()
        message(FATAL_ERROR "ThreadSanitizer option requires GCC or Clang with GNU-style flags")
    endif()
endif()


if(ALLOC_WARDEN_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    target_include_directories(alloc_warden PUBLIC "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
    set(ALLOC_WARDEN_INSTALL_TARGETS alloc_warden)
    if(ALLOC_WARDEN_BUILD_SHARED)
        target_include_directories(alloc_warden_shared PUBLIC "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
        list(APPEND ALLOC_WARDEN_INSTALL_TARGETS alloc_warden_shared)
    endif()

    install(TARGETS ${ALLOC_WARDEN_INSTALL_TARGETS}
        EXPORT AllocWardenTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )

    set(ALLOC_WARDEN_PUBLIC_HEADERS
        src/alloc_warden/alloc_warden.h
        src/alloc_warden/memory_calibration.hpp
        src/alloc_warden/memory_governor.hpp
        src/alloc_warden/memory_pressure.hpp
        src/alloc_warden/memory_probe.hpp
        src/alloc_warden/resource.hpp
        src/alloc_warden/resource_manager.hpp
        src/alloc_warden/task_scheduler.hpp
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
        list(APPEND ALLOC_WARDEN_PUBLIC_HEADERS src/alloc_warden/linux_memory_probe.hpp)
    elseif(APPLE)
        list(APPEND ALLOC_WARDEN_PUBLIC_HEADERS src/alloc_warden/apple_memory_probe.hpp)
    elseif(WIN32)
        list(APPEND ALLOC_WARDEN_PUBLIC_HEADERS src/alloc_warden/windows_memory_probe.hpp)
    endif()

    install(FILES ${ALLOC_WARDEN_PUBLIC_HEADERS}
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/alloc_warden"
    )
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/alloc_warden_installed.modulemap"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/alloc_warden"
        RENAME "module.modulemap"
    )

    set(ALLOC_WARDEN_CMAKE_CONFIG_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/AllocWarden")

    install(EXPORT AllocWardenTargets
        FILE AllocWardenTargets.cmake
        NAMESPACE AllocWarden::
        DESTINATION "${ALLOC_WARDEN_CMAKE_CONFIG_DIR}"
    )

    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/AllocWardenConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/AllocWardenConfig.cmake"
        INSTALL_DESTINATION "${ALLOC_WARDEN_CMAKE_CONFIG_DIR}"
    )

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/AllocWardenConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion
    )

    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/AllocWardenConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/AllocWardenConfigVersion.cmake"
        DESTINATION "${ALLOC_WARDEN_CMAKE_CONFIG_DIR}"
    )

    if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
        set(ALLOC_WARDEN_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
        set(ALLOC_WARDEN_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
    else()
        file(RELATIVE_PATH _aw_pc_prefix_rel
            "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
            "${CMAKE_CURRENT_BINARY_DIR}")
        string(REGEX REPLACE "/$" "" _aw_pc_prefix_rel "${_aw_pc_prefix_rel}")
        set(ALLOC_WARDEN_PC_PREFIX "\${pcfiledir}/${_aw_pc_prefix_rel}")
        set(ALLOC_WARDEN_PC_LIBDIR "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
    endif()
    if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
        set(ALLOC_WARDEN_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
    else()
        set(ALLOC_WARDEN_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
    endif()
    if(APPLE)
        set(ALLOC_WARDEN_PC_LIBS_PRIVATE "-lc++ -pthread")
    elseif(UNIX)
        set(ALLOC_WARDEN_PC_LIBS_PRIVATE "-lstdc++ -pthread")
    else()
        set(ALLOC_WARDEN_PC_LIBS_PRIVATE "")
    endif()

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/alloc_warden.pc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden.pc"
        @ONLY
    )
    set(ALLOC_WARDEN_PC_FILES "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden.pc")

    if(ALLOC_WARDEN_BUILD_SHARED)
        configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/alloc_warden_c.pc.in"
            "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden_c.pc"
            @ONLY
        )
        list(APPEND ALLOC_WARDEN_PC_FILES "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden_c.pc")
    endif()

    install(FILES ${ALLOC_WARDEN_PC_FILES}
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
    )

    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
        "${CMAKE_CURRENT_SOURCE_DIR}/NOTICE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/AllocWarden"
    )
endif()

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
endif()
if(BUILD_TESTING AND ALLOC_WARDEN_BUILD_TESTS)
    if(ALLOC_WARDEN_BUILD_SHARED)
        set(ALLOC_WARDEN_C_API_TEST_LIB AllocWarden::CShared)
    else()
        set(ALLOC_WARDEN_C_API_TEST_LIB AllocWarden::Runtime)
    endif()
    add_executable(alloc_warden_c_api_integration_tests tests/c_api_integration_tests.c)
    target_link_libraries(alloc_warden_c_api_integration_tests PRIVATE ${ALLOC_WARDEN_C_API_TEST_LIB})
    set_target_properties(alloc_warden_c_api_integration_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    foreach(test_name IN ITEMS scheduler errors lifetime admission probe calibration estimate invalid
            submit_ex stop_callback unregister stats pressure_controller scheduler_aging
            submit_multi_ex)
        add_test(NAME c_api_integration_${test_name} COMMAND alloc_warden_c_api_integration_tests ${test_name})
        set_tests_properties(c_api_integration_${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(alloc_warden_c_api_scheduler_thread_tests tests/c_api_scheduler_thread_tests.cpp)
    target_compile_features(alloc_warden_c_api_scheduler_thread_tests PRIVATE cxx_std_20)
    target_link_libraries(alloc_warden_c_api_scheduler_thread_tests PRIVATE ${ALLOC_WARDEN_C_API_TEST_LIB} Threads::Threads)
    add_test(NAME c_api_integration_cancel COMMAND alloc_warden_c_api_scheduler_thread_tests)
    set_tests_properties(c_api_integration_cancel PROPERTIES TIMEOUT 20)
    add_executable(alloc_warden_c_api_tests tests/c_api_tests.c)
    target_link_libraries(alloc_warden_c_api_tests PRIVATE ${ALLOC_WARDEN_C_API_TEST_LIB})
    set_target_properties(alloc_warden_c_api_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    foreach(test_name IN ITEMS c_api_version c_api_invalid c_api_lifecycle c_api_budget c_api_lru
            c_api_load_failure c_api_lease_lifetime c_api_descriptor_copy c_api_trim
            c_api_unregister c_api_register_ex c_api_shared_lease c_api_pinning_weights)
        add_test(NAME ${test_name} COMMAND alloc_warden_c_api_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(alloc_warden_c_api_thread_tests tests/c_api_thread_tests.cpp)
    target_compile_features(alloc_warden_c_api_thread_tests PRIVATE cxx_std_20)
    target_link_libraries(alloc_warden_c_api_thread_tests PRIVATE ${ALLOC_WARDEN_C_API_TEST_LIB} Threads::Threads)
    add_test(NAME c_api_threaded COMMAND alloc_warden_c_api_thread_tests)
    set_tests_properties(c_api_threaded PROPERTIES TIMEOUT 20)
    add_executable(alloc_warden_tests tests/runtime_tests.cpp)
    target_link_libraries(alloc_warden_tests PRIVATE AllocWarden::Runtime)
    foreach(test_name IN ITEMS reservation overflow move lifetime concurrency lifecycle busy budget failure trim
            loading_transition unloading_transition lru_eviction eviction_protection concurrent_acquire
            cross_thread_lease concurrent_lifetime multi_eviction concurrent_budget
            lru_deterministic_order batch_eviction_atomic trim_idle_batch_atomic
            unregister_lifecycle unregister_transitions unregister_during_eviction set_estimate
            set_estimate_transitions manager_stats cancellable_factory_lifecycle
            shared_lease_lifecycle pinning_and_eviction_weights)
        add_test(NAME ${test_name} COMMAND alloc_warden_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(alloc_warden_scheduler_tests tests/task_scheduler_tests.cpp)
    target_link_libraries(alloc_warden_scheduler_tests PRIVATE AllocWarden::Runtime)
    foreach(test_name IN ITEMS scheduler_fifo_priority scheduler_pending_cancel scheduler_running_cancel
            scheduler_loading_cancel scheduler_parallel scheduler_same_resource scheduler_queue_limit
            scheduler_resource_errors scheduler_exception scheduler_shutdown scheduler_lifetime
            scheduler_invalid scheduler_cancel_race scheduler_eviction scheduler_stop_callback
            scheduler_parallel_budget scheduler_concurrent_submit
            scheduler_completion_callback scheduler_concurrent_stop scheduler_large_queue_priority
            scheduler_stats scheduler_cancellable_factory scheduler_priority_aging
            scheduler_multi_resource scheduler_multi_resource_anti_starvation)
        add_test(NAME ${test_name} COMMAND alloc_warden_scheduler_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(alloc_warden_memory_pressure_tests tests/memory_pressure_tests.cpp)
    target_link_libraries(alloc_warden_memory_pressure_tests PRIVATE AllocWarden::Runtime)
    foreach(test_name IN ITEMS pressure_disabled pressure_classification pressure_unknown
            pressure_credit pressure_logical_budget pressure_trim pressure_inflight
            pressure_failed_factory pressure_sample_race pressure_parallel pressure_scheduler pressure_limits
            pressure_extreme_timestamp pressure_hysteresis_transitions
            pressure_hysteresis_edge_cases pressure_hysteresis_concurrent_refresh)
        add_test(NAME ${test_name} COMMAND alloc_warden_memory_pressure_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(alloc_warden_memory_calibration_tests tests/memory_calibration_tests.cpp)
    target_link_libraries(alloc_warden_memory_calibration_tests PRIVATE AllocWarden::Runtime)
    foreach(test_name IN ITEMS calibration_pss calibration_rss calibration_missing
            calibration_chronology calibration_floors calibration_rounding calibration_overflow
            calibration_manager calibration_transitions calibration_concurrent calibration_admission
            calibration_scheduler)
        add_test(NAME ${test_name} COMMAND alloc_warden_memory_calibration_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
    endforeach()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(alloc_warden_memory_probe_tests tests/memory_probe_tests.cpp)
        target_link_libraries(alloc_warden_memory_probe_tests PRIVATE AllocWarden::Runtime)
        foreach(test_name IN ITEMS memory_probe_basic memory_probe_detailed memory_probe_missing
                memory_probe_malformed memory_probe_overflow memory_probe_partial
                memory_probe_live memory_probe_budget_independence memory_probe_concurrent
                memory_probe_cgroup_v2_limit memory_probe_cgroup_v2_unlimited
                memory_probe_cgroup_v2_hierarchy memory_probe_cgroup_v2_over_limit
                memory_probe_cgroup_v2_root_namespace memory_probe_cgroup_v2_malformed_and_missing
                memory_probe_cgroup_v2_path_traversal memory_probe_cgroup_v2_hybrid_lines
                memory_probe_cgroup_v2_pressure_integration memory_probe_cgroup_v2_disabled
                memory_probe_cgroup_v2_inactive_file
                memory_probe_cgroup_v2_host_namespace_fallback)
            add_test(NAME ${test_name} COMMAND alloc_warden_memory_probe_tests ${test_name})
            set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
        endforeach()
    elseif(APPLE)
        add_executable(alloc_warden_apple_memory_probe_tests tests/apple_memory_probe_tests.cpp)
        target_link_libraries(alloc_warden_apple_memory_probe_tests PRIVATE AllocWarden::Runtime)
        foreach(test_name IN ITEMS apple_probe_basic apple_probe_detailed
                apple_probe_pressure apple_probe_concurrent)
            add_test(NAME ${test_name} COMMAND alloc_warden_apple_memory_probe_tests ${test_name})
            set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
        endforeach()
    elseif(WIN32)
        add_executable(alloc_warden_windows_memory_probe_tests tests/windows_memory_probe_tests.cpp)
        target_link_libraries(alloc_warden_windows_memory_probe_tests PRIVATE AllocWarden::Runtime)
        if(MSVC)
            target_compile_options(alloc_warden_windows_memory_probe_tests PRIVATE /W4)
        else()
            target_compile_options(alloc_warden_windows_memory_probe_tests PRIVATE
                -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
        endif()
        foreach(test_name IN ITEMS windows_probe_basic windows_probe_detailed
                windows_probe_pressure windows_probe_concurrent)
            add_test(NAME ${test_name} COMMAND alloc_warden_windows_memory_probe_tests ${test_name})
            set_tests_properties(${test_name} PROPERTIES TIMEOUT 20)
        endforeach()
    endif()

    add_executable(alloc_warden_stress_tests tests/stress_tests.cpp)
    target_link_libraries(alloc_warden_stress_tests PRIVATE AllocWarden::Runtime)
    if(MSVC)
        target_compile_options(alloc_warden_stress_tests PRIVATE /W4)
    else()
        target_compile_options(alloc_warden_stress_tests PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
    endif()
    foreach(test_name IN ITEMS stress_lru_trim_contention stress_scheduler_cancel_stop_callbacks
            stress_pressure_admission_race stress_c_api_multithread stress_scheduler_burst_queue
            stress_unregister_set_estimate_contention stress_hysteresis_and_stats_contention
            stress_cancellable_factory_contention stress_scheduler_priority_aging_contention
            stress_scheduler_multi_resource_deadlock_free
            stress_shared_lease_and_pinning_contention)
        add_test(NAME ${test_name} COMMAND alloc_warden_stress_tests ${test_name})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 60 LABELS "stress")
    endforeach()

    # The JNI bridge can be exercised on a desktop JVM without an Android device.
    # Android builds compile the same source through bindings/android/CMakeLists.txt.
    if(NOT ANDROID AND ALLOC_WARDEN_BUILD_JNI_TESTS)
        find_package(JNI QUIET)
        find_package(Java QUIET COMPONENTS Runtime Development)
        if(JNI_FOUND AND Java_FOUND)
            add_library(alloc_warden_android_jni_host SHARED
                bindings/android/native/alloc_warden_jni.cpp
            )
            target_include_directories(alloc_warden_android_jni_host PRIVATE ${JNI_INCLUDE_DIRS})
            target_compile_features(alloc_warden_android_jni_host PRIVATE cxx_std_20)
            target_link_libraries(alloc_warden_android_jni_host PRIVATE AllocWarden::Runtime)
            if(MSVC)
                target_compile_options(alloc_warden_android_jni_host PRIVATE /W4)
            else()
                target_compile_options(alloc_warden_android_jni_host PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
                if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                    set(ALLOC_WARDEN_JNI_VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/bindings/android/native/alloc_warden_android.version")
                    target_link_options(alloc_warden_android_jni_host PRIVATE "-Wl,--version-script=${ALLOC_WARDEN_JNI_VERSION_SCRIPT}")
                    set_target_properties(alloc_warden_android_jni_host PROPERTIES LINK_DEPENDS "${ALLOC_WARDEN_JNI_VERSION_SCRIPT}")
                endif()
            endif()
            set_target_properties(alloc_warden_android_jni_host PROPERTIES
                OUTPUT_NAME alloc_warden_android
                CXX_EXTENSIONS OFF
                CXX_VISIBILITY_PRESET hidden
                VISIBILITY_INLINES_HIDDEN ON
            )

            set(ALLOC_WARDEN_JNI_TEST_CLASSES "${CMAKE_CURRENT_BINARY_DIR}/android-jni-test-classes")
            set(ALLOC_WARDEN_JNI_TEST_CLASS
                "${ALLOC_WARDEN_JNI_TEST_CLASSES}/io/github/tomasmaciej/allocwarden/NativeBridgeSmokeTest.class")
            add_custom_command(
                OUTPUT "${ALLOC_WARDEN_JNI_TEST_CLASS}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${ALLOC_WARDEN_JNI_TEST_CLASSES}"
                COMMAND "${Java_JAVAC_EXECUTABLE}" -d "${ALLOC_WARDEN_JNI_TEST_CLASSES}"
                    "${PROJECT_SOURCE_DIR}/tests/android_jni/NativeBridge.java"
                    "${PROJECT_SOURCE_DIR}/tests/android_jni/NativeBridgeSmokeTest.java"
                DEPENDS
                    tests/android_jni/NativeBridge.java
                    tests/android_jni/NativeBridgeSmokeTest.java
                VERBATIM
                COMMENT "Compiling Android JNI smoke-test classes"
            )
            add_custom_target(alloc_warden_android_jni_java_tests ALL
                DEPENDS "${ALLOC_WARDEN_JNI_TEST_CLASS}")
            add_dependencies(alloc_warden_android_jni_java_tests alloc_warden_android_jni_host)
            if(NOT ALLOC_WARDEN_ENABLE_SANITIZERS AND NOT ALLOC_WARDEN_ENABLE_TSAN)
                add_test(NAME android_jni_smoke
                    COMMAND "${Java_JAVA_EXECUTABLE}"
                        -Xcheck:jni
                        "-Djava.library.path=$<TARGET_FILE_DIR:alloc_warden_android_jni_host>"
                        -cp "${ALLOC_WARDEN_JNI_TEST_CLASSES}"
                        io.github.tomasmaciej.allocwarden.NativeBridgeSmokeTest)
                set_tests_properties(android_jni_smoke PROPERTIES TIMEOUT 20)
            else()
                message(STATUS "Desktop JVM JNI smoke test is skipped with sanitizers")
            endif()
        else()
            message(STATUS "JNI/JDK not found; desktop JNI smoke test is disabled")
        endif()
    endif()
endif()


if(ALLOC_WARDEN_BUILD_BENCHMARKS)
    add_executable(alloc_warden_benchmarks benchmarks/alloc_warden_benchmarks.cpp)
    target_compile_features(alloc_warden_benchmarks PRIVATE cxx_std_20)
    target_link_libraries(alloc_warden_benchmarks PRIVATE AllocWarden::Runtime)
    set_target_properties(alloc_warden_benchmarks PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(alloc_warden_benchmarks PRIVATE /W4)
    else()
        target_compile_options(alloc_warden_benchmarks PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
    endif()
    if(BUILD_TESTING AND ALLOC_WARDEN_BUILD_TESTS)
        add_test(NAME benchmarks_smoke COMMAND alloc_warden_benchmarks --quick)
        set_tests_properties(benchmarks_smoke PROPERTIES TIMEOUT 60 LABELS "benchmark")
    endif()
endif()

# Explicit developer targets: normal builds never modify source files.
if(PROJECT_IS_TOP_LEVEL)
    find_program(CLANG_FORMAT_EXECUTABLE NAMES clang-format clang-format-22 clang-format-21 clang-format-20 clang-format-19 clang-format-18 clang-format-17 clang-format-16)
    file(GLOB_RECURSE ALLOC_WARDEN_FORMAT_FILES CONFIGURE_DEPENDS
        "${PROJECT_SOURCE_DIR}/src/*.hpp" "${PROJECT_SOURCE_DIR}/src/*.h"
        "${PROJECT_SOURCE_DIR}/src/*.cpp" "${PROJECT_SOURCE_DIR}/src/*.c"
        "${PROJECT_SOURCE_DIR}/tests/*.hpp" "${PROJECT_SOURCE_DIR}/tests/*.h"
        "${PROJECT_SOURCE_DIR}/tests/*.cpp" "${PROJECT_SOURCE_DIR}/tests/*.c"
        "${PROJECT_SOURCE_DIR}/bindings/*.hpp" "${PROJECT_SOURCE_DIR}/bindings/*.h"
        "${PROJECT_SOURCE_DIR}/bindings/*.cpp" "${PROJECT_SOURCE_DIR}/bindings/*.c"
        "${PROJECT_SOURCE_DIR}/benchmarks/*.hpp" "${PROJECT_SOURCE_DIR}/benchmarks/*.h"
        "${PROJECT_SOURCE_DIR}/benchmarks/*.cpp" "${PROJECT_SOURCE_DIR}/benchmarks/*.c")
    if(CLANG_FORMAT_EXECUTABLE)
        add_custom_target(format
            COMMAND "${CLANG_FORMAT_EXECUTABLE}" --style=file -i ${ALLOC_WARDEN_FORMAT_FILES}
            VERBATIM COMMENT "Formatting C/C++ sources")
        add_custom_target(format-check
            COMMAND "${CLANG_FORMAT_EXECUTABLE}" --style=file --dry-run --Werror ${ALLOC_WARDEN_FORMAT_FILES}
            VERBATIM COMMENT "Checking C/C++ formatting")
    else()
        message(STATUS "clang-format not found; install version 16 or newer to use format targets")
        foreach(format_target IN ITEMS format format-check)
            add_custom_target(${format_target}
                COMMAND ${CMAKE_COMMAND} -E echo "clang-format >= 16 is required"
                COMMAND ${CMAKE_COMMAND} -E false VERBATIM)
        endforeach()
    endif()
endif()
