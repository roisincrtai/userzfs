# libuserzfs — the ZFS engine as a shared library with a C ABI.
#
# The engine is built as an internal static library (userzfs_engine) that the
# shared library and the unit tests both link; only uzfs_* symbols leave the
# shared library.

find_package(ZLIB REQUIRED)

# zstd decompression (upstream libzstd, BSD; doc/clean-room.md), linked
# statically so the library and the sandboxed app depend on no external
# zstd.  Without it, zstd blocks are refused with UZFS_ENOTSUP.
find_path(ZSTD_INCLUDE_DIR zstd.h PATHS /opt/homebrew/include /usr/local/include)
find_library(ZSTD_STATIC_LIBRARY NAMES libzstd.a PATHS /opt/homebrew/lib /usr/local/lib /usr/lib/aarch64-linux-gnu /usr/lib/x86_64-linux-gnu)

add_library(userzfs_engine STATIC
    src/codec/nvlist.cpp
    src/codec/sha2.cpp
    src/codec/checksum.cpp
    src/codec/compress.cpp
    src/codec/features.cpp
    src/platform/device.cpp
    src/format/blkptr.cpp
    src/format/objtype.cpp
    src/vdev/vdev.cpp
    src/pool/pool_reader.cpp
    src/vdev/label.cpp
    src/vdev/raidz.cpp
    src/pool/uberblock.cpp
    src/dmu/block_reader.cpp
    src/cache/arc.cpp
    src/cache/tunables.cpp
    src/cache/prefetch.cpp
    src/cache/l2arc.cpp
    src/dmu/objset.cpp
    src/zap/zap.cpp
    src/zap/zap_core.cpp
    src/zap/zap_hash.cpp
    src/dsl/pool_view.cpp
    src/dsl/dsl_records.cpp
    src/dsl/writable_pool.cpp
    src/dsl/properties.cpp
    src/dsl/property_writer.cpp
    src/dsl/rename_promote.cpp
    src/dsl/history.cpp
    src/dsl/l2cache.cpp
    src/dsl/writable_fs.cpp
    src/dsl/intent_log.cpp
    src/scan/scrub.cpp
    src/scan/verify.cpp
    src/scan/trim.cpp
    src/scan/events.cpp
    src/scan/background.cpp
    src/scan/selfheal.cpp
    src/dsl/deadlist.cpp
    src/space/space_manager.cpp
    src/pool/pool_writer.cpp
    src/write/object_writer.cpp
    src/write/block_writer.cpp
    src/zap/zap_writer.cpp
    src/zap/zap_verify.cpp
    src/zap/zap_leaf_edit.cpp
    src/zap/zap_fat_edit.cpp
    src/zap/text_prep.cpp
    src/zpl/sa.cpp
    src/zpl/acl.cpp
    src/zpl/filesystem.cpp
    src/zpl/fs_write.cpp
    src/zpl/fs_check.cpp
    src/zpl/objects_ro.cpp
    src/zpl/zil.cpp
)
target_include_directories(userzfs_engine
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Unicode 5.0.0 tables of the ZAP text preparation (S35 §5.2), generated in
# the build tree from third_party/unicode-5.0.0.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(USERZFS_UCD_DIR ${PROJECT_SOURCE_DIR}/third_party/unicode-5.0.0)
set(USERZFS_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_custom_command(
    OUTPUT ${USERZFS_GEN_DIR}/unicode_tables.inc
    COMMAND ${CMAKE_COMMAND} -E make_directory ${USERZFS_GEN_DIR}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/src/zap/gen_unicode_tables.py ${USERZFS_UCD_DIR}
            > ${USERZFS_GEN_DIR}/unicode_tables.inc
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/zap/gen_unicode_tables.py ${USERZFS_UCD_DIR}/UnicodeData.txt
            ${USERZFS_UCD_DIR}/CompositionExclusions.txt
    COMMENT "Generating the Unicode 5.0.0 tables")
target_sources(userzfs_engine PRIVATE ${USERZFS_GEN_DIR}/unicode_tables.inc)
target_include_directories(userzfs_engine PRIVATE ${USERZFS_GEN_DIR})
target_link_libraries(userzfs_engine PUBLIC ZLIB::ZLIB Threads::Threads)
if(ZSTD_INCLUDE_DIR AND ZSTD_STATIC_LIBRARY)
    target_include_directories(userzfs_engine PRIVATE ${ZSTD_INCLUDE_DIR})
    target_link_libraries(userzfs_engine PUBLIC ${ZSTD_STATIC_LIBRARY})
    target_compile_definitions(userzfs_engine PRIVATE USERZFS_HAVE_ZSTD=1)
    message(STATUS "libzstd (static ${ZSTD_STATIC_LIBRARY}): zstd decompression enabled")
else()
    message(STATUS "static libzstd not found: zstd blocks will be refused")
endif()
if(APPLE)
    # authopen with a shared authorization for raw disks (platform/device.cpp)
    target_link_libraries(userzfs_engine PUBLIC "-framework Security")
endif()
set_target_properties(userzfs_engine PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

add_library(userzfs SHARED
    src/api/library.cpp
    src/api/pool_api.cpp
    src/api/props_api.cpp
    src/api/scan_api.cpp
    src/api/fs_api.cpp
    src/api/cache_api.cpp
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
