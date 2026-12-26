cmake_minimum_required(VERSION 3.28)
project(melonDS VERSION 1.1 LANGUAGES C CXX ASM)
option(MELONDS_HOST "Build the portable DS test driver" OFF)
set(core
  AREngine.cpp ARM.cpp ARMInterpreter.cpp ARMInterpreter_ALU.cpp
  ARMInterpreter_Branch.cpp ARMInterpreter_LoadStore.cpp CP15.cpp CRC32.cpp
  DMA.cpp DMA_Timings.cpp GBACart.cpp GBACartMotionPak.cpp GPU.cpp GPU_Soft.cpp
  GPU2D.cpp GPU2D_Soft.cpp GPU3D.cpp GPU3D_Soft.cpp GPU3D_Texcache.cpp Mic.cpp
  NDS.cpp NDSCart.cpp ROMList.cpp FreeBIOS.cpp RTC.cpp Savestate.cpp SPI.cpp
  SPI_Firmware.cpp SPU.cpp Utils.cpp Wifi.cpp WifiAP.cpp
  NDSCart/CartCommon.cpp NDSCart/CartRetail.cpp NDSCart/CartRetailNAND.cpp
  NDSCart/CartRetailIR.cpp NDSCart/CartRetailBT.cpp xxhash/xxhash.c blip-buf/blip_buf.c)
list(TRANSFORM core PREPEND "../src/")
configure_file(../src/version.h.in version.h)
if(MELONDS_HOST)
  set(core_target nds_core)
  add_library(nds_core OBJECT app/platform.cpp ${core})
  add_executable(melonds tests/host.cpp)
  target_link_libraries(melonds PRIVATE nds_core)
  enable_testing()
  add_executable(cart_test tests/core_test.cpp)
  target_link_libraries(cart_test PRIVATE nds_core)
  add_test(NAME cartridge COMMAND cart_test)
  add_executable(stretch_test tests/stretch_test.cpp)
  target_compile_features(stretch_test PRIVATE cxx_std_20)
  add_test(NAME stretch COMMAND stretch_test)
else()
  set(core_target melonds)
  include(SymbianApp)
  include(SymbianGuestServices)
  symbian_add_executable(melonds app/main.cpp app/platform.cpp video/guard.cpp app/paths.cpp app/ui.cpp app/menu.cpp app/watch.cpp)
  # The SDK adds every source file below this directory, but these are programs of their own.
  get_target_property(sources melonds SOURCES)
  list(FILTER sources EXCLUDE REGEX "/symbian/(probes|tests)/")
  set_property(TARGET melonds PROPERTY SOURCES ${sources})
  # Addresses for the C++ allocator, not memory. An arena needs 32 MiB more than
  # its size for the alignment: the first one takes 48 MiB, the one that main()
  # reserves 96, and one more fits. Without space for an arena, new ends the
  # program although most of the budget is unused.
  symbian_set_mimalloc_address_budget(melonds 192)
  symbian_enable_pcm16(melonds)
  symbian_enable_volume_keys(melonds)
  symbian_enable_native_leaves(melonds SOURCES app/audio.cpp)
  target_sources(melonds PRIVATE ${core})
  # UserEnvironment (bit 19) for the microphone, SwEvent (bit 12) to take the
  # camera key from the system. Keep symbian.toml in step.
  symbian_publish_executable(melonds UID3 0xe23d5408 CAPABILITIES 0x81000 HEAP_MAX 134217728 STACK_SIZE 524288)
  target_compile_definitions(melonds PRIVATE $<$<COMPILE_LANGUAGE:C>:__SOFTFP=>)
  # The GLES window selects the SDK's streams runtime. These imported C
  # archives use Open C and must inherit that same runtime in this app.
  set_property(TARGET SymbianPortableFreeType SymbianPortableJpeg SymbianPortableZlib
    PROPERTY INTERFACE_LINK_LIBRARIES "Symbian::OpenC;Symbian::Streams")
  target_link_libraries(melonds PRIVATE Symbian::FileServer Symbian::GlesDisplay Symbian::GLES2
    Symbian::PortableFreeType Symbian::PortablePng Symbian::PortableJpeg)
  # The log names the commit. Every commit or checkout configures again.
  execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --short=8 HEAD
    OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --path-format=absolute --git-path logs/HEAD
    OUTPUT_VARIABLE commit_log OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${commit_log}")
  set_property(SOURCE video/guard.cpp APPEND PROPERTY COMPILE_DEFINITIONS MELONDS_COMMIT="${commit}")
  # Packages for others neither write logs nor test the GPU at the start.
  set(diagnostics ON)
  if(DEFINED ENV{MELONDS_DIAGNOSTICS})
    set(diagnostics $ENV{MELONDS_DIAGNOSTICS})
  endif()
  option(MELONDS_DIAGNOSTICS "Write logs and try the shaders at the first start" ${diagnostics})
  if(MELONDS_DIAGNOSTICS)
    target_compile_definitions(melonds PRIVATE MELONDS_DIAGNOSTICS)
  endif()
  option(MELONDS_BENCH_CHECKPOINT "Resume private regression traces from a trusted local checkpoint" OFF)
  if(MELONDS_BENCH_CHECKPOINT)
    set_property(SOURCE app/main.cpp cpu/recompiler.cpp APPEND PROPERTY COMPILE_DEFINITIONS MELONDS_BENCH_CHECKPOINT)
  endif()
  set(MELONDS_COARSE_DIVISION 0 CACHE STRING "Make shader divisions wrong by this many units of 2^-23, and vertices coarse, as on VideoCore")
  if(MELONDS_COARSE_DIVISION)
    set_property(SOURCE video/guard.cpp APPEND PROPERTY COMPILE_DEFINITIONS MELONDS_COARSE_DIVISION=${MELONDS_COARSE_DIVISION})
  endif()
  set_property(SOURCE ${core} cpu/recompiler.cpp video/raster.cpp video/compose.cpp APPEND PROPERTY COMPILE_OPTIONS -marm -mtune=arm1136jf-s -flto=full -fomit-frame-pointer -fbuiltin)
  set_property(SOURCE app/audio.cpp APPEND PROPERTY COMPILE_OPTIONS -marm)
  target_link_options(melonds PRIVATE --lto-O3)
endif()
target_compile_features(${core_target} PUBLIC cxx_std_20)
target_compile_definitions(${core_target} PUBLIC MELONDS_NDS_ONLY NDEBUG)
target_include_directories(${core_target} PUBLIC ../src "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(${core_target} PUBLIC -O3 -fwrapv -fno-strict-aliasing
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
