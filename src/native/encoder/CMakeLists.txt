# Native NVENC encoder process (see nvenc_encoder.cpp).
#
# Requires the NVENC App SDK header `nvenc.h`, which ships with the
# NVIDIA driver and the CUDA toolkit on Windows. The encoder uses only
# the driver-provided NVENC API (no CUDA runtime linkage), so the
# link line stays small.
#
# Build (Visual Studio 2022 developer prompt):
#   cmake -B build-native -S src/native/encoder
#   cmake --build build-native --config Release
# The resulting nvenc_encoder.exe goes next to vendor/ffmpeg/ffmpeg.exe;
# the Node control layer (src/media/native-encoder.ts) discovers it there
# and uses it instead of spawning ffmpeg, hot-applying bitrate and
# geometry changes without a process restart.
cmake_minimum_required(VERSION 3.20)
project(lumen_nvenc_encoder CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
  message(FATAL_ERROR "nvenc_encoder.cpp is a Windows target (DXGI capture + NVENC App SDK).")
endif()

# nvenc.h: include the CUDA toolkit's include dir if the driver's copy
# is not on the default search path. Common locations:
#   %ProgramFiles%\NVIDIA Corporation\NVEnc
#   %ProgramFiles%\NVIDIA GPU Computing Toolkit\CUDA\v*\include
find_path(NVENC_INCLUDE_DIR nvenc.h
  HINTS
    "C:/Program Files/NVIDIA Corporation/NVEnc"
    "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA"
  PATH_SUFFIXES include)
if(NOT NVENC_INCLUDE_DIR)
  message(FATAL_ERROR "nvenc.h not found. Install the NVIDIA driver / CUDA toolkit, or set NVENC_INCLUDE_DIR.")
endif()

add_executable(nvenc_encoder nvenc_encoder.cpp)
target_include_directories(nvenc_encoder PRIVATE ${NVENC_INCLUDE_DIR})
target_compile_definitions(nvenc_encoder PRIVATE UNICODE _UNICODE)

target_link_libraries(nvenc_encoder PRIVATE
  d3d11 dxgi dwmapi user32)

set_target_properties(nvenc_encoder PROPERTIES
  OUTPUT_NAME "nvenc_encoder"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out")
