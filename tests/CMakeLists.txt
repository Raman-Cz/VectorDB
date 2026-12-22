# Each file tests/unit/<module>_*_test.cpp belongs to the program test_<module>. A new test file
# needs no change here.
add_library(vw_test_main OBJECT test_main.cpp)
target_link_libraries(vw_test_main PUBLIC vw_options vw_extern vw_base)

function(vw_test_program name)
  cmake_parse_arguments(ARG "" "" "SOURCES;LINK;LABELS" ${ARGN})
  if(NOT ARG_SOURCES)
    return()
  endif()
  add_executable(${name} ${ARG_SOURCES} $<TARGET_OBJECTS:vw_test_main>)
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tests)
  target_link_libraries(${name} PRIVATE vw_extern ${ARG_LINK})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES LABELS "${ARG_LABELS}" TIMEOUT 600)
endfunction()

foreach(module base fs wal store index filter text engine service)
  if(TARGET vw_${module})
    file(GLOB files CONFIGURE_DEPENDS unit/${module}_*_test.cpp)
    vw_test_program(test_${module} SOURCES ${files} LINK vw_${module} LABELS unit)
  endif()
endforeach()

add_test(NAME code_rules COMMAND ${CMAKE_COMMAND} -E env python3 ${PROJECT_SOURCE_DIR}/tools/check_rules.py)
set_tests_properties(code_rules PROPERTIES LABELS unit)
