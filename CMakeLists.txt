cmake_minimum_required(VERSION 3.16)
project(RND LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The TCP starter uses Winsock and builds on Windows.")
endif()

add_library(rnd_tcp
    src/tcp.cpp
    src/tcp_console.cpp
)
target_compile_features(rnd_tcp PUBLIC cxx_std_17)
target_compile_definitions(rnd_tcp PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rnd_tcp PRIVATE ws2_32)

if(MSVC)
    target_compile_options(rnd_tcp PRIVATE /W4 /utf-8)
endif()

add_executable(tcp_client src/tcp_client.cpp)
add_executable(tcp_server src/tcp_server.cpp)
target_link_libraries(tcp_client PRIVATE rnd_tcp)
target_link_libraries(tcp_server PRIVATE rnd_tcp)

if(MINGW)
    target_link_options(tcp_client PRIVATE -municode)
    target_link_options(tcp_server PRIVATE -municode)
endif()
