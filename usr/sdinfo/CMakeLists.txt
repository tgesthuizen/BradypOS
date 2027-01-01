cmake_minimum_required(VERSION 3.20)

project(
  sdinfo
  LANGUAGES C ASM
  VERSION 0.2.0
)

add_executable(
  sdinfo

  data.s
  sdinfo.c
)

target_link_libraries(
  sdinfo
  PUBLIC
  l4
  libroot
  libstring
)

target_link_options(
  sdinfo
  PUBLIC
  -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
  -T ${BRADYPOS_USER_LINKER_SCRIPT}
  -Wl,--version-script,${BRADYPOS_USER_VERSION_SCRIPT}
  -pie
)
set_target_properties(
  sdinfo
  PROPERTIES
  OUTPUT_NAME sdinfo
  LINK_DEPENDS "${BRADYPOS_USER_LINKER_SCRIPT};${BRADYPOS_USER_VERSION_SCRIPT}"
  INIT_TASK spawn
)
