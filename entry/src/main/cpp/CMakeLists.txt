cmake_minimum_required(VERSION 3.16)
project(session LANGUAGES CXX)
add_library(session SHARED Session.cpp)
target_compile_features(session PRIVATE cxx_std_17)
target_include_directories(session PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../termkit/src/main/cpp/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../sshkit/src/main/cpp/include")
target_link_libraries(session PRIVATE libace_napi.z.so libhilog_ndk.z.so)
