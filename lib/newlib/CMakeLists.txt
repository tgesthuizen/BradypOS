cmake_minimum_required(VERSION 3.20)

project(newlib
  LANGUAGES C ASM
  VERSION 0.1.0 # TODO: Substitute actual version
)

add_library(newlib-headers INTERFACE)
target_link_libraries(newlib-headers INTERFACE include)

# add_subdirectory(libgloss)
add_subdirectory(newlib)
