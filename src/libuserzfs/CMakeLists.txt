# libuserzfs — the ZFS engine as a shared library with a C ABI.

add_library(userzfs SHARED
    src/api/library.cpp
)

target_include_directories(userzfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(userzfs PRIVATE USERZFS_VERSION_STRING="${PROJECT_VERSION}")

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
    set_target_properties(userzfs PROPERTIES INSTALL_NAME_DIR "@rpath")
elseif(UNIX)
    target_link_options(userzfs PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports/userzfs.map")
endif()

find_package(Threads REQUIRED)
target_link_libraries(userzfs PRIVATE Threads::Threads)

if(USERZFS_ENABLE_INSTALL)
    install(TARGETS userzfs LIBRARY DESTINATION lib)
    install(FILES include/userzfs.h DESTINATION include)
endif()
