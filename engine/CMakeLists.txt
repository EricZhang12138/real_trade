cmake_minimum_required(VERSION 3.16)
project(tp_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra)

# Core simulator library (Milestone 1).
add_library(tp_core
  src/book.cpp
  src/log.cpp
  src/match_core.cpp
  src/engine.cpp
  src/l1_engine.cpp
  src/l2_match.cpp
  src/l2a_engine.cpp
  src/l2a_launch.cpp
  src/l2b_engine.cpp
  src/config.cpp
)
target_include_directories(tp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# The L2 engine and gateway start threads.
find_package(Threads REQUIRED)
target_link_libraries(tp_core PUBLIC Threads::Threads)
# The kit links tp_core into a shared nanobind module; Linux needs -fPIC for
# that (macOS Mach-O is PIC by default, so this is a no-op there).
set_target_properties(tp_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Apps and tests only when building the engine standalone — when the kit pulls
# this in via add_subdirectory(), only tp_core is needed.
if(PROJECT_IS_TOP_LEVEL)
  # CLI: run one seeded match, optionally dump the canonical log.
  add_executable(run_match apps/run_match.cpp)
  target_link_libraries(run_match PRIVATE tp_core)

  # L2a microbenches: timestamp source (overhead/resolution/cross-core skew)
  # and shm SPSC ring (two-process loopback latency/throughput).
  add_executable(bench_clock apps/bench_clock.cpp)
  target_link_libraries(bench_clock PRIVATE tp_core Threads::Threads)
  add_executable(bench_ring apps/bench_ring.cpp)
  target_link_libraries(bench_ring PRIVATE tp_core)

  # L2a acceptance harness: quoter + two snipers race on pinned cores.
  add_executable(l2a_race apps/l2a_race.cpp)
  target_link_libraries(l2a_race PRIVATE tp_core)

  # Bots as programs of their own (docs/l2a-fence-design.md): the race's three
  # bots, an example of what a player hands in, and the probe the fence tests
  # run as a hostile bot. Inside the fence a bot sees no file but itself, so on
  # Linux they carry everything they need (static). A sanitizer build cannot
  # be linked that way; there the fence tests are not judged.
  add_executable(l2a_race_bot apps/l2a_race_bot.cpp)
  # The example is what a player hands in: a file with `class Bot`, built with our main.
  add_executable(l2a_example_bot apps/l2a_bot_main.cpp)
  target_compile_definitions(l2a_example_bot PRIVATE
    TP_BOT_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/examples/l2a_example_bot.cpp")
  add_executable(l2a_fence_probe apps/l2a_fence_probe.cpp)
  set(TP_BOT_PROGRAMS l2a_race_bot l2a_example_bot l2a_fence_probe)
  set(TP_BOTS_STATIC OFF)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT "${CMAKE_CXX_FLAGS}" MATCHES "-fsanitize")
    set(TP_BOTS_STATIC ON)
  endif()
  foreach(bot ${TP_BOT_PROGRAMS})
    target_link_libraries(${bot} PRIVATE tp_core Threads::Threads)
    if(TP_BOTS_STATIC)
      target_link_options(${bot} PRIVATE -static)
    endif()
  endforeach()
  add_dependencies(l2a_race l2a_race_bot)

  # One match of the L2a league: house bots inside, players' bots as fenced programs.
  add_executable(l2a_match apps/l2a_match.cpp)
  target_link_libraries(l2a_match PRIVATE tp_core Threads::Threads)

  # L2b acceptance harness: serve (engine+gateway) / client (remote sniper).
  add_executable(l2b_race apps/l2b_race.cpp)
  target_link_libraries(l2b_race PRIVATE tp_core Threads::Threads)

  # A whole L2 market: the house bots join as programs, plus one example player.
  add_executable(l2_market apps/l2_market.cpp)
  target_link_libraries(l2_market PRIVATE tp_core Threads::Threads)

  # Tests (zero-dependency harness in tests/tp_test.hpp).
  enable_testing()
  add_executable(tp_tests
    tests/test_main.cpp
    tests/test_rng.cpp
    tests/test_book.cpp
    tests/test_market.cpp
    tests/test_engine.cpp
    tests/test_determinism.cpp
    tests/test_l1.cpp
    tests/test_clock.cpp
    tests/test_ring.cpp
    tests/test_l2a.cpp
    tests/test_l2a_hostile.cpp
    tests/test_l2a_fence.cpp
    tests/test_l2b.cpp
    tests/test_l2_house.cpp
    tests/test_fuzz.cpp
    tests/test_hidden_price.cpp
    tests/test_data_level.cpp
    tests/test_order_numbers.cpp
  )
  target_include_directories(tp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_libraries(tp_tests PRIVATE tp_core Threads::Threads)
  target_compile_definitions(tp_tests PRIVATE TP_BUILD_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  if(TP_BOTS_STATIC)
    target_compile_definitions(tp_tests PRIVATE TP_BOTS_STATIC=1)
  endif()
  if("${CMAKE_CXX_FLAGS}" MATCHES "-fsanitize")
    target_compile_definitions(tp_tests PRIVATE TP_SANITIZED=1)
  endif()
  add_dependencies(tp_tests ${TP_BOT_PROGRAMS})
  add_test(NAME tp_tests COMMAND tp_tests)

  # Compiling what a player hands in, and a league match from start to end
  # (tools/l2a_host.py). Needs only Python's standard library.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME l2a_host COMMAND ${CMAKE_COMMAND} -E env TP_L2A_BUILD=${CMAKE_CURRENT_BINARY_DIR}
             ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_l2a_host.py)
    # One engine program at a time: they share ports (and a busy machine cannot keep real time).
    set_tests_properties(tp_tests l2a_host PROPERTIES RUN_SERIAL TRUE)
  endif()
endif()
