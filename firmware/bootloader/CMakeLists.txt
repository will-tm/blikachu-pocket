target_sources(app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/../src/theme.c
  ${CMAKE_CURRENT_LIST_DIR}/image_hash.c
  ${CMAKE_CURRENT_LIST_DIR}/dfu_screen.c
  ${CMAKE_CURRENT_LIST_DIR}/uf2_disk.c
  ${CMAKE_CURRENT_LIST_DIR}/dfu_request.c
  ${CMAKE_CURRENT_LIST_DIR}/../src/bl618/early_cache.c
  ${CMAKE_CURRENT_LIST_DIR}/chainload.c
  ${CMAKE_CURRENT_LIST_DIR}/../src/bl618/power_latch.c
  ${CMAKE_CURRENT_LIST_DIR}/../src/bl618/reboot.c
  ${CMAKE_CURRENT_LIST_DIR}/../src/bl618/libgcc_ram.c
)
zephyr_include_directories(${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/../src)
zephyr_compile_definitions(BLIKACHU_RECOVERY=1)
zephyr_link_libraries(-Wl,--wrap=do_boot -Wl,--wrap=z_prep_c -Wl,--wrap=arch_bss_zero)

set(DFU_ICON_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/assets)
file(MAKE_DIRECTORY ${DFU_ICON_DIR})
foreach(art dfu.jpg hello-kitty/kitty_dfu.png)
  get_filename_component(name ${art} NAME_WE)
  set(header ${DFU_ICON_DIR}/${name}_icon.h)
  set(key)
  if(name STREQUAL "dfu")
    set(key --key-white)
  endif()
  set(source ${CMAKE_CURRENT_LIST_DIR}/../assets/${art})
  add_custom_command(
    OUTPUT ${header}
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../tools/png2rgb565.py
            ${source} ${header} 96 ${key}
    DEPENDS ${source} ${CMAKE_CURRENT_LIST_DIR}/../tools/png2rgb565.py
            ${CMAKE_CURRENT_LIST_DIR}/../tools/gif2frames.py
  )
  list(APPEND headers ${header})
endforeach()
add_custom_target(dfu_icon DEPENDS ${headers})
add_dependencies(app dfu_icon)
target_include_directories(app PRIVATE ${DFU_ICON_DIR})
