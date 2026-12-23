# Memory Pressure core library target.
add_library(memory_pressure STATIC
  json.cpp
  core.cpp
  runtime.cpp
  serialize.cpp
  trace.cpp
  providers/windows.cpp
  providers/cuda.cpp
  providers/storage.cpp
  providers/synthetic.cpp
)

add_library(MemoryPressure::memory_pressure ALIAS memory_pressure)

target_include_directories(memory_pressure
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})

target_compile_features(memory_pressure PUBLIC cxx_std_20)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(memory_pressure PUBLIC Threads::Threads)

if(NOT MEMORY_PRESSURE_ENABLE_CUDA)
  target_compile_definitions(memory_pressure PRIVATE MEMORY_PRESSURE_DISABLE_CUDA)
endif()

if(WIN32)
  # PUBLIC so the dependency is exported to downstream consumers of the
  # static library via the installed package config.
  target_link_libraries(memory_pressure PUBLIC psapi)
endif()
