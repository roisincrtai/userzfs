# libuserzfs — the ZFS engine as a shared library with a C ABI.
#
# The engine is built as an internal static library (userzfs_engine) that the
# shared library and the unit tests both link; only uzfs_* symbols leave the
# shared library.

find_package(ZLIB REQUIRED)

add_library(userzfs_engine STATIC
    src/codec/nvlist.cpp
    src/codec/sha2.cpp
    src/codec/checksum.cpp
    src/codec/compress.cpp
    src/codec/features.cpp
    src/platform/device.cpp
)
target_include_directories(userzfs_engine
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(userzfs_engine PUBLIC ZLIB::ZLIB Threads::Threads)
set_target_properties(userzfs_engine PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

add_library(userzfs SHARED
    src/api/library.cpp
)

target_include_directories(userzfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(userzfs PRIVATE USERZFS_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(userzfs PRIVATE userzfs_engine)

set_target_properties(userzfs PROPERTIES
    OUTPUT_NAME userzfs
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

# Export only uzfs_* symbols.
if(APPLE)
    target_link_options(userzfs PRIVATE
        "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/exports/userzfs.exp")
    set_target_properties(userzfs PROPERTIES INSTALL_NAME_DIR "@rpath" BUILD_WITH_INSTALL_NAME_DIR ON)
elseif(UNIX)
    target_link_options(userzfs PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports/userzfs.map")
endif()

if(USERZFS_ENABLE_INSTALL)
    install(TARGETS userzfs LIBRARY DESTINATION lib)
    install(FILES include/userzfs.h DESTINATION include)
endif()
