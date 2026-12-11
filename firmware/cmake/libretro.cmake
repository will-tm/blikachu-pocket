# Copyright (c) 2026 Camille BAUD
# SPDX-License-Identifier: Apache-2.0
# Source lists adapted from the supplied Zephyr libretro frontend and the
# pinned cores' Makefile.common files. Cores are explicit build targets;
# application linkage is owned by the frontend.

set(LR_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/deps/libretro)
set(LR_COMMON ${LR_ROOT}/common)

function(lr_allocator target)
  set(renames)
  foreach(allocator malloc calloc realloc reallocarray free memalign aligned_alloc posix_memalign strdup strndup)
    list(APPEND renames --redefine-sym ${allocator}=lr_${allocator})
  endforeach()
  # Rename archive references after compilation: defining malloc/free macros
  # breaks the C++ standard library's declarations in <cstdlib>.
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} ${renames} $<TARGET_FILE:${target}>
    COMMAND ${CMAKE_RANLIB} $<TARGET_FILE:${target}>
    VERBATIM)
endfunction()

function(lr_core target)
  add_library(${target} STATIC EXCLUDE_FROM_ALL ${ARGN})
  target_link_libraries(${target} PRIVATE zephyr_interface zephyr_generated_headers)
  target_compile_definitions(${target} PRIVATE
    _DEFAULT_SOURCE __LIBRETRO__ HAVE_STDINT_H HAVE_INTTYPES_H BLIKACHU_DMA_CHECKPOINT
    option_cats_us=${target}_option_cats_us
    option_defs_us=${target}_option_defs_us
    options_us=${target}_options_us)
  target_compile_options(${target} PRIVATE -fno-strict-aliasing)
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  lr_allocator(${target})
  # Each core implements the same API; only the namespaced table is public.
  foreach(entry init deinit api_version get_system_info get_system_av_info
      set_environment set_video_refresh set_audio_sample set_audio_sample_batch
      set_input_poll set_input_state set_controller_port_device reset run
      serialize_size serialize unserialize cheat_reset cheat_set load_game
      load_game_special unload_game get_region get_memory_data get_memory_size)
    target_compile_definitions(${target} PRIVATE retro_${entry}=${target}_${entry})
  endforeach()
endfunction()

