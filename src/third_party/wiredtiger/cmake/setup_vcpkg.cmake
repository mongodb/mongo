# Use an existing vcpkg installation or bootstrap one in the source checkout.
# Include this script before the first project() call initializes the toolchain.

if(CMAKE_TOOLCHAIN_FILE)
    # The user has provided their own toolchain. Use as-is.
    message(STATUS "Using toolchain specified by CMAKE_TOOLCHAIN_FILE: "
                   "${CMAKE_TOOLCHAIN_FILE}")
    return()
endif()

# The VCPKG_ROOT environment variable denotes the path to an existing vcpkg
# installation or, if none exists there, the destination for a new one.
set(_vcpkg_root "$ENV{VCPKG_ROOT}")

if("${_vcpkg_root}" STREQUAL "")
    # Fallback destination in case the environment variable is not set.
    set(_vcpkg_root "${CMAKE_CURRENT_SOURCE_DIR}/.vcpkg")
endif()

# Look for an existing vcpkg installation.
set(_toolchain_subpath "scripts/buildsystems/vcpkg.cmake")

if(EXISTS "${_vcpkg_root}/${_toolchain_subpath}")
    set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_root}/${_toolchain_subpath}")
    message(STATUS "Using toolchain from an existing vcpkg installation: "
                   "${CMAKE_TOOLCHAIN_FILE}")
    return()
endif()

# Fetch the vcpkg registry.
find_package(Git REQUIRED)
include(FetchContent)
set(_vcpkg_release "2026.10.16")

# The Git settings depth=1, filter=blob:none, and remote.origin.promisor=true
# keep the initial clone small while letting vcpkg fetch needed files on demand.
FetchContent_Populate(
    vcpkg
    DOWNLOAD_COMMAND
        "${GIT_EXECUTABLE}" clone
        --branch "${_vcpkg_release}"
        --depth 1
        --filter=blob:none
        --origin origin
        -c remote.origin.promisor=true
        https://github.com/microsoft/vcpkg.git
        <SOURCE_DIR>
    SOURCE_DIR "${_vcpkg_root}")

# Bootstrap vcpkg. This script downloads a pre-built binary if available,
# otherwise builds it from source.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    set(_vcpkg_bootstrap "${vcpkg_SOURCE_DIR}/bootstrap-vcpkg.bat")
else()
    set(_vcpkg_bootstrap "${vcpkg_SOURCE_DIR}/bootstrap-vcpkg.sh")
endif()

execute_process(COMMAND "${_vcpkg_bootstrap}" -disableMetrics
                        COMMAND_ERROR_IS_FATAL ANY)

set(CMAKE_TOOLCHAIN_FILE "${vcpkg_SOURCE_DIR}/${_toolchain_subpath}")
message(STATUS "Using toolchain from a newly bootstrapped vcpkg installation: "
               "${CMAKE_TOOLCHAIN_FILE}")
