add_executable(bt-audio-daemon
    src/main.cpp
    src/alsa_source.cpp
    src/test_tone_source.cpp
)

target_link_libraries(bt-audio-daemon PRIVATE btai_common)
target_compile_options(bt-audio-daemon PRIVATE -Wall -Wextra -Wpedantic)

if(BTAI_ENABLE_ALSA AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(ALSA)
    if(ALSA_FOUND)
        message(STATUS "ALSA found: enabling BlueALSA/ALSA capture backend")
        target_compile_definitions(bt-audio-daemon PRIVATE BTAI_HAVE_ALSA=1)
        target_include_directories(bt-audio-daemon PRIVATE ${ALSA_INCLUDE_DIRS})
        target_link_libraries(bt-audio-daemon PRIVATE ${ALSA_LIBRARIES})
    else()
        message(WARNING "ALSA (libasound2-dev) not found: building bt-audio-daemon without ALSA backend")
    endif()
else()
    message(STATUS "Building bt-audio-daemon without ALSA backend (test-tone source enabled)")
endif()

install(TARGETS bt-audio-daemon RUNTIME DESTINATION bin)
