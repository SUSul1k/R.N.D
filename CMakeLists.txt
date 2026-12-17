cmake_minimum_required(VERSION 3.16)
project(RND LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT WIN32)
    message(FATAL_ERROR "R.N.D uses Winsock and runs on Windows.")
endif()

enable_language(RC)
add_library(rnd
    src/tcp.cpp
    src/tcp_console.cpp
    src/udp.cpp
    src/window.cpp
)
target_compile_features(rnd PUBLIC cxx_std_17)
target_compile_definitions(rnd PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(rnd PRIVATE ws2_32 comdlg32 shell32 ole32 gdi32 user32)

if(MSVC)
    target_compile_options(rnd PRIVATE /W4 /utf-8)
endif()

foreach(app IN ITEMS tcp_client tcp_server udp_client udp_server)
    add_executable(${app} src/${app}.cpp src/window.rc)
    target_link_libraries(${app} PRIVATE rnd)
    if(MINGW)
        target_link_options(${app} PRIVATE -municode)
    endif()
endforeach()

# Отдельная проверка повтора потерянной части UDP.
add_executable(udp_check EXCLUDE_FROM_ALL tests/udp_check.cpp)
target_include_directories(udp_check PRIVATE src)
target_link_libraries(udp_check PRIVATE rnd)

set(CMAKE_CXX_CLANG_TIDY "clang-tidy")