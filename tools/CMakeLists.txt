add_executable(btai-shm-monitor shm_monitor.cpp)
target_link_libraries(btai-shm-monitor PRIVATE btai_common)
target_compile_options(btai-shm-monitor PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS btai-shm-monitor RUNTIME DESTINATION bin)
