# Standalone build of the shipping OCCT importer for benchmarking (Linux or macOS).
cmake_minimum_required(VERSION 3.25)
project(LookSTEPOCCTBench LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
find_package(OpenCASCADE REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/occt_importer.cpp
  COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/make_occt_bench.py
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/make_occt_bench.py
          ${CMAKE_CURRENT_SOURCE_DIR}/../../Sources/StepImportBridge/StepMeshImporter.mm)
add_executable(occt_bench occt_bench.cpp occt_importer.cpp)
target_include_directories(occt_bench PRIVATE ${OpenCASCADE_INCLUDE_DIR})
target_link_libraries(occt_bench PRIVATE TKDESTEP TKXCAF TKMesh TKBRep TKTopAlgo TKG3d TKMath TKernel TKLCAF TKCAF TKXSBase TKDE TKShHealing TKVCAF TKService TKV3d)
set_target_properties(occt_bench PROPERTIES BUILD_RPATH "${OpenCASCADE_LIBRARY_DIR}")
