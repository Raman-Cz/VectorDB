# Each file tests/unit/<module>_*_test.cpp belongs to the program test_<module>. A new test file
# needs no change here. The exception is engine_*_memory_test.cpp: these compare numbers with the real
# heap, so they have the program test_engine_memory, whose heap no other test has used. Another one is
# capi_no_memory_test.cpp, see below.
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
  set_tests_properties(${name} PROPERTIES LABELS "${ARG_LABELS}" TIMEOUT ${VW_TEST_TIMEOUT})
endfunction()

foreach(module base fs wal store index filter text engine service server)
  if(TARGET vw_${module})
    file(GLOB files CONFIGURE_DEPENDS unit/${module}_*_test.cpp)
    list(FILTER files EXCLUDE REGEX "/engine_[a-z_]*_memory_test\\.cpp$")
    vw_test_program(test_${module} SOURCES ${files} LINK vw_${module} LABELS unit)
  endif()
endforeach()
if(TARGET vw_engine)
  file(GLOB files CONFIGURE_DEPENDS unit/engine_*_memory_test.cpp)
  vw_test_program(test_engine_memory SOURCES ${files} LINK vw_engine LABELS unit)
endif()

# The tests of the command line start the real program.
file(GLOB files CONFIGURE_DEPENDS unit/cli_*_test.cpp)
vw_test_program(test_cli SOURCES ${files} LINK vw_server LABELS unit)
target_compile_definitions(test_cli PRIVATE VW_PROGRAM="$<TARGET_FILE:vecwell>" VW_API_DOCUMENT="${PROJECT_SOURCE_DIR}/docs/API.md")
add_dependencies(test_cli vecwell)

# The tests of the C interface use the shared library, as other programs do. capi_example.c proves
# that the header is plain C and that its example works.
enable_language(C)
file(GLOB files CONFIGURE_DEPENDS unit/capi_*_test.cpp)
list(FILTER files EXCLUDE REGEX "/capi_no_memory_test\\.cpp$")
vw_test_program(test_capi SOURCES ${files} unit/capi_example.c LINK vecwell_c vw_base LABELS unit)
set_target_properties(test_capi PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)
target_compile_definitions(test_capi PRIVATE VW_LIBRARY="$<TARGET_FILE:vecwell_c>")

# This test replaces operator new. On macOS, the shared library of the tsan build takes operator new
# from the library of tsan, so the one of the test would not count there. Here the C interface is a part
# of the program, and every build has only one operator new.
vw_test_program(test_capi_memory SOURCES unit/capi_no_memory_test.cpp ${PROJECT_SOURCE_DIR}/src/capi/capi.cpp LINK vw_service LABELS unit)
target_include_directories(test_capi_memory PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_capi_memory PRIVATE VW_VERSION="${PROJECT_VERSION}")

# The model test and the crash checker (docs/DESIGN.md section 16). They know the engine only through
# src/engine/database.h. The same programs run against a toy engine, which tests the checker itself.
add_library(vw_model_check STATIC
  model/rules.cpp model/words.cpp model/model.cpp model/model_search.cpp model/workload.cpp model/spoil.cpp model/op_text.cpp
  model/compare.cpp model/watch_fs.cpp model/runner.cpp model/judge.cpp model/recovery.cpp model/purge_check.cpp model/checker.cpp)
target_include_directories(vw_model_check PUBLIC ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(vw_model_check PUBLIC vw_options vw_base vw_fs)
file(RELATIVE_PATH vw_test_folder ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})

function(vw_model_programs test runner)
  vw_test_program(${test} SOURCES model/model_test.cpp model/model_rules_test.cpp ${ARGN} LINK vw_model_check LABELS model)
  add_executable(${runner} model/crash_runner.cpp ${ARGN})
  target_link_libraries(${runner} PRIVATE vw_model_check)
  # A failed run prints the command that repeats it.
  foreach(program ${test} ${runner})
    target_compile_definitions(${program} PRIVATE VW_RUNNER="${vw_test_folder}/${runner}")
  endforeach()
endfunction()

vw_model_programs(test_model_toy crash_runner_toy
  model/toy_engine.cpp model/toy_calls.cpp model/toy_search.cpp model/toy_state.cpp)
target_compile_definitions(test_model_toy PRIVATE VW_MODEL_TOY)
if(TARGET vw_engine)
  get_target_property(vw_engine_sources vw_engine SOURCES)
  if("${vw_engine_sources}" MATCHES "engine/database\\.cpp")
    vw_model_programs(test_model crash_runner)
    target_link_libraries(test_model PRIVATE vw_engine)
    target_link_libraries(crash_runner PRIVATE vw_engine)
  endif()
endif()

# docs/FORMAT.md describes the files. tools/read_format.py was written from that document only, so this
# test compares the document with the engine.
if(TARGET vw_engine)
  add_executable(make_sample format/make_sample.cpp)
  target_link_libraries(make_sample PRIVATE vw_engine)
  add_test(NAME format COMMAND ${CMAKE_COMMAND} -E env python3 ${PROJECT_SOURCE_DIR}/tests/format/format_test.py
    $<TARGET_FILE:make_sample> $<TARGET_FILE:vecwell>)
  set_tests_properties(format PROPERTIES LABELS unit TIMEOUT 600 ENVIRONMENT "VW_TEST_HOOKS=$<BOOL:${VW_TEST_HOOKS}>")
endif()

# The page of the dashboard in a real browser. Without a Chrome, these two are skipped.
# The second one breaks the page in many ways, and each time a test must fail.
foreach(mode "" --planted)
  string(REPLACE "--" "_" suffix "${mode}")
  add_test(NAME dashboard_page${suffix} COMMAND ${CMAKE_COMMAND} -E env PYTHONDONTWRITEBYTECODE=1
    python3 ${CMAKE_CURRENT_SOURCE_DIR}/page/dashboard_test.py $<TARGET_FILE:vecwell> ${mode})
  set_tests_properties(dashboard_page${suffix} PROPERTIES LABELS unit TIMEOUT 600 SKIP_RETURN_CODE 77)
endforeach()

add_test(NAME code_rules COMMAND ${CMAKE_COMMAND} -E env python3 ${PROJECT_SOURCE_DIR}/tools/check_rules.py)
set_tests_properties(code_rules PROPERTIES LABELS unit)

# The tests of the Python package, if this Python has pytest. For another one: -DVW_PYTHON=/path/to/python.
# A checked library cannot run inside of a normal Python, so the presets debug and tsan leave them out.
set(VW_PYTHON python3 CACHE STRING "The Python that runs the tests in python/tests. It needs pytest, and numpy for some tests")
execute_process(COMMAND ${VW_PYTHON} -c "import pytest" RESULT_VARIABLE vw_no_pytest OUTPUT_QUIET ERROR_QUIET)
if(vw_no_pytest)
  message(STATUS "${VW_PYTHON} has no pytest, so the tests of the Python package do not run")
elseif(NOT VW_SANITIZE)
  # One test for each file, so that they run side by side.
  file(GLOB vw_python_files CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/python/tests/test_*.py)
  foreach(file ${vw_python_files})
    get_filename_component(name ${file} NAME_WE)
    add_test(NAME python_${name} COMMAND ${VW_PYTHON} -m pytest -q -p no:cacheprovider ${file})
    set_tests_properties(python_${name} PROPERTIES LABELS unit TIMEOUT 600 ENVIRONMENT
      "VECWELL_LIBRARY=$<TARGET_FILE:vecwell_c>;PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONDONTWRITEBYTECODE=1")
  endforeach()
endif()
