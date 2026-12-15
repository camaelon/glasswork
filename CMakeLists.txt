# glasswork: a terminal emulator whose screen is RemoteCompose. Every change of the screen is a
# RemoteCompose document, played in the window by the kobento-libs C++ engine.
#
#   cmake -S . -B build && cmake --build build -j
#
# kobento-libs is a sibling checkout of this repository (../kobento-libs from here), or
# -DKOBENTO_LIBS_DIR=/path/to/kobento-libs.
cmake_minimum_required(VERSION 3.20)
project(Glasswork LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(KOBENTO_LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../kobento-libs" CACHE PATH "kobento-libs checkout")
if(NOT EXISTS "${KOBENTO_LIBS_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "kobento-libs not found at ${KOBENTO_LIBS_DIR}: pass -DKOBENTO_LIBS_DIR=…")
endif()
# Reuse what kobento-libs' own build already downloaded (Skia is large), when it is there.
foreach(dep skia glfw miniz)
    string(TOUPPER ${dep} DEP)
    if(NOT FETCHCONTENT_SOURCE_DIR_${DEP} AND EXISTS "${KOBENTO_LIBS_DIR}/build/_deps/${dep}-src")
        set(FETCHCONTENT_SOURCE_DIR_${DEP} "${KOBENTO_LIBS_DIR}/build/_deps/${dep}-src" CACHE PATH "")
    endif()
endforeach()
add_subdirectory("${KOBENTO_LIBS_DIR}" kobento-libs)

# The emulator and the writer alone, without the engine: what a host that sends frames
# elsewhere would link.
add_library(glasswork-core STATIC
    src/terminal.cpp
    src/frame.cpp
    src/rcwriter.cpp
    src/qr.cpp
    src/links.cpp
    src/graphics.cpp
    src/pages.cpp
    src/pty.cpp
    src/clipboard.cpp
)
target_include_directories(glasswork-core PUBLIC src)
find_package(ZLIB REQUIRED) # pictures sent deflated, and kept as PNG
target_link_libraries(glasswork-core PUBLIC ZLIB::ZLIB)
if(APPLE)
    target_link_libraries(glasswork-core PUBLIC "-framework CoreGraphics" "-framework ImageIO" "-framework CoreFoundation"
                          "-framework ApplicationServices")
else()
    target_link_libraries(glasswork-core PUBLIC util)
endif()

add_executable(glasswork src/main.cpp)
target_link_libraries(glasswork PRIVATE glasswork-core rcplayer)
