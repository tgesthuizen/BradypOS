cmake_minimum_required(VERSION 3.20)

project(
  rootstat
  LANGUAGES C
  VERSION 0.1.0
)

# Standard C (newlib) program, built only through the
# bradypos_add_standard_program() helper (cmake/BradyposProgram.cmake).
# On top of the sysroot includes it needs the L4 IPC headers and root's
# protocol header for the ROOT_STATS request.
bradypos_add_standard_program(rootstat rootstat.c)
target_include_directories(
  rootstat
  PRIVATE
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/usr/root/include
)
