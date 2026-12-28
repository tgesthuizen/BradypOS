cmake_minimum_required(VERSION 3.20)

project(
  floattest
  LANGUAGES C
  VERSION 0.1.0
)

# Float printf/scanf (%f) investigation program, built only through the
# bradypos_add_standard_program() helper (cmake/BradyposProgram.cmake).
bradypos_add_standard_program(floattest floattest.c)
