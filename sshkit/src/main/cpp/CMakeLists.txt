cmake_minimum_required(VERSION 3.16)
project(sshkit LANGUAGES CXX)
set(SSH_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.cache/ssh")
add_library(sshkit SHARED Ssh.cpp FileBridge.cpp FileJob.cpp ExecFiles.cpp SftpFiles.cpp)
target_compile_features(sshkit PRIVATE cxx_std_17)
target_include_directories(sshkit PRIVATE include "${SSH_DEPS}/include")
target_link_libraries(sshkit PRIVATE libace_napi.z.so libhilog_ndk.z.so
    "${SSH_DEPS}/lib/libssh2.a" "${SSH_DEPS}/lib/libcrypto.a" dl)
target_link_options(sshkit PRIVATE -Wl,--exclude-libs,ALL)
