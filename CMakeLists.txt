cmake_minimum_required(VERSION 3.24)
project(matching_engine VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(SIM_SANITIZER "" CACHE STRING "Sanitizer: address, undefined, or thread")
option(SIM_BUILD_INTEGRATION "Build project 1 and project 2 adapters" OFF)
option(SIM_BUILD_TESTING "Build project 3 tests" ON)
find_package(Threads REQUIRED)
enable_testing()

function(sim_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
  if(SIM_SANITIZER)
    if(NOT SIM_SANITIZER MATCHES "^(address|undefined|thread)$")
      message(FATAL_ERROR "Unsupported SIM_SANITIZER=${SIM_SANITIZER}")
    endif()
    target_compile_options(${target} PRIVATE -fsanitize=${SIM_SANITIZER} -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=${SIM_SANITIZER} -fno-omit-frame-pointer)
  endif()
endfunction()

add_library(sim_core STATIC
  src/event_source.cpp
  src/full_book.cpp
  src/ledger.cpp
  src/quote_replay.cpp
  src/shm_journal.cpp
  src/snapshot.cpp
  src/strategy.cpp
  src/trace.cpp
)
target_include_directories(sim_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(sim_core PUBLIC Threads::Threads)
sim_warnings(sim_core)

add_executable(sim_benchmark apps/benchmark.cpp)
target_link_libraries(sim_benchmark PRIVATE sim_core)
sim_warnings(sim_benchmark)

add_executable(shm_export apps/shm_export.cpp)
target_link_libraries(shm_export PRIVATE sim_core)
sim_warnings(shm_export)

add_executable(sim_replay apps/replay.cpp)
target_link_libraries(sim_replay PRIVATE sim_core)
sim_warnings(sim_replay)

if(SIM_BUILD_TESTING)
  function(sim_test name source)
    add_executable(${name} "${source}")
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_link_libraries(${name} PRIVATE ${ARGN})
    sim_warnings(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
  endfunction()

  sim_test(full_book_tests tests/full_book_tests.cpp sim_core)
  sim_test(event_source_tests tests/event_source_tests.cpp sim_core)
  sim_test(ledger_tests tests/ledger_tests.cpp sim_core)
  sim_test(quote_replay_tests tests/quote_replay_tests.cpp sim_core)
  sim_test(trace_tests tests/trace_tests.cpp sim_core)
  sim_test(snapshot_tests tests/snapshot_tests.cpp sim_core)
  sim_test(strategy_tests tests/strategy_tests.cpp sim_core)
  add_test(NAME benchmark_smoke COMMAND sim_benchmark --commands 10000 --rounds 2)
  sim_test(random_model_tests tests/random_model_tests.cpp sim_core)
  set_tests_properties(random_model_tests PROPERTIES TIMEOUT 600 LABELS "full")
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME analysis_tests COMMAND "${Python3_EXECUTABLE}" -m unittest test_analyze.py)
  set_tests_properties(analysis_tests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/analysis")
endif()
