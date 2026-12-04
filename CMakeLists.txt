cmake_minimum_required(VERSION 3.16)
project(linux_epoll_room_server LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This project requires Linux or WSL2.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(-Wall -Wextra -Wpedantic)

add_executable(room_server src/server.cpp src/send_queue.cpp)
add_executable(room_client src/client.cpp)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(transport_tests tests/transport.cpp src/send_queue.cpp)
    target_include_directories(transport_tests PRIVATE src)
    add_test(NAME transport COMMAND transport_tests)
    add_test(NAME rooms COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/rooms.py
        $<TARGET_FILE:room_server> $<TARGET_FILE:room_client>)
    set_tests_properties(transport rooms PROPERTIES TIMEOUT 20)
endif()
