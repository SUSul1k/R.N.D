cmake_minimum_required(VERSION 3.16)
project(RND LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The TCP starter uses Winsock and builds on Windows.")
endif()

add_library(rnd_tcp
    src/tcp_socket.cpp
    src/tcp_transfer.cpp
    src/tcp_console.cpp
)
target_compile_features(rnd_tcp PUBLIC cxx_std_17)
target_compile_definitions(rnd_tcp PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rnd_tcp PRIVATE ws2_32)

if(MSVC)
    target_compile_options(rnd_tcp PRIVATE /W4 /utf-8)
endif()

foreach(role IN ITEMS client server)
    add_executable(tcp_${role} src/tcp_${role}.cpp)
    target_link_libraries(tcp_${role} PRIVATE rnd_tcp)
    if(MINGW)
        target_link_options(tcp_${role} PRIVATE -municode)
    endif()
endforeach()
