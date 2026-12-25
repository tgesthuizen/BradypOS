# DistManifest.cmake -- component registry for YAML-driven distribution
# assembly (tools/mkdist.py).
#
# Components (kernel, init, userspace programs, integration test suites)
# register themselves here together with the romfs directory they belong
# to (/sbin or /bin). dist/CMakeLists.txt turns the registry into
# build/dist/manifest.json, which tools/mkdist.py reads together with a
# YAML distribution spec (dist/*.yaml, tests/dist/*.yaml) to assemble a
# flash image.
#
# The init mode of a component is deliberately NOT registered here: it
# stays in the target's INIT_TASK property next to the target definition,
# so changing a target's init behavior never requires touching the
# registry.

function(bradypos_register_dist_component target dir)
  if(NOT TARGET ${target})
    message(FATAL_ERROR
      "bradypos_register_dist_component: no such target: '${target}'")
  endif()
  if(NOT "${dir}" STREQUAL "sbin" AND NOT "${dir}" STREQUAL "bin"
     AND NOT "${dir}" STREQUAL "libexec/tests")
    message(FATAL_ERROR
      "bradypos_register_dist_component(${target}): dir must be 'sbin', "
      "'bin' or 'libexec/tests', got '${dir}'")
  endif()
  get_property(components GLOBAL PROPERTY BRADYPOS_DIST_COMPONENTS)
  foreach(entry ${components})
    string(REPLACE "|" ";" pair "${entry}")
    list(GET pair 0 registered_target)
    if("${registered_target}" STREQUAL "${target}")
      message(FATAL_ERROR
        "bradypos_register_dist_component: target '${target}' is already "
        "registered")
    endif()
  endforeach()
  list(APPEND components "${target}|${dir}")
  set_property(GLOBAL PROPERTY BRADYPOS_DIST_COMPONENTS "${components}")
endfunction()
