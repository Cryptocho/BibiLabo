cmake_minimum_required(VERSION 3.21)

project(bibilabo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BIBILABO_SERVER_ONLY "Build the relay server without the desktop client" OFF)

if(NOT WIN32)
    add_subdirectory(relay)
elseif(BIBILABO_SERVER_ONLY)
    message(FATAL_ERROR "BIBILABO_SERVER_ONLY is supported on Linux only")
endif()

if(BIBILABO_SERVER_ONLY)
    return()
endif()

set(CMAKE_AUTOMOC ON)

set(BIBILABO_QT_COMPONENTS Core Gui Quick Qml Network)
if(NOT WIN32)
    list(APPEND BIBILABO_QT_COMPONENTS DBus)
endif()
find_package(Qt6 REQUIRED COMPONENTS ${BIBILABO_QT_COMPONENTS})
find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-1.0
    gstreamer-app-1.0
    gstreamer-video-1.0
)

add_executable(bibilabo
    main.cpp
    session.cpp
    session.h
    videosurface.cpp
    videosurface.h
)

target_include_directories(bibilabo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(bibilabo PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Quick
    Qt6::Qml
    Qt6::Network
    PkgConfig::GST
)

include(net.cmake)
include(video.cmake)
include(audio.cmake)
include(ui.cmake)
