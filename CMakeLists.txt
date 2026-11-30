cmake_minimum_required(VERSION 3.20)

project(userzfs VERSION 0.1.0 LANGUAGES C CXX)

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
    set(USERZFS_ICON "${PROJECT_SOURCE_DIR}/share/icon/userzfs-icon-01-stacked-disks.svg"
        CACHE FILEPATH "SVG rendered into the app icon")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra)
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
