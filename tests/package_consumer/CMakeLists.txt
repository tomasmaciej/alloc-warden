cmake_minimum_required(VERSION 3.22)
project(AllocWardenPackageConsumer LANGUAGES C CXX)

find_package(AllocWarden 0.1 CONFIG REQUIRED)

add_executable(use_cpp main.cpp)
target_link_libraries(use_cpp PRIVATE AllocWarden::Runtime)
set_target_properties(use_cpp PROPERTIES CXX_EXTENSIONS OFF)

if(TARGET AllocWarden::CShared)
    add_executable(use_c main.c)
    target_link_libraries(use_c PRIVATE AllocWarden::CShared)
    set_target_properties(use_c PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
endif()
