cmake_minimum_required(VERSION 3.20)

project(spi
  LANGUAGES C ASM
  VERSION 0.2.0
)

add_executable(
  spi

  data.s
  spi.c
)

target_link_libraries(
  spi
  PUBLIC
  l4
  libroot
  librp2040_utils
  libstring
)

target_link_options(
  spi
  PUBLIC
  -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
  -T ${BRADYPOS_USER_LINKER_SCRIPT}
  -Wl,--version-script,${BRADYPOS_USER_VERSION_SCRIPT}
  -pie
)
set_target_properties(
  spi
  PROPERTIES
  OUTPUT_NAME spi
  LINK_DEPENDS "${BRADYPOS_USER_LINKER_SCRIPT};${BRADYPOS_USER_VERSION_SCRIPT}"
  INIT_TASK spawn
)
