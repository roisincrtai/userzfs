cmake_minimum_required(VERSION 3.20)

project(userzfs VERSION 0.1.0 LANGUAGES C CXX)

# Build trees never live inside sources: not in this checkout, and not under
# the src/ folder of a superproject that includes this one as a submodule
# (its build tree is <superproject>/build, see scripts/macos/build.sh).
get_filename_component(_uz_bin "${CMAKE_BINARY_DIR}" REALPATH)
get_filename_component(_uz_dir "${PROJECT_SOURCE_DIR}" REALPATH)
string(FIND "${_uz_bin}/" "${_uz_dir}/" _uz_pos)
if(_uz_pos EQUAL 0)
    message(FATAL_ERROR "build directory ${_uz_bin} is inside the source tree; use <superproject>/build/userzfs or a folder outside the sources (scripts/macos/build.sh does this)")
endif()
while(NOT _uz_dir STREQUAL "/" AND NOT _uz_dir STREQUAL "")
    get_filename_component(_uz_name "${_uz_dir}" NAME)
    get_filename_component(_uz_parent "${_uz_dir}" DIRECTORY)
    if(_uz_name STREQUAL "src" AND (EXISTS "${_uz_parent}/.git" OR EXISTS "${_uz_parent}/.gitmodules"))
        string(FIND "${_uz_bin}/" "${_uz_dir}/" _uz_pos)
        if(_uz_pos EQUAL 0)
            message(FATAL_ERROR "build directory ${_uz_bin} is under ${_uz_dir}; build trees belong in ${_uz_parent}/build")
        endif()
    endif()
    if(_uz_parent STREQUAL _uz_dir)
        break()
    endif()
    set(_uz_dir "${_uz_parent}")
endwhile()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Build products form a ready-to-run tree: <build>/userzfs/{bin,etc,lib}.
# Static helper libraries and test binaries stay outside it.
set(USERZFS_OUTPUT_DIR ${CMAKE_BINARY_DIR}/userzfs CACHE PATH
    "Directory for build products (bin, etc, lib, UserZFS.app)")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${USERZFS_OUTPUT_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${USERZFS_OUTPUT_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/archive)
configure_file(share/etc/userzfs.yaml ${USERZFS_OUTPUT_DIR}/etc/userzfs.yaml COPYONLY)

set(USERZFS_DEFAULT_CONFIG "${CMAKE_INSTALL_PREFIX}/etc/userzfs/userzfs.yaml"
    CACHE STRING "Default path of userzfs.yaml")
option(USERZFS_BUILD_TESTS "Build the test suites" ON)
option(USERZFS_ENABLE_INSTALL "Generate install rules (off: build tree only)" OFF)
if(APPLE)
    option(USERZFS_BUILD_UI "Build the UserZFS macOS app (needs Swift)" ON)
    set(USERZFS_ICON "${PROJECT_SOURCE_DIR}/share/icon/userzfs-icon-10-hexagon-pool.svg"
        CACHE FILEPATH "SVG rendered into the app icon")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra)
endif()

# Sanitizer builds (doc/testing.md): e.g. -DUSERZFS_SANITIZE=address,undefined
# (AddressSanitizer with LeakSanitizer, and UBSan) for the whole tree.
set(USERZFS_SANITIZE "" CACHE STRING "Comma-separated -fsanitize= list for every target (empty: none)")
# libFuzzer targets in src/tests/fuzz (clang); coverage instrumentation for all code.
option(USERZFS_FUZZ "Build the libFuzzer targets (clang only)" OFF)
if(USERZFS_SANITIZE)
    add_compile_options(-fsanitize=${USERZFS_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${USERZFS_SANITIZE})
endif()
if(USERZFS_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "USERZFS_FUZZ needs clang (libFuzzer)")
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link)
endif()

find_package(Threads REQUIRED)

if(USERZFS_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(src/libuserzfs)
add_subdirectory(src/common)
add_subdirectory(src/iscsi-target)
add_subdirectory(src/smbfs)
add_subdirectory(src/nbd-server)
add_subdirectory(src/userzfsd)
add_subdirectory(src/cli)
if(APPLE AND USERZFS_BUILD_UI)
    add_subdirectory(src/ui)
endif()

if(USERZFS_ENABLE_INSTALL)
    install(FILES share/etc/userzfs.yaml DESTINATION etc/userzfs)
endif()

if(USERZFS_BUILD_TESTS)
    add_subdirectory(src/tests)
endif()
