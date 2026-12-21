# Build-tree sysroot produced by the pure-cmake newlib build (newlib/).
# Set here (not inside newlib/) so sibling directories can see it.
set(NEWLIB_SYSROOT ${CMAKE_CURRENT_BINARY_DIR}/newlib/sysroot)

add_subdirectory(buddy)
add_subdirectory(elf)
add_subdirectory(heap)
add_subdirectory(l4)
add_subdirectory(newlib)
add_subdirectory(romfs)
add_subdirectory(rp2040_utils)
add_subdirectory(semihosting)
add_subdirectory(string)
add_subdirectory(tinyprintf)
add_subdirectory(vfs)
