# ==============================================================================
# Build-context roots (Phase 3A). Immutable for child manifests; set before any
# first-party add_subdirectory. ALCEDO_INCLUDE_ROOT is the stable public header
# root used by def_library (never a directory-relative "include").
# ==============================================================================
set(ALCEDO_SRC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(ALCEDO_INCLUDE_ROOT "${ALCEDO_SRC_ROOT}/include")
set(ALCEDO_BINARY_ROOT "${CMAKE_CURRENT_BINARY_DIR}")

# Deploy the personal Windows Release to the configured application directory.
set(ALCEDO_MAIN_RUNTIME_DIR "${ALCEDO_BINARY_ROOT}")
if(WIN32 AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set(ALCEDO_WINDOWS_RELEASE_RUNTIME_DIR "" CACHE PATH
        "Personal Windows Release application directory (defaults to build/release/dev)")
    if(ALCEDO_WINDOWS_RELEASE_RUNTIME_DIR STREQUAL "")
        set(ALCEDO_MAIN_RUNTIME_DIR "${CMAKE_BINARY_DIR}/dev")
    else()
        cmake_path(IS_ABSOLUTE ALCEDO_WINDOWS_RELEASE_RUNTIME_DIR _runtime_dir_is_absolute)
        if(NOT _runtime_dir_is_absolute)
            message(FATAL_ERROR "ALCEDO_WINDOWS_RELEASE_RUNTIME_DIR must be an absolute path.")
        endif()
        set(ALCEDO_MAIN_RUNTIME_DIR "${ALCEDO_WINDOWS_RELEASE_RUNTIME_DIR}")
    endif()
endif()

include("${ALCEDO_SRC_ROOT}/cmake/AlcedoTargetHelpers.cmake")

# ==============================================================================
# 1. Utilities
# ==============================================================================

set(ALCEDO_OPENCV_CORE_DEPS
    opencv_core
)
set(ALCEDO_OPENCV_IMAGE_DEPS
    opencv_core
    opencv_imgproc
    opencv_imgcodecs
)

# ==============================================================================
# Phase 3D composition roots — domain manifests
# ==============================================================================
add_subdirectory(concurrency)
add_subdirectory(utils)
add_subdirectory(color)
add_subdirectory(nn)

add_subdirectory(vulkan)

# ==============================================================================
add_subdirectory(image)
add_subdirectory(decoders)
add_subdirectory(edit)

add_subdirectory(sleeve)
add_subdirectory(storage)

add_subdirectory(io)



add_subdirectory(sidecar_client)
add_subdirectory(app)

add_subdirectory(automation)
add_subdirectory(ui)
add_subdirectory(tools)
