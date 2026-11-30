# Native NVENC encoder process (see nvenc_encoder.cpp).
#
# scripts/build-native.ps1 is the supported path (MinGW g++ or MSVC, and it
# fetches nvEncodeAPI.h if needed). This file is for people who prefer CMake:
#
#   cmake -B build-native -S src/native/encoder
#   cmake --build build-native --config Release
#
# Requires the NVENC API header `nvEncodeAPI.h`. It ships with the NVIDIA
# driver's NVEnc SDK and the CUDA toolkit, and FFmpeg redistributes it at
# github.com/FFmpeg/nv-codec-headers. Point NVENC_INCLUDE_DIR at the directory
# holding it (e.g. .tools/nvenc after scripts/build-native.ps1 has run).
cmake_minimum_required(VERSION 3.20)
project(lumen_nvenc_encoder CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
  message(FATAL_ERROR "nvenc_encoder.cpp is a Windows target (DXGI capture + NVENC).")
endif()

find_path(NVENC_INCLUDE_DIR nvEncodeAPI.h
  HINTS
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../.tools/nvenc"
    "$ENV{NVENC_INCLUDE_DIR}"
    "C:/Program Files/NVIDIA Corporation/NVEnc/include"
    "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA"
  PATH_SUFFIXES include)
if(NOT NVENC_INCLUDE_DIR)
  message(FATAL_ERROR
    "nvEncodeAPI.h not found. Run scripts/build-native.ps1 once (it downloads the header "
    "into .tools/nvenc), or set NVENC_INCLUDE_DIR yourself.")
endif()

add_executable(nvenc_encoder nvenc_encoder.cpp)
target_include_directories(nvenc_encoder PRIVATE ${NVENC_INCLUDE_DIR})

if(MSVC)
  target_compile_options(nvenc_encoder PRIVATE /O2 /EHsc)
else()
  # MinGW: the NVENC header is plain C, and the D3D11/DXGI import libraries
  # ship with the toolchain.
  target_compile_options(nvenc_encoder PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
endif()

target_link_libraries(nvenc_encoder PRIVATE d3d11 dxgi dxguid ole32 uuid)

set_target_properties(nvenc_encoder PROPERTIES
  OUTPUT_NAME "nvenc_encoder"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out")
