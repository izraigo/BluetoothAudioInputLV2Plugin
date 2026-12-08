set(BTAI_LV2_BUNDLE_NAME "BluetoothAudioInput.lv2")
set(BTAI_LV2_BUNDLE_DIR "${CMAKE_CURRENT_BINARY_DIR}/${BTAI_LV2_BUNDLE_NAME}")

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LV2 QUIET lv2)
endif()

if(NOT LV2_FOUND)
    find_path(LV2_FALLBACK_INCLUDE_DIR NAMES lv2/core/lv2.h lv2/lv2plug.in/ns/lv2core/lv2.h)
    if(LV2_FALLBACK_INCLUDE_DIR)
        set(LV2_FOUND TRUE)
        set(LV2_INCLUDE_DIRS "${LV2_FALLBACK_INCLUDE_DIR}")
    endif()
endif()

if(NOT LV2_FOUND)
    message(WARNING "LV2 development headers (lv2-dev) not found: skipping BluetoothAudioInput.lv2 build")
    return()
endif()

message(STATUS "LV2 headers found (${LV2_INCLUDE_DIRS}): building ${BTAI_LV2_BUNDLE_NAME}")

add_library(BluetoothAudioInput MODULE
    src/bluetooth_audio_input_lv2.cpp
)

set_target_properties(BluetoothAudioInput PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${BTAI_LV2_BUNDLE_DIR}"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(BluetoothAudioInput PRIVATE
    ${LV2_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(BluetoothAudioInput PRIVATE btai_common)
target_compile_options(BluetoothAudioInput PRIVATE -Wall -Wextra -Wpedantic)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/ttl/manifest.ttl.in
    ${BTAI_LV2_BUNDLE_DIR}/manifest.ttl
    @ONLY
)

add_custom_command(TARGET BluetoothAudioInput POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/ttl/BluetoothAudioInput.ttl
        ${BTAI_LV2_BUNDLE_DIR}/BluetoothAudioInput.ttl
    COMMENT "Copying BluetoothAudioInput.ttl into ${BTAI_LV2_BUNDLE_NAME}"
)

install(DIRECTORY "${BTAI_LV2_BUNDLE_DIR}"
    DESTINATION lib/lv2
)
