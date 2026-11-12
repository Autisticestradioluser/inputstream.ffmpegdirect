cmake_minimum_required(VERSION 3.5)
project(gnutls)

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
list(APPEND gnutls_conf "CC=${AND_CC}"
                       "CXX=${AND_CXX}"
                       "CFLAGS=${CMAKE_C_FLAGS}"
                       "CXXFLAGS=${CMAKE_CXX_FLAGS}"
                       "CPPFLAGS=-I${CMAKE_INSTALL_PREFIX}/include $ENV{CPPFLAGS}"
                       "LDFLAGS=-L${CMAKE_INSTALL_PREFIX}/lib ${CMAKE_EXE_LINKER_FLAGS} $ENV{LDFLAGS}"
                       "PKG_CONFIG_PATH=${CMAKE_INSTALL_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
if(ANDROID_ABI)
  list(APPEND gnutls_conf ${AND_HOST_FLAG})
endif()

# Keep optional compression dependencies linked into the static add-on.
list(APPEND gnutls_conf gnutls_cv_dlopen_soname_works=no)
if(CORE_SYSTEM_NAME STREQUAL darwin_embedded)
  list(APPEND gnutls_conf ac_cv_func_vfork_works=no ac_cv_func_fork=no)
endif()

include(ExternalProject)
# gnutls 3.8.x probes for brotli and zstd and, when cross-compiling, can pick up a host
# installation it then cannot link against for the target ("brotli/encode.h file not
# found", undeclared ZSTD_*). Neither library is in the depends tree, so turn both off
# explicitly. zlib IS built for the target, so it is left enabled.
if(CORE_SYSTEM_NAME STREQUAL android)
  list(APPEND gnutls_conf --without-brotli --without-zstd)
endif()

externalproject_add(gnutls
                    SOURCE_DIR ${CMAKE_SOURCE_DIR}
                    CONFIGURE_COMMAND <SOURCE_DIR>/configure
                      --prefix=${CMAKE_INSTALL_PREFIX}
                      --enable-static
                      --disable-shared
                      --without-p11-kit
                      --without-idn
                      --disable-nls
                      --with-included-unistring
                      --with-included-libtasn1
                      --without-nettle-mini
                      --disable-doc
                      --disable-tests
                      --disable-tools
                      --disable-maintainer-mode
                      --with-pic
                      ${gnutls_conf})

install(CODE "Message(Done)")
