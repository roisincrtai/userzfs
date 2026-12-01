# libFuzzer targets (doc/testing.md "Fuzzing").  Configure a separate build
# with clang and -DUSERZFS_FUZZ=ON (usually with -DUSERZFS_SANITIZE=address,undefined);
# run them with src/tests/fuzz/run-fuzz.sh.

set(USERZFS_FUZZ_TARGETS nvlist label uberblock blkptr zap spacemap decompress dnode)
foreach(t ${USERZFS_FUZZ_TARGETS})
    add_executable(fuzz_${t} fuzz_${t}.cpp)
    target_include_directories(fuzz_${t} PRIVATE ${PROJECT_SOURCE_DIR}/src/libuserzfs/src)
    target_link_libraries(fuzz_${t} PRIVATE userzfs_engine)
    target_compile_options(fuzz_${t} PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_${t} PRIVATE -fsanitize=fuzzer)
    set_target_properties(fuzz_${t} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fuzz)
endforeach()

# Corpus seeding from pool images (an ordinary program).
add_executable(fuzz_corpus fuzz_corpus.cpp)
target_include_directories(fuzz_corpus PRIVATE ${PROJECT_SOURCE_DIR}/src/libuserzfs/src)
target_link_libraries(fuzz_corpus PRIVATE userzfs_engine)
set_target_properties(fuzz_corpus PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fuzz)
