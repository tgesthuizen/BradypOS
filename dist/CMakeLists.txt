# YAML-driven distribution assembly.
#
# The content of the flash image is described by a YAML distribution spec
# (dist/default.yaml for the default image, tests/dist/*.yaml for the test
# distributions) and assembled by tools/mkdist.py. This file only:
#
#   1. emits build/dist/manifest.json -- what this build produced (component
#      ELFs, output names, romfs directories, init modes from the targets'
#      INIT_TASK properties, tool paths, the kernel's THREAD_MAX_COUNT),
#   2. runs mkdist.py with dist/default.yaml to assemble the default image.
#
# See tools/mkdist.py for the spec format and dist/README.md for an
# overview.

find_program(GENROMFS_EXECUTABLE genromfs REQUIRED)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(
  COMMAND ${Python3_EXECUTABLE} -c "import yaml"
  RESULT_VARIABLE _mkdist_yaml_result
  OUTPUT_QUIET
  ERROR_QUIET
)
if(NOT _mkdist_yaml_result EQUAL 0)
  message(FATAL_ERROR
    "PyYAML is required to assemble distribution images (tools/mkdist.py), "
    "but '${Python3_EXECUTABLE}' cannot import the yaml module. Install it "
    "(e.g. 'apt-get install python3-yaml') or configure with "
    "-DPython3_EXECUTABLE=<python with PyYAML>.")
endif()

# /etc/version content (configured from version.in); mkdist.py copies it
# into the romfs of every spec that enables etc.version.
configure_file(version.in version)

# --- build/dist/manifest.json ----------------------------------------------

get_property(_dist_components GLOBAL PROPERTY BRADYPOS_DIST_COMPONENTS)

set(_manifest "{}")
string(JSON _manifest SET "${_manifest}" version 1)
string(JSON _manifest SET "${_manifest}" components "{}")
foreach(_entry ${_dist_components})
  string(REPLACE "|" ";" _pair "${_entry}")
  list(GET _pair 0 _target)
  list(GET _pair 1 _dir)
  get_target_property(_output_name ${_target} OUTPUT_NAME)
  if(NOT _output_name)
    set(_output_name ${_target})
  endif()
  # The init mode comes from the target's INIT_TASK property (set next to
  # the target definition); components without it get JSON null.
  get_target_property(_init_task ${_target} INIT_TASK)
  set(_init_json "null")
  if(_init_task)
    set(_init_json "\"${_init_task}\"")
  endif()
  # Privileged spawns: components whose target sets
  # PRIVILEGED_MAIN are started inside root's own address space; mkdist
  # gives their inittab entries the `privload` action.
  get_target_property(_privileged_main ${_target} PRIVILEGED_MAIN)
  set(_priv_json "false")
  if(_privileged_main)
    set(_priv_json "true")
  endif()
  string(JSON _component SET "{}" elf "\"$<TARGET_FILE:${_target}>\"")
  string(JSON _component SET "${_component}" output_name "\"${_output_name}\"")
  string(JSON _component SET "${_component}" dir "\"${_dir}\"")
  string(JSON _component SET "${_component}" init ${_init_json})
  string(JSON _component SET "${_component}" privileged ${_priv_json})
  string(JSON _manifest SET "${_manifest}" components ${_target} "${_component}")
endforeach()

string(JSON _manifest SET "${_manifest}" boot_elf "\"$<TARGET_FILE:boot>\"")
string(JSON _manifest SET "${_manifest}"
  version_file "\"${CMAKE_CURRENT_BINARY_DIR}/version\"")
string(JSON _manifest SET "${_manifest}"
  motd_file "\"${CMAKE_CURRENT_SOURCE_DIR}/motd.txt\"")
string(JSON _tools SET "{}" objcopy "\"${CMAKE_OBJCOPY}\"")
string(JSON _tools SET "${_tools}" objdump "\"${CMAKE_OBJDUMP}\"")
string(JSON _tools SET "${_tools}" genromfs "\"${GENROMFS_EXECUTABLE}\"")
string(JSON _manifest SET "${_manifest}" tools "${_tools}")

# The kernel's thread limit, parsed from kern/thread.c so the manifest
# cannot drift out of sync with the kernel. mkdist.py checks each spec's
# inittab against it (see the thread-budget check in tools/mkdist.py).
file(STRINGS "${CMAKE_SOURCE_DIR}/kern/thread.c" _thread_max_line
  REGEX "THREAD_MAX_COUNT = [0-9]+")
if(NOT _thread_max_line)
  message(FATAL_ERROR
    "Could not parse THREAD_MAX_COUNT from kern/thread.c; the distribution "
    "manifest needs it for the inittab thread-budget check.")
endif()
string(REGEX MATCH "[0-9]+" _thread_max "${_thread_max_line}")
string(JSON _manifest SET "${_manifest}" thread_max_count ${_thread_max})

file(GENERATE
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/manifest.json"
  CONTENT "${_manifest}")

# --- default image -----------------------------------------------------------

set(MKDIST "${CMAKE_SOURCE_DIR}/tools/mkdist.py")
set(DIST_SPEC "${CMAKE_CURRENT_SOURCE_DIR}/default.yaml")

# The image depends on every registered component so mkdist.py never runs
# before the ELFs it may copy exist (the default spec only selects a subset;
# test distribution specs are stamped manually from the same build).
set(_image_deps boot "${CMAKE_CURRENT_BINARY_DIR}/manifest.json")
foreach(_entry ${_dist_components})
  string(REPLACE "|" ";" _pair "${_entry}")
  list(GET _pair 0 _target)
  list(APPEND _image_deps ${_target})
endforeach()

add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/bradypos.bin"
  COMMAND ${Python3_EXECUTABLE} "${MKDIST}"
          --build "${CMAKE_BINARY_DIR}"
          --spec "${DIST_SPEC}"
          -o "${CMAKE_CURRENT_BINARY_DIR}/bradypos.bin"
  DEPENDS ${_image_deps}
          "${MKDIST}"
          "${DIST_SPEC}"
          "${CMAKE_CURRENT_BINARY_DIR}/version"
          "${CMAKE_CURRENT_SOURCE_DIR}/motd.txt"
  COMMENT "Assembling flash image from dist/default.yaml (mkdist.py)"
  VERBATIM
)

add_custom_target(
  image
  ALL
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/bradypos.bin"
)

install(
  FILES "${CMAKE_CURRENT_BINARY_DIR}/bradypos.bin"
  DESTINATION ${CMAKE_INSTALL_DATADIR}
)
