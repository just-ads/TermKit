cmake_minimum_required(VERSION 3.16)
project(termkit LANGUAGES CXX)
set(VT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../third_party/vt")
if(NOT EXISTS "${VT_ROOT}/lib/libghostty-vt.a")
    message(FATAL_ERROR "Run python3 scripts/build-vt.py from the TermKit root first")
endif()
add_library(termkit SHARED TerminalSurface.cpp VtSession.cpp)
target_include_directories(termkit PRIVATE "${VT_ROOT}/include")
target_link_libraries(termkit PRIVATE "${VT_ROOT}/lib/libghostty-vt.a")
target_compile_features(termkit PRIVATE cxx_std_17)
target_link_libraries(termkit PRIVATE libace_napi.z.so libace_ndk.z.so libnative_drawing.so
    libnative_buffer.so libnative_window.so libnative_vsync.so libhilog_ndk.z.so libdeviceinfo_ndk.z.so
    libnative_display_manager.so dl)
