cmake_minimum_required(VERSION 3.10)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(vwagent_loader C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -Werror -std=gnu11 -O2 -nostdlib -fno-optimize-sibling-calls -fno-builtin-memcpy")
# -DVWA_LDR_DRYRUN=ON: log-only build for a hardware pre-test (see main.c); build.sh makes it as
# out/vwagent_ldr_dryrun.skprx
option(VWA_LDR_DRYRUN "log-only loader build: no record writes, no plugin copy, no module load" OFF)
if(VWA_LDR_DRYRUN)
  add_definitions(-DVWA_LDR_DRYRUN)
endif()
add_executable(vwagent_ldr main.c)
target_link_libraries(vwagent_ldr SceSysmemForDriver_stub SceThreadmgrForDriver_stub SceIofilemgrForDriver_stub
  SceModulemgrForDriver_stub SceSysclibForDriver_stub gcc)
vita_create_self(vwagent_ldr.skprx vwagent_ldr CONFIG exports.yml UNSAFE)
vita_create_stubs(stubs vwagent_ldr ${CMAKE_CURRENT_SOURCE_DIR}/exports.yml KERNEL)
