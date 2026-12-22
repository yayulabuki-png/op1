cmake_minimum_required(VERSION 3.18)
project(FmvstPiano CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Rebuild the compact ZIP from text-only Base64 chunks and extract the model.
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
set(FMVST_GENERATED_DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-data")
set(FMVST_DATA_ARCHIVE "${CMAKE_CURRENT_BINARY_DIR}/PianoData.zip")
file(MAKE_DIRECTORY "${FMVST_GENERATED_DATA_DIR}")
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/restore_piano_data.py"
          "${CMAKE_CURRENT_SOURCE_DIR}/src/data/encoded" "${FMVST_DATA_ARCHIVE}"
  RESULT_VARIABLE FMVST_RESTORE_RESULT
)
if(NOT FMVST_RESTORE_RESULT EQUAL 0)
  message(FATAL_ERROR "Failed to restore the piano measurement data")
endif()
file(ARCHIVE_EXTRACT INPUT "${FMVST_DATA_ARCHIVE}" DESTINATION "${FMVST_GENERATED_DATA_DIR}")

add_executable(piano_demo demo.cpp)
target_include_directories(piano_demo PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  "${FMVST_GENERATED_DATA_DIR}"
)

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR NOT CMAKE_BUILD_TYPE)
  if(MSVC)
    target_compile_options(piano_demo PRIVATE /O2 /fp:fast)
  else()
    target_compile_options(piano_demo PRIVATE -O3 -ffast-math)
  endif()
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(piano_engine_tests tests/engine_smoke.cpp)
  target_include_directories(piano_engine_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    "${FMVST_GENERATED_DATA_DIR}"
  )
  add_test(NAME piano_engine_smoke COMMAND piano_engine_tests)
  add_test(NAME piano_data_restore_smoke
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_restore_piano_data.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/restore_piano_data.py")
endif()
