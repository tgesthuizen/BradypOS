cmake_minimum_required(VERSION 3.20)

project(sdcard
  LANGUAGES C ASM
  VERSION 0.2.0
)

add_executable(
  sdcard

  data.s
  sdcard.c
)

target_link_libraries(
  sdcard
  PUBLIC
  l4
  libroot
  libstring
)

target_link_options(
  sdcard
  PUBLIC
  -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
  -T ${BRADYPOS_USER_LINKER_SCRIPT}
  -Wl,--version-script,${BRADYPOS_USER_VERSION_SCRIPT}
  -pie
)
set_target_properties(
  sdcard
  PROPERTIES
  OUTPUT_NAME sdcard
  LINK_DEPENDS "${BRADYPOS_USER_LINKER_SCRIPT};${BRADYPOS_USER_VERSION_SCRIPT}"
  INIT_TASK spawn
)
