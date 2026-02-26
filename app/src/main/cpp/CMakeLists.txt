cmake_minimum_required(VERSION 3.22.1)

project("locker")

find_package(shadowhook REQUIRED CONFIG)
find_package(xdl REQUIRED CONFIG)

add_library(${CMAKE_PROJECT_NAME} SHARED
        art_thread.cpp
        art_thread.h
        art_xdl.h
        art_xdl.cpp
        macro.h
        tls.h
        native-lib.cpp)

target_link_libraries(${CMAKE_PROJECT_NAME}
        android
        log
        shadowhook::shadowhook
        xdl::xdl)
