# The fuzz targets (docs/DESIGN.md section 16). Each one needs a clang with libFuzzer. tools/fuzz.sh
# builds and runs them.
option(VW_FUZZ_COVERAGE "Count which lines ran. tools/fuzz.sh coverage uses it" OFF)
if(VW_FUZZ_COVERAGE)
  target_compile_options(vw_options INTERFACE -fprofile-instr-generate -fcoverage-mapping)
  target_link_options(vw_options INTERFACE -fprofile-instr-generate)
endif()

# vw_fuzz_target(name module [more sources...]) builds fuzz_<name>.cpp.
function(vw_fuzz_target name module)
  add_executable(fuzz_${name} fuzz_${name}.cpp ${ARGN})
  target_link_libraries(fuzz_${name} PRIVATE vw_${module})
  target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
endfunction()

vw_fuzz_target(container store)
vw_fuzz_target(manifest store section_mutator.cpp)
vw_fuzz_target(log wal test_library.cpp)
# The second reader of the log. It uses the test library for its own checks only.
target_include_directories(fuzz_log PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(fuzz_log PRIVATE vw_extern)
vw_fuzz_target(segment engine section_mutator.cpp)
vw_fuzz_target(codes index section_mutator.cpp)
vw_fuzz_target(graph index section_mutator.cpp)
vw_fuzz_target(text_index text section_mutator.cpp)
vw_fuzz_target(field_index filter section_mutator.cpp)
vw_fuzz_target(fields engine section_mutator.cpp)
vw_fuzz_target(requests engine section_mutator.cpp)
vw_fuzz_target(differential engine)
vw_fuzz_target(filter filter)
vw_fuzz_target(tokenizer text)

# Writes the first inputs of all targets. It has its own main(), so it is no fuzz target. The
# coverage build uses the inputs of the "fuzz" build. Without the memory checker, a program that is
# no fuzz target has nobody who takes the counters.
if(NOT VW_FUZZ_COVERAGE)
  add_executable(make_seeds make_seeds.cpp)
  target_link_libraries(make_seeds PRIVATE vw_engine)
endif()
