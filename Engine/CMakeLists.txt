cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(SottoEngine LANGUAGES C CXX)
endif()

if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Sotto's server supports macOS and Linux.")
endif()

# Keep the speech engine's ggml independent from the text helper's version.
option(SOTTO_CUDA "Use CUDA for Linux inference" OFF)
option(SOTTO_VULKAN "Use Vulkan for Linux inference" OFF)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_GGML_BACKEND_DL OFF CACHE BOOL "" FORCE)
set(TRANSCRIBE_USE_OPENMP OFF CACHE BOOL "" FORCE)
if(APPLE)
    set(TRANSCRIBE_METAL ON CACHE BOOL "" FORCE)
    set(TRANSCRIBE_VULKAN OFF CACHE BOOL "" FORCE)
    set(TRANSCRIBE_CUDA OFF CACHE BOOL "" FORCE)
    set(TRANSCRIBE_USE_SYSTEM_BLAS ON CACHE BOOL "" FORCE)
    set(GGML_METAL_EMBED_LIBRARY ON CACHE BOOL "" FORCE)
else()
    set(TRANSCRIBE_METAL OFF CACHE BOOL "" FORCE)
    set(TRANSCRIBE_VULKAN ${SOTTO_VULKAN} CACHE BOOL "" FORCE)
    set(TRANSCRIBE_CUDA ${SOTTO_CUDA} CACHE BOOL "" FORCE)
    set(TRANSCRIBE_USE_SYSTEM_BLAS OFF CACHE BOOL "" FORCE)
    # Build only the Vulkan tensor types used by Parakeet, Whisper, and Silero VAD.
    set(GGML_VULKAN_SHADER_TYPES "f32,f16,q8_0,q5_0" CACHE STRING "" FORCE)
    set(GGML_VULKAN_MUL_MAT_ID OFF CACHE BOOL "" FORCE)
endif()
find_package(Threads REQUIRED)

set(TRANSCRIBE_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../vendor/transcribe.cpp")
if(NOT EXISTS "${TRANSCRIBE_SOURCE}/include/transcribe.h")
    message(FATAL_ERROR "Run git submodule update --init --recursive first.")
endif()
set(WHISPER_EXAMPLES "${CMAKE_CURRENT_SOURCE_DIR}/../vendor/whisper.cpp/examples")
if(NOT EXISTS "${WHISPER_EXAMPLES}/json.hpp")
    message(FATAL_ERROR "Run git submodule update --init --recursive first.")
endif()
add_subdirectory("${TRANSCRIBE_SOURCE}" "${CMAKE_CURRENT_BINARY_DIR}/transcribe")
# transcribe.cpp's src/CMakeLists.txt references CMAKE_SOURCE_DIR/include, which
# points to Sotto's root when embedded via add_subdirectory.
target_include_directories(transcribe PUBLIC "${TRANSCRIBE_SOURCE}/include")

add_executable(sotto-engine worker.cpp)
target_compile_features(sotto-engine PRIVATE cxx_std_17)
target_compile_options(sotto-engine PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(sotto-engine SYSTEM PRIVATE
    "${TRANSCRIBE_SOURCE}/examples/common"
    "${WHISPER_EXAMPLES}")
target_link_libraries(sotto-engine PRIVATE transcribe Threads::Threads)
set_target_properties(sotto-engine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Engine")