set(NOFRENDO ${CMAKE_CURRENT_SOURCE_DIR}/deps/retro-go/retro-core/components/nofrendo)
file(GLOB NOFRENDO_SRC CONFIGURE_DEPENDS ${NOFRENDO}/nes/*.c ${NOFRENDO}/mappers/*.c)
lr_core(lr_nofrendo ${NOFRENDO}/nofrendo.c ${NOFRENDO_SRC}
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/nofrendo_libretro.c)
target_include_directories(lr_nofrendo PRIVATE ${NOFRENDO} ${LR_COMMON}/include)

set(GPSP ${LR_ROOT}/gpsp)
set(GPSP_SRC ${GPSP}/bios_data.S ${GPSP}/video.cc ${GPSP}/cpu.cc
  ${GPSP}/riscv/rv32_block_runtime.cc)
foreach(source main gba_memory gba_rom_scan savestate input sound cheats memmap
    serial gbp rfu serial_proto cpu_threaded libretro/libretro)
  list(APPEND GPSP_SRC ${GPSP}/${source}.c)
endforeach()
foreach(source arm_alu arm_branch arm_mul codegen fallback platform thumb_alu
    arm_memory arm_system block_emit block_link ram_units thumb_memory
    flow_timing arm_flow_alu arm_flow_full thumb_flow_full)
  list(APPEND GPSP_SRC ${GPSP}/riscv/rv32_${source}.c)
endforeach()
foreach(source stub arm_io arm_palette interpreter_stub rom_load thumb_multi_ram
    thumb_ram_helper thumb_ram_store thumb_exit_shared)
  list(APPEND GPSP_SRC ${GPSP}/riscv/rv32_${source}.S)
endforeach()
# The per-frame C paths (PPU renderer, memory/IO, sound, frame loop) and the
# JIT runtime stubs run from PSRAM, which fetches a cache line ~5x faster than XIP flash. Their sections
# get a .lrhot prefix so only memory.ld places them: in gpSP's data overlay,
# copied from flash when the core starts.
set(GPSP_HOT ${GPSP}/video.cc ${GPSP}/gba_memory.c ${GPSP}/sound.c ${GPSP}/main.c)
foreach(source stub arm_io arm_palette rom_load thumb_multi_ram thumb_ram_helper
    thumb_ram_store thumb_exit_shared)
  list(APPEND GPSP_HOT ${GPSP}/riscv/rv32_${source}.S)
endforeach()
list(REMOVE_ITEM GPSP_SRC ${GPSP_HOT})
lr_core(lr_gpsp ${GPSP_SRC})
lr_core(lr_gpsp_hot ${GPSP_HOT})
add_custom_command(TARGET lr_gpsp_hot POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} --prefix-alloc-sections=.lrhot $<TARGET_FILE:lr_gpsp_hot>
  VERBATIM)
# Small functions the frame loop calls on every scheduler event, from files
# that otherwise stay in flash: renamed into gpSP's PSRAM image beside it.
set(GPSP_HOT_FUNCTIONS check_interrupt check_and_raise_interrupts flag_interrupt
  serial_next_event update_serial gpsp_rv32_take_memory_alert
  block_lookup_address_thumb block_lookup_address_arm execute_arm_translate)
set(GPSP_HOT_RENAMES)
foreach(function ${GPSP_HOT_FUNCTIONS})
  list(APPEND GPSP_HOT_RENAMES --rename-section .text.${function}=.lrhot.text.${function})
endforeach()
add_custom_command(TARGET lr_gpsp POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} ${GPSP_HOT_RENAMES} $<TARGET_FILE:lr_gpsp>
  VERBATIM)
target_link_libraries(lr_gpsp INTERFACE lr_gpsp_hot)
target_link_libraries(lr_gpsp_hot INTERFACE lr_gpsp)
set(GPSP_CACHE_DEFINITIONS GPSP_RV32_ROM_CACHE_KIB=1280 GPSP_RV32_RAM_CACHE_KIB=256
  GPSP_RV32_CODE_CHUNK_KIB=128)
foreach(target lr_gpsp lr_gpsp_hot)
  target_include_directories(${target} PRIVATE ${GPSP} ${GPSP}/include ${GPSP}/libretro
    ${LR_COMMON}/include)
  target_compile_definitions(${target} PRIVATE GPSP_RV32_JIT=1 ${GPSP_CACHE_DEFINITIONS}
    BUFFER_SIZE=8192
    HAVE_STRINGS_H INLINE=inline FRONTEND_SUPPORTS_RGB565 GPSP_NO_COLOR_CORRECTION
    perf_cb=lr_gpsp_perf_cb cheats=lr_gpsp_cheats)
  target_compile_options(${target} PRIVATE -O3
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti -fno-exceptions>)
endforeach()
# Size over speed outside the per-frame paths: the ARM interpreter, less frequently used
# translators and frontend glue. Keep the Thumb compiler and linker at -O3.
set(GPSP_COLD ${GPSP}/cpu.cc)
foreach(source libretro/libretro cheats rfu serial serial_proto gbp savestate
    memmap gba_rom_scan input)
  list(APPEND GPSP_COLD ${GPSP}/${source}.c)
endforeach()
foreach(source arm_alu arm_branch arm_mul fallback platform
    arm_memory arm_system block_emit block_link ram_units thumb_memory
    flow_timing arm_flow_alu arm_flow_full)
  list(APPEND GPSP_COLD ${GPSP}/riscv/rv32_${source}.c)
endforeach()
set_source_files_properties(${GPSP_COLD} TARGET_DIRECTORY lr_gpsp PROPERTIES COMPILE_OPTIONS -Os)

set(SNES ${LR_ROOT}/snes9x2005)
set(SNES_SRC)
foreach(source apu soundux spc700 c4 c4emu cheats cheats2 clip cpu cpuexec
    cpuops data dma dsp1 fxemu fxinst getset gfx globals memmap obc1 ppu sa1
    sa1cpu sdd1 sdd1emu seta seta010 seta011 seta018 spc7110 spc7110dec srtc tile)
  list(APPEND SNES_SRC ${SNES}/source/${source}.c)
endforeach()
# The 65816 and SPC700 cores, memory access, DMA, PPU, tile renderer, sound
# mixing and DSP-1 run from PSRAM like gpSP's hot paths (see GPSP_HOT).
set(SNES_HOT)
foreach(source cpuops cpuexec getset spc700 dma ppu gfx tile soundux apu dsp1)
  list(APPEND SNES_HOT ${SNES}/source/${source}.c)
endforeach()
list(REMOVE_ITEM SNES_SRC ${SNES_HOT})
lr_core(lr_snes9x2005 ${SNES}/libretro.c ${SNES_SRC}
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/snes_readonly.c)
lr_core(lr_snes9x2005_hot ${SNES_HOT})
add_custom_command(TARGET lr_snes9x2005_hot POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} --prefix-alloc-sections=.lrhot $<TARGET_FILE:lr_snes9x2005_hot>
  VERBATIM)
target_link_libraries(lr_snes9x2005 INTERFACE lr_snes9x2005_hot)
target_link_libraries(lr_snes9x2005_hot INTERFACE lr_snes9x2005)
foreach(target lr_snes9x2005 lr_snes9x2005_hot)
  target_include_directories(${target} PRIVATE ${SNES} ${SNES}/source
    ${LR_COMMON}/include ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro)
  target_compile_definitions(${target} PRIVATE LOAD_FROM_MEMORY RIGHTSHIFT_IS_SAR
    INLINE=inline NO_SPEEDHACKS SNES_READONLY_ROM PPU=lr_snes9x2005_PPU)
endforeach()

set(GB ${LR_ROOT}/gambatte)
set(GB_SRC)
foreach(source bootloader cpu gambatte initstate interrupter interruptrequester
    gambatte-memory sound statesaver tima video video_libretro mem/cartridge
    mem/cartridge_libretro mem/huc3 mem/memptrs mem/rtc sound/channel1
    sound/channel2 sound/channel3 sound/channel4 sound/duty_unit sound/envelope_unit
    sound/length_counter video/ly_counter video/lyc_irq video/next_m0_time
    video/ppu video/sprite_mapper)
  list(APPEND GB_SRC ${GB}/libgambatte/src/${source}.cpp)
endforeach()
# CPU, memory, PPU, sound and timers run from PSRAM like gpSP's hot paths
# (see GPSP_HOT). Objects with static constructors stay in flash: the
# constructor list is collected from liblr_gambatte.a.
set(GB_HOT ${GB}/libgambatte/libretro/blipper.c)
foreach(source cpu gambatte-memory mem/memptrs interrupter interruptrequester sound
    tima video video/ppu video/sprite_mapper video/lyc_irq video/ly_counter
    video/next_m0_time sound/channel1 sound/channel2 sound/channel3 sound/channel4
    sound/duty_unit sound/length_counter)
  list(APPEND GB_HOT ${GB}/libgambatte/src/${source}.cpp)
endforeach()
list(REMOVE_ITEM GB_SRC ${GB_HOT})
lr_core(lr_gambatte ${GB_SRC} ${GB}/libgambatte/libretro/libretro.cpp
  ${GB}/libgambatte/libretro/gambatte_log.c ${GB}/libgambatte/libretro/cc_resampler.c)
lr_core(lr_gambatte_hot ${GB_HOT})
add_custom_command(TARGET lr_gambatte_hot POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} --prefix-alloc-sections=.lrhot $<TARGET_FILE:lr_gambatte_hot>
  VERBATIM)
target_link_libraries(lr_gambatte INTERFACE lr_gambatte_hot)
target_link_libraries(lr_gambatte_hot INTERFACE lr_gambatte)
foreach(target lr_gambatte lr_gambatte_hot)
  target_include_directories(${target} PRIVATE ${GB}/libgambatte/src
    ${GB}/libgambatte/include ${GB}/common ${GB}/common/resample
    ${GB}/libgambatte/libretro ${LR_COMMON}/include)
  target_compile_definitions(${target} PRIVATE VIDEO_RGB565
    CC_RESAMPLER_NO_HIGHPASS HAVE_NO_LANGEXTRA)
  target_compile_options(${target} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
endforeach()

set(COMMON_SRC)
foreach(source compat/compat_posix_string compat/compat_snprintf
    compat/compat_strcasestr compat/compat_strl compat/fopen_utf8
    encodings/encoding_utf file/file_path file/file_path_io streams/file_stream
    streams/file_stream_transforms streams/memory_stream string/stdstring time/rtime)
  list(APPEND COMMON_SRC ${LR_COMMON}/${source}.c)
endforeach()
add_library(lr_common STATIC EXCLUDE_FROM_ALL ${COMMON_SRC})
target_include_directories(lr_common PRIVATE ${LR_COMMON}/include)
target_compile_definitions(lr_common PRIVATE _DEFAULT_SOURCE PATH_MAX=1024)
target_link_libraries(lr_common PRIVATE zephyr_interface zephyr_generated_headers)
lr_allocator(lr_common)

add_library(lr_frontend STATIC EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/core.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/content.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/memory.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/lifetime.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/session.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/environment.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/vfs.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/gpsp_platform.c)
target_include_directories(lr_frontend PRIVATE ${LR_COMMON}/include ${GPSP}/include)
target_compile_definitions(lr_frontend PRIVATE ${GPSP_CACHE_DEFINITIONS})
target_link_libraries(lr_frontend PRIVATE zephyr_interface zephyr_generated_headers)

add_custom_target(libretro_cores DEPENDS lr_gambatte lr_gambatte_hot lr_snes9x2005 lr_snes9x2005_hot lr_nofrendo lr_gpsp lr_gpsp_hot lr_common lr_frontend)
