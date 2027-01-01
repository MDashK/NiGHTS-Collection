# NiGHTS Collection for PS Vita: NiGHTS and Christmas NiGHTS behind one menu.
# Built by vita/build.sh. GEN_DIR_N / GEN_DIR_X: the code tools/recomp.py made for NiGHTS / Christmas
# NiGHTS (files.cmake there);
# MUSASHI_GEN: m68kops.c/h made by the host's m68kmake. LAUNCHER_DIR: the launcher's 960x544 PNGs.
cmake_minimum_required(VERSION 3.18)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
    else()
        message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
    endif()
endif()

project(NightsCollection C CXX)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "NiGHTS Collection")
set(VITA_TITLEID  "NGHT00001")
set(VITA_VERSION  "01.01")

set(CMAKE_CXX_STANDARD 20)
get_filename_component(ROOT ${CMAKE_SOURCE_DIR}/.. ABSOLUTE)
set(RT ${ROOT}/src/runtime)
set(MUS ${ROOT}/third_party/musashi)
include(${GEN_DIR_N}/files.cmake)
include(${GEN_DIR_X}/files.cmake)
# optional: NiGHTS from the USA disc (60 Hz), GEN_DIR_U = tools/recomp.py nightsu's output
set(NIGHTSU_SOURCES "")
if(GEN_DIR_U)
    include(${GEN_DIR_U}/files.cmake)
    set(NIGHTSU_SOURCES ${RT}/game_nightsu.c ${GEN_SOURCES_U})
endif()
# optional: Christmas NiGHTS from the USA disc, GEN_DIR_Y = tools/recomp.py xmasu's output
if(GEN_DIR_Y)
    include(${GEN_DIR_Y}/files.cmake)
    list(APPEND NIGHTSU_SOURCES ${RT}/game_xmasu.c ${GEN_SOURCES_Y})
endif()

# Cortex-A9. -O3 (what the Release builds measured in Vita3K used; the toolchain's Release flags
# came after ours, so they won) with GCC's sibling calls (guest branches between functions must be
# jumps). Set here so that the Release flags do not override them.
set(CMAKE_C_FLAGS_RELEASE "-DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-DNDEBUG")
set(CPU_FLAGS "-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb")
set(OPT_FLAGS "-O3 -foptimize-sibling-calls -fno-strict-aliasing")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CPU_FLAGS} ${OPT_FLAGS}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CPU_FLAGS} ${OPT_FLAGS}")

set(ELF_PAD 0 CACHE STRING "bytes of padding at the end of the read-only data (vita/elf_pad.c, vita/build.sh)")
add_executable(nights
    vita_main.c gpu.c gpu_msaa.c gpu_vdp2.c launcher.c elf_pad.c ${RT}/vq.c
    ${RT}/sh2_interp.c ${RT}/mem.c ${RT}/onchip.c ${RT}/rt.c ${RT}/bios.c ${RT}/scu.c ${RT}/scu_dsp.c
    ${RT}/smpc.c ${RT}/vdp1.c ${RT}/vdp2.c ${RT}/vdp2_render.c ${RT}/vdp2_gpu.c ${RT}/vdp2_cache.c ${RT}/diag.c ${RT}/cdblock.c ${RT}/cdda.c ${RT}/game_nights.c ${RT}/game_xmas.c
    ${ROOT}/src/audio/scsp.cpp ${ROOT}/src/audio/snd_saturn.cpp
    ${MUS}/m68kcpu.c ${MUS}/m68kdasm.c ${MUSASHI_GEN}/m68kops.c ${MUS}/softfloat/softfloat.c
    ${GEN_SOURCES_N}
    ${GEN_SOURCES_X}
    ${NIGHTSU_SOURCES}
)
target_include_directories(nights PRIVATE ${RT} ${ROOT}/src/audio ${MUS} ${MUSASHI_GEN} ${GEN_DIR_N} ${GEN_DIR_X})
# t32: the direct calls between recompiled functions test the interpreted range (gen.h DCALL): the
# debug modes of vita_main.c (L + R + TRIANGLE) run parts of the game in the interpreter
target_compile_definitions(nights PRIVATE DCALL_CHECK)
# in a file of its own: as a definition it is written to the target's flags.make, which every object depends on
# (each change of the pad then compiled all the generated code again); file(CONFIGURE) leaves an equal file alone
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/elf_pad_n.h CONTENT "#define ELF_PAD @ELF_PAD@\n" @ONLY)
set_source_files_properties(elf_pad.c PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_BINARY_DIR}/elf_pad_n.h"
    OBJECT_DEPENDS ${CMAKE_BINARY_DIR}/elf_pad_n.h)
if(GEN_DIR_U)
    target_compile_definitions(nights PRIVATE HAVE_NIGHTSU)
    set_source_files_properties(${GEN_SOURCES_U} PROPERTIES COMPILE_OPTIONS "-w")
endif()
if(GEN_DIR_Y)
    target_compile_definitions(nights PRIVATE HAVE_XMASU)
    set_source_files_properties(${GEN_SOURCES_Y} PROPERTIES COMPILE_OPTIONS "-w")
endif()
set_source_files_properties(${GEN_SOURCES_N} ${GEN_SOURCES_X} ${MUS}/m68kcpu.c ${MUS}/m68kdasm.c ${MUSASHI_GEN}/m68kops.c ${MUS}/softfloat/softfloat.c
    PROPERTIES COMPILE_OPTIONS "-w")

target_link_libraries(nights
    vitaGL vitashark SceShaccCgExt taihen_stub mathneon SceShaccCg_stub
    vorbisfile vorbis ogg
    SceDisplay_stub SceGxm_stub SceSysmodule_stub SceCtrl_stub
    SceCommonDialog_stub SceAppUtil_stub SceAudio_stub ScePower_stub SceAppMgr_stub
    SceKernelDmacMgr_stub SceRtc_stub SceIofilemgr_stub SceSysmem_stub SceKernelThreadMgr_stub SceLibKernel_stub
    png z stdc++ m
    -Wl,--whole-archive pthread -Wl,--no-whole-archive
)

# t48 (vdp1_msaa): vitaGL's calls of these three go through gpu_msaa.c
target_link_options(nights PRIVATE -Wl,--wrap=sceGxmBeginScene -Wl,--wrap=sceGxmSetRegionClip
    -Wl,--wrap=sceGxmShaderPatcherCreateFragmentProgram)

vita_create_self(eboot.bin nights UNSAFE)
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")
# the launcher's pictures (LAUNCHER_DIR: the user's artwork, kept out of the repository)
vita_create_vpk(NightsCollection.vpk ${VITA_TITLEID} eboot.bin
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    FILE ${LAUNCHER_DIR}/1.png launcher/1.png
    FILE ${LAUNCHER_DIR}/2.png launcher/2.png
    FILE ${LAUNCHER_DIR}/3.png launcher/3.png
    FILE ${LAUNCHER_DIR}/fade_screen.png launcher/fade_screen.png
)
