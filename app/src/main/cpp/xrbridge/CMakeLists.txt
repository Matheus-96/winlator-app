cmake_minimum_required(VERSION 3.22.1)

project(xrbridge CXX)

find_package(OpenXR REQUIRED CONFIG)

add_library(xrbridge SHARED xrbridge.cpp)
set_target_properties(xrbridge PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_link_libraries(xrbridge OpenXR::openxr_loader log android EGL GLESv3)
