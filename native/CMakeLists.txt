cmake_minimum_required(VERSION 3.18)
project(vcam C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---- 注入库 -------------------------------------------------------------
add_library(vcam SHARED
        vcam.cpp
        third_party/And64InlineHook.cpp)

target_compile_options(vcam PRIVATE
        -O2
        -fvisibility=hidden
        -fno-exceptions
        -fno-rtti
        -Wall
        -Wno-unused-parameter
        -Wno-unused-function)

target_link_libraries(vcam PRIVATE log dl)

set_target_properties(vcam PROPERTIES
        OUTPUT_NAME "vcam"
        PREFIX "lib"
        SUFFIX ".so")

# ---- cameraserver 启动垫片 ---------------------------------------------
add_executable(cameraserver_launcher launcher.c)
target_compile_options(cameraserver_launcher PRIVATE -O2 -Wall)
set_target_properties(cameraserver_launcher PROPERTIES
        OUTPUT_NAME "cameraserver"
        PREFIX "")

# ---- ptrace 注入器 ------------------------------------------------------
add_executable(vcam_inject inject/vcam_inject.c)
target_compile_options(vcam_inject PRIVATE -O2 -Wall -Wno-unused-parameter)
target_link_libraries(vcam_inject PRIVATE dl)
set_target_properties(vcam_inject PROPERTIES PREFIX "")
