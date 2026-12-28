# Build-tree sysroot produced by the pure-cmake newlib build (newlib/) and
# consumed by the standard-C program support library (newlib-bradypos/)
# and cmake/BradyposProgram.cmake. Set here so both sibling directories
# see it.
set(NEWLIB_SYSROOT ${CMAKE_CURRENT_BINARY_DIR}/newlib/sysroot)

add_subdirectory(buddy)
add_subdirectory(elf)
add_subdirectory(heap)
add_subdirectory(l4)
add_subdirectory(libyaml)
add_subdirectory(newlib)
add_subdirectory(newlib-bradypos)
add_subdirectory(romfs)
add_subdirectory(rp2040_utils)
add_subdirectory(semihosting)
add_subdirectory(string)
add_subdirectory(tinyprintf)
add_subdirectory(vfs)
