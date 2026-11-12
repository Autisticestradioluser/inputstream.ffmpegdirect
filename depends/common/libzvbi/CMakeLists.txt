cmake_minimum_required(VERSION 3.5)
project(libzvbi)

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


# Keep the target architecture, SDK and deployment flags supplied by Kodi.
list(APPEND zvbi_conf "CC=${AND_CC}"
                      "CXX=${AND_CXX}"
                      "CFLAGS=${CMAKE_C_FLAGS}"
                      "CXXFLAGS=${CMAKE_CXX_FLAGS}"
                      "CPPFLAGS=-I${CMAKE_INSTALL_PREFIX}/include $ENV{CPPFLAGS}"
                      "LDFLAGS=-L${CMAKE_INSTALL_PREFIX}/lib ${CMAKE_EXE_LINKER_FLAGS} $ENV{LDFLAGS}")
if(ANDROID_ABI)
  list(APPEND zvbi_conf ${AND_HOST_FLAG})
endif()
if(CORE_SYSTEM_NAME STREQUAL android OR CMAKE_CXX_COMPILER MATCHES arm-webos)
  list(APPEND zvbi_conf "LIBS=-liconv $ENV{LIBS}")
endif()

# The upstream archive uses README.md rather than Automake's GNU README name.
find_program(ZVBI_AUTOMAKE automake)

# Kodi copies only this CMakeLists.txt into the dependency source tree.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/configure-wrapper.sh" [=[
#!/bin/sh
"$@"
result=$?
if [ "$result" -ne 0 ] && [ -f config.log ]; then
  echo
  echo "----- libzvbi config.log -----"
  cat config.log
  echo "----- end libzvbi config.log -----"
fi
exit "$result"
]=])
include(ExternalProject)
externalproject_add(libzvbi
                    SOURCE_DIR ${CMAKE_SOURCE_DIR}
                    PATCH_COMMAND ${CMAKE_COMMAND} -E env
                      "AUTOMAKE=${ZVBI_AUTOMAKE} --foreign" autoreconf -vif
                    CONFIGURE_COMMAND sh "${CMAKE_CURRENT_BINARY_DIR}/configure-wrapper.sh"
                      <SOURCE_DIR>/configure
                      --prefix=${CMAKE_INSTALL_PREFIX}
                      --disable-shared
                      --enable-static
                      --disable-v4l
                      --disable-dvb
                      --disable-bktr
                      --disable-nls
                      --disable-proxy
                      --disable-tests
                      --disable-examples
                      --without-doxygen
                      --with-pic
                      --without-x
                      ${zvbi_conf})

install(CODE "Message(Done)")
