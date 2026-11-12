cmake_minimum_required(VERSION 3.5)
project(iconv)

# Android cross-compilation: NDK clang defaults to the HOST triple when --target is
# absent, so a bare ${CMAKE_C_COMPILER} builds probe objects for x86-64 that cannot
# link against the ARM depends. Pass the triple-prefixed wrapper and --host instead.
if(CORE_SYSTEM_NAME STREQUAL android AND ANDROID_ABI)
  get_filename_component(_ndk_bin "${CMAKE_C_COMPILER}" DIRECTORY)
  if(ANDROID_ABI STREQUAL arm64-v8a)
    set(AND_HOST_FLAG "--host=aarch64-linux-android")
    set(AND_CC "${_ndk_bin}/aarch64-linux-android21-clang")
    set(AND_CXX "${_ndk_bin}/aarch64-linux-android21-clang++")
  elseif(ANDROID_ABI STREQUAL armeabi-v7a)
    set(AND_HOST_FLAG "--host=arm-linux-androideabi")
    set(AND_CC "${_ndk_bin}/armv7a-linux-androideabi21-clang")
    set(AND_CXX "${_ndk_bin}/armv7a-linux-androideabi21-clang++")
  elseif(ANDROID_ABI STREQUAL x86_64)
    set(AND_HOST_FLAG "--host=x86_64-linux-android")
    set(AND_CC "${_ndk_bin}/x86_64-linux-android21-clang")
    set(AND_CXX "${_ndk_bin}/x86_64-linux-android21-clang++")
  endif()
endif()

# Fall back to the configured compiler when this is not an Android build, so a recipe
# can reference ${AND_CC} unconditionally without ever ending up with an empty CC.
if(NOT AND_CC)
  set(AND_CC "${CMAKE_C_COMPILER}")
  set(AND_CXX "${CMAKE_CXX_COMPILER}")
endif()


include(ExternalProject)
externalproject_add(iconv
                    SOURCE_DIR ${CMAKE_SOURCE_DIR}
                    CONFIGURE_COMMAND ./configure
                      ${AND_HOST_FLAG}
                      CC=${AND_CC}
                      CXX=${AND_CXX}
                      --prefix=${OUTPUT_DIR}
                      --without-libiconv-prefix
                      --without-libintl-prefix
                      --disable-debug
                      --disable-shared
                      --disable-dependency-tracking
                      --disable-nls
                      --enable-extra-encodings
                      --enable-static
                      --with-pic
                    BUILD_COMMAND make
                    INSTALL_COMMAND ""
                    BUILD_IN_SOURCE 1)

install(CODE "execute_process(COMMAND make install-lib WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})")
