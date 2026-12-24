cmake_minimum_required(VERSION 3.24)
project(ski_cuda_backend VERSION 0.1.0 LANGUAGES CXX CUDA)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SKI_CUDA_ARCHITECTURES "120" CACHE STRING
  "CUDA GPU architectures (for example 120 or 89;120)")
if(NOT CMAKE_CUDA_ARCHITECTURES)
  set(CMAKE_CUDA_ARCHITECTURES "${SKI_CUDA_ARCHITECTURES}")
endif()

find_package(CUDAToolkit REQUIRED)

add_library(ski_cuda_backend SHARED
  src/backend.cpp
)
target_include_directories(ski_cuda_backend PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../common/include
)
target_compile_definitions(ski_cuda_backend PRIVATE
  SKI_CUDA_BACKEND_BUILD=1
)
set_target_properties(ski_cuda_backend PROPERTIES
  PREFIX ""
  OUTPUT_NAME "ski_cuda_backend"
)

if(MSVC)
  target_compile_options(ski_cuda_backend PRIVATE /W4 /EHsc)
else()
  target_compile_options(ski_cuda_backend PRIVATE -Wall -Wextra)
endif()
