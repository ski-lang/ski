find_package(Threads REQUIRED)

find_path(OPENBLAS_INCLUDE_DIR NAMES cblas.h
  PATH_SUFFIXES openblas64 openblas x86_64-linux-gnu
                x86_64-linux-gnu/openblas-pthread)
find_library(OPENBLAS_LIBRARY NAMES openblas openblas64)
if(NOT OPENBLAS_INCLUDE_DIR OR NOT OPENBLAS_LIBRARY)
  message(FATAL_ERROR
    "SKI_BUILD_OPENBLAS_PLUGIN is ON but OpenBLAS was not found")
endif()

add_library(ski_openblas_plugin SHARED
  openblas_plugin.cpp)
target_include_directories(ski_openblas_plugin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/../common/include
  ${OPENBLAS_INCLUDE_DIR}
)
target_link_libraries(ski_openblas_plugin PRIVATE
  ${OPENBLAS_LIBRARY} Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ski_openblas_plugin PRIVATE -Wall -Wextra)
endif()

set_target_properties(ski_openblas_plugin PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

message(STATUS "OpenBLAS tensor backend enabled (${OPENBLAS_LIBRARY})")
