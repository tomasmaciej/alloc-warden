cmake_minimum_required(VERSION 3.24)
project(AllocWardenAndroid LANGUAGES C CXX)

if(NOT ANDROID)
    message(FATAL_ERROR "AllocWarden Android bindings require the Android NDK toolchain")
endif()

add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../.." "${CMAKE_CURRENT_BINARY_DIR}/alloc_warden_core")

add_library(alloc_warden_android SHARED
    native/alloc_warden_jni.cpp
)

target_compile_features(alloc_warden_android PRIVATE cxx_std_20)
target_link_libraries(alloc_warden_android PRIVATE AllocWarden::Runtime)
target_compile_options(alloc_warden_android PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(alloc_warden_android PROPERTIES
    OUTPUT_NAME alloc_warden_android
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
