cmake_minimum_required(VERSION 3.22.1)
project(xcomenforcer)

add_library(xcomenforcer SHARED
    main.cpp
    package.cpp
    texture.cpp
    audio.cpp
    game.cpp
)

target_include_directories(xcomenforcer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_compile_options(xcomenforcer PRIVATE
    -std=c++17
    -O2
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_library(log-lib log)
find_library(android-lib android)
find_library(glesv2-lib GLESv2)
find_library(egl-lib EGL)
find_library(opensles-lib OpenSLES)
find_library(z-lib z)

target_link_options(xcomenforcer PRIVATE "-Wl,-u,ANativeActivity_onCreate")

target_link_libraries(xcomenforcer
    ${log-lib}
    ${android-lib}
    ${glesv2-lib}
    ${egl-lib}
    ${opensles-lib}
    ${z-lib}
)
