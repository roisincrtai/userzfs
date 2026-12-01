# Test suites. Run with: ctest --test-dir <build> --output-on-failure
#
#   unit     C++ unit tests of each component (tests/unit)
#   product  end-to-end tests that run the built userzfsd and userzfs_cli
#            the way an administrator would (tests/product)

add_executable(userzfs_unit_tests
    unit/test_main.cpp
    unit/test_yaml_json.cpp
    unit/test_components.cpp
    unit/test_codec_nvlist.cpp
    unit/test_codec_checksum.cpp
    unit/test_codec_compress.cpp
    unit/test_codec_features.cpp
    unit/test_platform_device.cpp
    unit/golden.cpp
    unit/test_pool_read.cpp
    unit/test_dmu_read.cpp
    unit/test_zap.cpp
    unit/test_golden_import.cpp
    unit/test_space_write.cpp
    unit/test_space_features.cpp
    unit/test_object_write.cpp
    unit/test_zap_write.cpp
    unit/test_pool_write.cpp
    unit/test_dsl_write.cpp
    unit/test_crash.cpp
    unit/test_snapshot.cpp
    unit/test_properties.cpp
    unit/test_scrub.cpp
    unit/test_history.cpp
    unit/test_smb_crypto.cpp
    unit/test_smb_proto.cpp
    unit/test_rename_promote.cpp
    unit/test_zpl.cpp
    unit/test_zpl_golden.cpp
    unit/test_cache.cpp
    unit/test_corruption.cpp
    ${PROJECT_SOURCE_DIR}/src/userzfsd/config.cpp
)
target_include_directories(userzfs_unit_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/userzfsd
    ${PROJECT_SOURCE_DIR}/src/iscsi-target/common)
target_compile_definitions(userzfs_unit_tests PRIVATE USERZFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(userzfs_unit_tests PRIVATE
    userzfs userzfs_engine userzfs_common userzfs_iscsi_target userzfs_nbd userzfs_smbfs Threads::Threads)

set_target_properties(userzfs_unit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)

add_test(NAME unit COMMAND userzfs_unit_tests)

# NBD client used by the product suite.
add_executable(nbd_probe tools/nbd_probe.cpp)
target_include_directories(nbd_probe PRIVATE ${PROJECT_SOURCE_DIR}/src/nbd-server/include)
set_target_properties(nbd_probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)

# Raw-disk exerciser for the device layer; run only inside a test VM (macvm).
add_executable(rawdisk_exercise tools/rawdisk_exercise.cpp)
target_include_directories(rawdisk_exercise PRIVATE ${PROJECT_SOURCE_DIR}/src/libuserzfs/src)
target_link_libraries(rawdisk_exercise PRIVATE userzfs_engine)
set_target_properties(rawdisk_exercise PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)

# Golden pool images as sparse files, for product tests.
find_package(ZLIB REQUIRED)
add_executable(golden_unpack tools/golden_unpack.cpp)
target_link_libraries(golden_unpack PRIVATE ZLIB::ZLIB)
set_target_properties(golden_unpack PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)

find_program(BASH_EXECUTABLE bash REQUIRED)
add_test(NAME product
         COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/product/run.sh
                 $<TARGET_FILE:userzfsd> $<TARGET_FILE:userzfs_cli>)
set_tests_properties(product PROPERTIES TIMEOUT 300
    ENVIRONMENT "NBD_PROBE=$<TARGET_FILE:nbd_probe>;UI_PROBE=${CMAKE_BINARY_DIR}/tests/userzfs-ui-probe;GOLDEN_UNPACK=$<TARGET_FILE:golden_unpack>;GOLDEN_POOLS=${PROJECT_SOURCE_DIR}/testdata/golden/pools")

# mkpool: pools written by libuserzfs, for the native-ZFS check (tests/golden/check-written.sh).
add_executable(mkpool tools/mkpool.cpp tools/mkpool_fs.cpp)
target_include_directories(mkpool PRIVATE ${PROJECT_SOURCE_DIR}/src/libuserzfs/src)
target_link_libraries(mkpool PRIVATE userzfs_engine)
set_target_properties(mkpool PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)

# libFuzzer targets (-DUSERZFS_FUZZ=ON, clang only).
if(USERZFS_FUZZ)
    add_subdirectory(fuzz)
endif()

# arc_bench: volume read throughput with and without the ARC (cache/).
add_executable(arc_bench tools/arc_bench.cpp)
target_include_directories(arc_bench PRIVATE ${PROJECT_SOURCE_DIR}/src/libuserzfs/src)
target_link_libraries(arc_bench PRIVATE userzfs_engine)
set_target_properties(arc_bench PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
