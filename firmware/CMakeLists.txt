#
# CMakeLists.txt for blikachu-pocket
#
# SPDX-License-Identifier: Apache-2.0
#

cmake_minimum_required(VERSION 3.20.0)

# Custom board blikachu_pocket lives in boards/blikachu/.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

# wpa_supplicant keeps every BSS it has seen (default cap 1000) on the SRAM
# system heap; with ~20 networks around that heap ran out during scans.
zephyr_compile_definitions(DEFAULT_BSS_MAX_COUNT=20)

project("blikachu-pocket")

include(cmake/libretro.cmake)
zephyr_linker_sources(ROM_START ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/initializers.ld)
zephyr_linker_sources(ROM_START ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/snes_text.ld)
zephyr_linker_sources(RAM_SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/memory.ld)
option(BLIKACHU_LIBRETRO_PROBE "Link headless libretro hardware diagnostics" ON)
if(BLIKACHU_LIBRETRO_PROBE)
    target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/probe.cpp)
endif()
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/deps/libretro/common/include)
target_link_libraries(app PRIVATE lr_frontend lr_gambatte lr_snes9x2005 lr_nofrendo lr_gpsp lr_common)
zephyr_ld_options(-Wl,--wrap=__cxa_atexit)

# blikachu_version.h: `git describe` of the source tree, refreshed every build.
add_custom_target(blikachu_version
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
    -DOUT=${CMAKE_CURRENT_BINARY_DIR}/generated/blikachu_version.h
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.cmake
  BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/generated/blikachu_version.h)
add_dependencies(app blikachu_version)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
# Root CAs for Settings > Update (src/gh_ota.c), embedded as DER.
foreach(cert usertrust_rsa isrg_root_x1)
  generate_inc_file_for_target(app ${CMAKE_CURRENT_SOURCE_DIR}/certs/${cert}.der
    ${CMAKE_CURRENT_BINARY_DIR}/generated/${cert}.der.inc)
endforeach()

target_sources(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/theme.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/storage_shell.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/usb_upload.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/emu_shell.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/emu.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/menu.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/settings_ui.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/wifi_ui.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/usb_drive.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gfx.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/hud.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/input.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/storage.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/usbd_setup.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/resetinfo.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/prof.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/battery.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/charger.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/settings.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/audio.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/state.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/video.c
)
target_sources_ifdef(CONFIG_WIFI app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/wifi_prov.c)
target_sources_ifdef(CONFIG_HTTP_SERVER app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/webui.c)
target_sources_ifdef(CONFIG_LSM6DSV16X app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/imu_shell.c)
if(CONFIG_HTTP_SERVER)
    # Firmware update: WiFi OTA + USB DFU share the PSRAM staging buffer
    # (src/ota.c) and the in-place installer.
    target_sources(app PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ota.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gh_ota.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/workspace.c
    )
    if(CONFIG_BOOTLOADER_MCUBOOT)
        target_sources(app PRIVATE src/bl618/fw_install_mcuboot.c src/bl618/dfu_shell.c bootloader/dfu_request.c)
        target_include_directories(app PRIVATE bootloader)
    else()
        target_sources(app PRIVATE src/bl618/fw_install.c)
    endif()
    target_sources_ifdef(CONFIG_USBD_DFU app PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/usb_dfu.c)
endif()
# The libc malloc arena lives in PSRAM — SRAM has no room left.
zephyr_code_relocate(FILES ${ZEPHYR_BASE}/lib/libc/common/source/stdlib/malloc.c
                     LOCATION PSRAM_NOINIT NOKEEP)
# NOTE: net_pkt.c pools CANNOT live in PSRAM — verified twice
# (2026-07-05, incl. a clean NOINIT-only test): the wifi blob DMAs
# frames directly into net_buf data; PSRAM is invisible to its
# engine and the chip hard-wedges on the first RX.
if(CONFIG_HTTP_SERVER)
    # Iterable section for the `webui` HTTP service's resources.
    zephyr_linker_sources(SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/src/webui-sections.ld)
    zephyr_linker_section(NAME http_resource_desc_webui KVMA RAM_REGION GROUP RODATA_REGION)
endif()

zephyr_link_libraries(-Wl,--wrap=arch_bss_zero)
target_sources(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/early_cache.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform_bl618.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/hwdiag.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/power_latch.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/libgcc_ram.c
    # sys_arch_reboot(): Zephyr has none for BL61x.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/bl618/reboot.c
)
# DFU / OTA payload: the whole-flash image (BFNP boot header + app)
# the BootROM boots, generated offline by bflb-mcu-tool.
if(NOT CONFIG_BOOTLOADER_MCUBOOT)
set(DFU_BIN ${CMAKE_BINARY_DIR}/zephyr/zephyr.dfu.bin)
add_custom_command(
    OUTPUT ${DFU_BIN}
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/bflb_whole_img.py
            ${CMAKE_BINARY_DIR}/zephyr/zephyr.bin ${DFU_BIN}
    DEPENDS ${CMAKE_BINARY_DIR}/zephyr/zephyr.bin
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/bflb_whole_img.py
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/bflb-mcu-tool-uart
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/flash/W25Q512JV_ef4020.conf
)
add_custom_target(dfu_image ALL DEPENDS ${DFU_BIN})
add_dependencies(dfu_image zephyr_final)
endif()

target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/external
)


# Convert PNG assets to RGB565 C headers at build time.
set(ASSET_DIR ${CMAKE_CURRENT_SOURCE_DIR}/assets)
set(ASSET_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/assets)
file(MAKE_DIRECTORY ${ASSET_GEN_DIR})
set(ASSET_PNGS ${ASSET_DIR}/usb.png ${ASSET_DIR}/sleep.png ${ASSET_DIR}/hello-kitty/kitty_sleep.png)
foreach(png ${ASSET_PNGS})
    get_filename_component(name ${png} NAME_WE)
    set(hdr ${ASSET_GEN_DIR}/${name}_icon.h)
    # Full-screen art caps at the 240px panel (only shrinks if larger);
    # everything else is icon-sized at 80.
    if(name MATCHES "sleep$")
        set(asset_max 240)
    else()
        set(asset_max 80)
    endif()
    add_custom_command(
        OUTPUT ${hdr}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/png2rgb565.py ${png} ${hdr} ${asset_max}
        DEPENDS ${png} ${CMAKE_CURRENT_SOURCE_DIR}/tools/png2rgb565.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/gif2frames.py
        COMMENT "asset: ${name}.png -> ${name}_icon.h"
    )
    list(APPEND ASSET_HEADERS ${hdr})
endforeach()

add_custom_target(asset_headers DEPENDS ${ASSET_HEADERS})
add_dependencies(app asset_headers)

foreach(casing kitty pikachu)
    generate_inc_file_for_target(app ${ASSET_DIR}/${casing}-favicon.png ${ASSET_GEN_DIR}/${casing}-favicon.inc)
endforeach()
target_include_directories(app PRIVATE ${ASSET_GEN_DIR})

# Keep the video conversion and core callback hot paths optimized.
set_source_files_properties(src/emu.c src/libretro/video.c src/libretro/audio.c
    PROPERTIES COMPILE_OPTIONS "-O3")
