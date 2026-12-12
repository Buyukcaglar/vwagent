cmake_minimum_required(VERSION 3.10)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(vwagent_plugin C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
# KERNEL_STUBS: directory with libvwagent_stub_weak.a from the kernel build
# LOADER_STUBS: directory with libvwagent_ldr_stub_weak.a from the loader build
if(NOT DEFINED VWA_BUILD_ID)
  set(VWA_BUILD_ID "unknown")
endif()
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -Werror -std=gnu11 -O2 -nostdlib -fno-builtin-printf")
add_compile_definitions(VWA_BUILD_ID="${VWA_BUILD_ID}")
link_directories(${KERNEL_STUBS} ${LOADER_STUBS})
add_executable(vwagent_shell main.c util.c ftp.c cmd.c proto.c lease.c reqtab.c owner.c sha256.c auth.c dispatch.c)
# Both kernel libraries are imported weakly: without the kernel module (or the A/B loader) the plugin still
# loads and its servers start; the calls then return an error and the features are reported as off.
target_link_libraries(vwagent_shell vwagent_stub_weak vwagent_ldr_stub_weak SceLibKernel_stub
  SceKernelThreadMgr_stub SceKernelModulemgr_stub SceProcessmgr_stub SceSysmem_stub SceIofilemgr_stub SceNet_stub_weak taihen_stub
  SceSysmodule_stub SceAppMgr_stub ScePower_stub SceCtrl_stub gcc)
# vita-elf-create appends ~1.9 KB of SCE module data after the code segment, in the space left before the
# data segment's next 4 KiB page. When the code ends within that distance of a page boundary it fails with
# "Cannot allocate N bytes for SCE data at end of segment 0; segment 1 overlaps" (hit 2026-12-12 at
# text end 0x8100F8DC). cmd.c (command parsing, not a hot path) is built for size to keep room; if it hits
# again, check the gap with readelf -l before anything else.
set_source_files_properties(cmd.c PROPERTIES COMPILE_OPTIONS "-Os")
vita_create_self(vwagent.suprx vwagent_shell CONFIG exports.yml UNSAFE)
