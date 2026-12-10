cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(vitasaver C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

# Kernel plugin: no libc, no NEON/VFP registers at all (-mgeneral-regs-only)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O2 -std=gnu11 -nostdlib -fno-builtin -fno-tree-vectorize -mgeneral-regs-only")

# the effect engine, built once per quality / drawing resolution
add_library(vis_lo OBJECT src/vis.c)
target_compile_definitions(vis_lo PRIVATE VIS_W=480 VIS_H=272 VIS_API=vis_lo)
add_library(vis_md OBJECT src/vis.c)
target_compile_definitions(vis_md PRIVATE VIS_W=640 VIS_H=368 VIS_API=vis_md)
add_library(vis_hi OBJECT src/vis.c)
target_compile_definitions(vis_hi PRIVATE VIS_W=720 VIS_H=408 VIS_API=vis_hi)

add_executable(vitasaver
  src/main.c
  $<TARGET_OBJECTS:vis_lo>
  $<TARGET_OBJECTS:vis_md>
  $<TARGET_OBJECTS:vis_hi>
)

target_link_libraries(vitasaver
  taihenForKernel_stub
  SceSysclibForDriver_stub
  SceSysrootForDriver_stub
  SceProcessmgrForDriver_stub
  SceRegMgrForDriver_stub
  SceSysmemForDriver_stub
  SceThreadmgrForDriver_stub
  SceIofilemgrForDriver_stub
  SceCtrlForDriver_stub
  SceDisplayForDriver_stub
  SceTouchForDriver_stub
  ScePowerForDriver_stub
  SceKernelSuspendForDriver_stub
  gcc
)

vita_create_self(vitasaver.skprx vitasaver CONFIG exports.yml UNSAFE)
