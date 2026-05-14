cmake_minimum_required(VERSION 3.22)
project(gcglue_runtime LANGUAGES CXX)

add_library(gcglue_runtime STATIC
  src/app.cpp
  src/memory.cpp
  src/mmio.cpp
  src/ppc.cpp
  src/runtime.cpp
)
target_include_directories(gcglue_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(gcglue_runtime PUBLIC cxx_std_20)
