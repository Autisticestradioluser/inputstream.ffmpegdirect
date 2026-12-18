# optimization.cmake — CMAKE_USER_MAKE_RULES_OVERRIDE fragment
# This file is included by the Kodi superbuild via
# CMAKE_USER_MAKE_RULES_OVERRIDE so that builds get proper optimization
# and dead-code elimination instead of the default -g with no optimization.
#
# The NDK toolchain sets CMAKE_C_FLAGS/CMAKE_CXX_FLAGS to include -g (debug
# info) and CMAKE_C_FLAGS_RELEASE/CMAKE_CXX_FLAGS_RELEASE are empty by default.
# This override forces the selected optimization level with -flto=thin -DNDEBUG
# and adds --gc-sections to the linker flags. The level comes from the OPT_LEVEL
# environment variable (set and validated by build-android-zips.sh against
# -Ofast/-O2/-O3/-Os); -O2 is the committed default when unset. Both addons use
# NEONv2/cortex-a53 tuning for armv8a32.
if(DEFINED ENV{OPT_LEVEL})
  set(OPT_LEVEL "$ENV{OPT_LEVEL}")
else()
  set(OPT_LEVEL "-O2")
endif()
#
# NOTE: This file is processed during project()/enable_language(), which runs
# BEFORE CMAKE_BUILD_TYPE is guaranteed to be set in all generator paths.
# Guard with if(Release) and the flags silently vanish. Apply unconditionally.

# Anchored, so this strips the -g debug flag without eating the "g" out of any
# other flag containing it (--gc-sections, -Wl,-z,...). An unanchored "-g" silently
# corrupts those.
string(REGEX REPLACE "(^| )-g( |$)" " " CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
string(REGEX REPLACE "(^| )-g( |$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${OPT_LEVEL} -flto=thin -DNDEBUG -mfpu=neon-fp-armv8 -mfloat-abi=softfp -mtune=cortex-a53 -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${OPT_LEVEL} -flto=thin -DNDEBUG -mfpu=neon-fp-armv8 -mfloat-abi=softfp -mtune=cortex-a53 -ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_RELEASE "${OPT_LEVEL} -flto=thin -DNDEBUG -mfpu=neon-fp-armv8 -mfloat-abi=softfp -mtune=cortex-a53 -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS_RELEASE "${OPT_LEVEL} -flto=thin -DNDEBUG -mfpu=neon-fp-armv8 -mfloat-abi=softfp -mtune=cortex-a53 -ffunction-sections -fdata-sections")

# Linker flags: add --gc-sections to drop unused code and --icf=all for
# identical code folding (merges duplicate functions/data across translation units)
# -flto=thin feeds bitcode to lld for thin LTO linking; -fuse-linker=lld required
if(CMAKE_SHARED_LINKER_FLAGS)
  string(REGEX REPLACE "(^| )-Wl,--gc-sections( |$)" " " CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS}")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,--gc-sections -Wl,--icf=all -flto=thin")
else()
  set(CMAKE_SHARED_LINKER_FLAGS "-Wl,--gc-sections -Wl,--icf=all -flto=thin")
endif()

if(CMAKE_MODULE_LINKER_FLAGS)
  string(REGEX REPLACE "(^| )-Wl,--gc-sections( |$)" " " CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS}")
  set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -Wl,--gc-sections -flto=thin")
else()
  set(CMAKE_MODULE_LINKER_FLAGS "-Wl,--gc-sections -flto=thin")
endif()

if(CMAKE_EXE_LINKER_FLAGS)
  string(REGEX REPLACE "(^| )-Wl,--gc-sections( |$)" " " CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections -flto=thin")
else()
  set(CMAKE_EXE_LINKER_FLAGS "-Wl,--gc-sections -flto=thin")
endif()

# Hide internal symbols so the linker can dead-strip them
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fvisibility=hidden")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fvisibility=hidden")
