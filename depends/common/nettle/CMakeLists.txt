cmake_minimum_required(VERSION 3.5)
project(nettle)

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


# Preserve the target architecture, SDK and deployment flags supplied by Kodi.
list(APPEND nettle_conf "CC=${AND_CC}"
                       "CXX=${AND_CXX}"
                       "CFLAGS=${CMAKE_C_FLAGS}"
                       "CXXFLAGS=${CMAKE_CXX_FLAGS}"
                       "CPPFLAGS=-I${CMAKE_INSTALL_PREFIX}/include $ENV{CPPFLAGS}"
                       "LDFLAGS=-L${CMAKE_INSTALL_PREFIX}/lib ${CMAKE_EXE_LINKER_FLAGS} $ENV{LDFLAGS}"
                       "PKG_CONFIG_PATH=${CMAKE_INSTALL_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
# Nettle invokes build-time table generators without separate host CFLAGS.
if(CC_FOR_BUILD)
  list(APPEND nettle_conf "CC_FOR_BUILD=${CC_FOR_BUILD} ${CFLAGS_FOR_BUILD} ${LDFLAGS_FOR_BUILD}")
endif()
if(ANDROID_ABI)
  list(APPEND nettle_conf ${AND_HOST_FLAG})
endif()

include(ExternalProject)
externalproject_add(nettle
                    SOURCE_DIR ${CMAKE_SOURCE_DIR}
                    CONFIGURE_COMMAND <SOURCE_DIR>/configure
                      --prefix=${CMAKE_INSTALL_PREFIX}
                      --libdir=${CMAKE_INSTALL_PREFIX}/lib
                      --enable-static
                      --disable-shared
                      --disable-openssl
                      --disable-documentation
                      --enable-pic
                      ${nettle_conf}
                    BUILD_COMMAND make all-here
                    INSTALL_COMMAND make install-here
                    BUILD_IN_SOURCE 1)

install(CODE "Message(Done)")
