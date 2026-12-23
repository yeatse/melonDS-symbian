cmake_minimum_required(VERSION 3.28)
project(gpuprobe VERSION 1.0 LANGUAGES C CXX ASM)
include(SymbianApp)
include(SymbianGuestServices)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(shaders "${CMAKE_CURRENT_BINARY_DIR}/shaders.inc")
add_custom_command(OUTPUT "${shaders}"
  COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/gen_shaders.py" "${shaders}"
  DEPENDS gen_shaders.py ../../video/compose.cpp ../../video/layers.h ../../video/scene.h)
symbian_add_executable(gpuprobe main.cpp)
target_sources(gpuprobe PRIVATE ../../app/paths.cpp "${shaders}")
symbian_publish_executable(gpuprobe UID3 0xe23d5409 CAPABILITIES 0 HEAP_MAX 33554432 STACK_SIZE 131072)
option(PROBE_SIMULATE "Pretend that some tests fail or hang" OFF)
option(PROBE_LIMITS "Measure the limits of the compiler and the basic costs again" OFF)
target_compile_definitions(gpuprobe PRIVATE $<$<BOOL:${PROBE_SIMULATE}>:PROBE_SIMULATE>
  $<$<BOOL:${PROBE_LIMITS}>:PROBE_LIMITS>)
target_compile_features(gpuprobe PRIVATE cxx_std_20)
target_include_directories(gpuprobe PRIVATE ../../app "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(gpuprobe PRIVATE Symbian::FileServer Symbian::GlesDisplay Symbian::GLES2)
