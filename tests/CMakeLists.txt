# Memory Pressure test suite.
add_executable(memory_pressure_tests
  main.cpp
  test_core.cpp
  test_providers.cpp
  test_serialization.cpp
  test_property.cpp
  test_adversarial.cpp
  test_concurrency.cpp
  test_failure.cpp
  test_resilience.cpp
)

target_link_libraries(memory_pressure_tests PRIVATE MemoryPressure::memory_pressure)
target_include_directories(memory_pressure_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(memory_pressure_tests PRIVATE cxx_std_20)

add_test(NAME memory_pressure_tests COMMAND memory_pressure_tests)

if(TARGET memory-pressure)
  add_executable(memory_pressure_cli_tests main.cpp test_cli.cpp)
  target_link_libraries(memory_pressure_cli_tests PRIVATE MemoryPressure::memory_pressure)
  target_include_directories(memory_pressure_cli_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(memory_pressure_cli_tests PRIVATE MP_CLI_PATH="$<TARGET_FILE:memory-pressure>")
  add_dependencies(memory_pressure_cli_tests memory-pressure)
  add_test(NAME memory_pressure_cli_tests COMMAND memory_pressure_cli_tests)
endif()
