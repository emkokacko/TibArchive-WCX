cmake_minimum_required(VERSION 3.20)
project(TibArchiveWCX LANGUAGES CXX)

find_package(ZLIB REQUIRED)
find_path(TSK_INCLUDE_DIR tsk/libtsk.h REQUIRED)
find_library(TSK_LIBRARY NAMES tsk libtsk REQUIRED)

add_library(TibArchive MODULE TibArchive.cpp)
target_compile_features(TibArchive PRIVATE cxx_std_20)
target_compile_options(TibArchive PRIVATE /utf-8)
target_include_directories(TibArchive PRIVATE "${TSK_INCLUDE_DIR}")
target_link_libraries(TibArchive PRIVATE "${TSK_LIBRARY}" ZLIB::ZLIB)
set_target_properties(TibArchive PROPERTIES PREFIX "" SUFFIX ".wcx64")
