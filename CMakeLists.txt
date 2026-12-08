cmake_minimum_required(VERSION 3.16)
project(BluetoothAudioInputLV2Plugin
    VERSION 0.1.0
    DESCRIPTION "Bluetooth A2DP audio receiver daemon and LV2 plugin for PiPedal via shared memory ring buffer"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BTAI_BUILD_PLUGIN "Build BluetoothAudioInput.lv2 plugin" ON)
option(BTAI_BUILD_TESTS "Build unit tests" ON)
option(BTAI_BUILD_TOOLS "Build diagnostic CLI tools" ON)
option(BTAI_ENABLE_ALSA "Enable Linux ALSA/BlueALSA capture backend when available" ON)

add_library(btai_common INTERFACE)
target_include_directories(btai_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/common/include
)

find_package(Threads REQUIRED)
target_link_libraries(btai_common INTERFACE Threads::Threads)

# On Linux (especially older glibc), shm_open/clock_gettime may require librt
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(btai_common INTERFACE rt)
endif()

add_subdirectory(daemon)

if(BTAI_BUILD_PLUGIN)
    add_subdirectory(plugin)
endif()

if(BTAI_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

if(BTAI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
