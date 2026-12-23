cmake_minimum_required(VERSION 3.24)
project(vecwell VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(VW_SANITIZE "" CACHE STRING "address (with undefined behaviour checks), thread, or empty")
option(VW_TEST_HOOKS "Compile planted bugs and probes. Never use this for a release." ON)
set(VW_TEST_TIMEOUT 600 CACHE STRING "Seconds for one test program. The checked builds are 5 to 30 times slower")
option(VW_BUILD_FUZZERS "Build the fuzz targets (needs a clang with libFuzzer)" OFF)

find_package(Threads REQUIRED)
include(CTest)

add_library(vw_options INTERFACE)
target_compile_options(vw_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)
target_link_libraries(vw_options INTERFACE Threads::Threads)
if(VW_TEST_HOOKS)
  target_compile_definitions(vw_options INTERFACE VW_TEST_HOOKS)
endif()
# The clang from Homebrew uses its own, newer C++ headers but links the C++ library of macOS. A
# program can then miss functions, for example std::hash<std::string>. Link the matching library.
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  get_filename_component(vw_clang_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(vw_clang_lib "${vw_clang_bin}/../lib/c++" ABSOLUTE)
  if(EXISTS "${vw_clang_lib}/libc++.dylib")
    target_link_options(vw_options INTERFACE "-L${vw_clang_lib}" "-Wl,-rpath,${vw_clang_lib}")
  endif()
endif()
if(VW_SANITIZE STREQUAL "address")
  target_compile_options(vw_options INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(vw_options INTERFACE -fsanitize=address,undefined)
elseif(VW_SANITIZE STREQUAL "thread")
  target_compile_options(vw_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(vw_options INTERFACE -fsanitize=thread)
endif()

if(VW_BUILD_FUZZERS)
  # Every module gets the counters that libFuzzer needs to see new paths. The checks of the C++
  # library and assert() stay on: they notice a wrong position before the memory checker can.
  # Apple's linker cannot read what the "function" check adds to these counters. The debug preset
  # has that check.
  target_compile_options(vw_options INTERFACE -fsanitize=fuzzer-no-link -fno-sanitize=function -UNDEBUG)
  target_compile_definitions(vw_options INTERFACE _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE)
endif()

add_library(vw_extern INTERFACE)
target_include_directories(vw_extern SYSTEM INTERFACE extern)

# vw_module(name dep...) builds src/<name>/*.cpp. A module links only the parts named here, and
# tools/check_rules.py refuses an include of any other part (docs/CODE_RULES.md rule 2).
function(vw_module name)
  file(GLOB sources CONFIGURE_DEPENDS src/${name}/*.cpp)
  if(NOT sources)
    return()
  endif()
  add_library(vw_${name} STATIC ${sources})
  target_include_directories(vw_${name} PUBLIC src)
  target_link_libraries(vw_${name} PUBLIC vw_options)
  foreach(dep ${ARGN})
    if(TARGET vw_${dep})  # a part that has only headers so far has no target
      target_link_libraries(vw_${name} PUBLIC vw_${dep})
    endif()
  endforeach()
endfunction()

vw_module(base)
vw_module(fs base)
vw_module(wal base fs)
vw_module(store base fs)
vw_module(index base)
vw_module(filter base)
vw_module(text base)
vw_module(engine base fs wal store index filter text)
vw_module(service base engine)
target_link_libraries(vw_service PRIVATE vw_extern)  # nlohmann/json
vw_module(server base engine service)
target_link_libraries(vw_server PRIVATE vw_extern)  # cpp-httplib
set(vw_page ${PROJECT_SOURCE_DIR}/src/server/dashboard.html)
set(vw_embed ${PROJECT_SOURCE_DIR}/tools/embed_dashboard.cmake)
set(vw_page_source ${PROJECT_BINARY_DIR}/generated/dashboard_page.cpp)
add_custom_command(OUTPUT ${vw_page_source} DEPENDS ${vw_page} ${vw_embed} VERBATIM
  COMMAND ${CMAKE_COMMAND} -DPAGE=${vw_page} -DOUT=${vw_page_source} -P ${vw_embed})
target_sources(vw_server PRIVATE ${vw_page_source})

file(GLOB vw_cli_sources CONFIGURE_DEPENDS src/cli/*.cpp)
add_executable(vecwell ${vw_cli_sources})
target_link_libraries(vecwell PRIVATE vw_server)

# The shared library for C, and for every language that can call C. It exports only the functions of
# include/vecwell.h. All other names stay inside, so they cannot clash with names of the program.
add_library(vecwell_c SHARED src/capi/capi.cpp)
set_target_properties(vecwell_c PROPERTIES OUTPUT_NAME vecwell)
target_include_directories(vecwell_c PUBLIC include)
target_link_libraries(vecwell_c PRIVATE vw_service)
target_compile_definitions(vecwell_c PRIVATE VW_VERSION="${PROJECT_VERSION}")
if(APPLE)
  target_link_options(vecwell_c PRIVATE "-Wl,-exported_symbol,_vecwell_*")
else()
  target_link_options(vecwell_c PRIVATE "-Wl,--version-script,${PROJECT_SOURCE_DIR}/src/capi/exports.map")
  set_target_properties(vecwell_c PROPERTIES LINK_DEPENDS ${PROJECT_SOURCE_DIR}/src/capi/exports.map)
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
if(VW_BUILD_FUZZERS)
  add_subdirectory(tests/fuzz)
endif()
