set(BRADYPOS_USER_LINKER_SCRIPT ${BRADYPOS_ROM_APP_LINKER_SCRIPT})
set(BRADYPOS_USER_VERSION_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/version.ld)

add_subdirectory(bsh)
add_subdirectory(floattest)
add_subdirectory(hello)
add_subdirectory(pl011)
add_subdirectory(root)
add_subdirectory(rootstat)
add_subdirectory(sdcard)
add_subdirectory(sdinfo)
add_subdirectory(shterm)
add_subdirectory(spi)

# Register the userspace components with the distribution manifest
# (dist/CMakeLists.txt emits build/dist/manifest.json for tools/mkdist.py).
# Which of them a distribution image actually contains, and which are
# spawned via /etc/inittab, is decided by the YAML specs (dist/*.yaml,
# tests/dist/*.yaml), not here. root is loaded by the bootloader from
# /sbin; the INIT_TASK properties next to the target definitions (bsh,
# pl011, sdcard, spi) remain the source of the init mode in the manifest.
bradypos_register_dist_component(root sbin)
bradypos_register_dist_component(bsh bin)
bradypos_register_dist_component(pl011 bin)
bradypos_register_dist_component(sdcard bin)
bradypos_register_dist_component(sdinfo bin)
bradypos_register_dist_component(shterm bin)
bradypos_register_dist_component(spi bin)
