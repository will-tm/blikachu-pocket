# Writes ${OUT} with the firmware version from `git describe`, rewriting it
# only when the version changes. Run at every build (see CMakeLists.txt).
execute_process(COMMAND git describe --tags --always --dirty
  WORKING_DIRECTORY ${SRC} OUTPUT_VARIABLE version
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT version)
  set(version "unknown")
endif()
file(WRITE ${OUT}.tmp "#define BLIKACHU_VERSION \"${version}\"\n")
execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OUT}.tmp ${OUT})
