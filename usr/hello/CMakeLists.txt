cmake_minimum_required(VERSION 3.20)

project(
  hello
  LANGUAGES C
  VERSION 0.2.0
)

# Standard C (newlib) demo program, built only through the
# bradypos_add_standard_program() helper (cmake/BradyposProgram.cmake).
bradypos_add_standard_program(hello hello.c)
