cmake_minimum_required(VERSION 3.20)

project(userzfs VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

set(USERZFS_DEFAULT_CONFIG "${CMAKE_INSTALL_PREFIX}/etc/userzfs/userzfs.yaml"
    CACHE STRING "Default path of userzfs.yaml")
option(USERZFS_BUILD_TESTS "Build the test suites" ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra)
endif()

find_package(Threads REQUIRED)

add_subdirectory(libuserzfs)
add_subdirectory(common)
add_subdirectory(iscsi-target)
add_subdirectory(smbfs)
add_subdirectory(userzfsd)
add_subdirectory(cli)

install(FILES share/etc/userzfs.yaml DESTINATION etc/userzfs)

if(USERZFS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
