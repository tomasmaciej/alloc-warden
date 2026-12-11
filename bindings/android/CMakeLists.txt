cmake_minimum_required(VERSION 3.22)
project(AllocWardenAndroid LANGUAGES C CXX)

if(NOT TARGET AllocWarden::Runtime)
    set(ALLOC_WARDEN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ALLOC_WARDEN_INSTALL OFF CACHE BOOL "" FORCE)
    set(ALLOC_WARDEN_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../.."
        "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden_core")
endif()

add_library(alloc_warden_android SHARED
    native/alloc_warden_jni.cpp
)

target_compile_features(alloc_warden_android PRIVATE cxx_std_20)
target_link_libraries(alloc_warden_android PRIVATE AllocWarden::Runtime)

if(NOT ANDROID)
    find_package(JNI REQUIRED)
    target_include_directories(alloc_warden_android PRIVATE ${JNI_INCLUDE_DIRS})
endif()

if(MSVC)
    target_compile_options(alloc_warden_android PRIVATE /W4)
else()
    target_compile_options(alloc_warden_android PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
endif()

set_target_properties(alloc_warden_android PROPERTIES
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(ALLOC_WARDEN_ANDROID_VERSION_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/native/alloc_warden_android.version")
    target_link_options(alloc_warden_android PRIVATE
        "-Wl,--version-script=${ALLOC_WARDEN_ANDROID_VERSION_SCRIPT}")
    set_target_properties(alloc_warden_android PROPERTIES
        LINK_DEPENDS "${ALLOC_WARDEN_ANDROID_VERSION_SCRIPT}")
endif()

if(ANDROID)
    # 16 KB ELF page-size alignment for Android 15+ (API 35) compatibility.
    target_link_options(alloc_warden_android PRIVATE "-Wl,-z,max-page-size=16384")
endif()
