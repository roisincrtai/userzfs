# userzfsd — the daemon.
#
#   libuserzfsd  shared library with the daemon runtime: start_userzfs()
#   userzfsd     command-line options around start_userzfs() (main.cpp)

add_library(userzfsd_runtime SHARED
    start_userzfs.cpp
    config.cpp
    daemon.cpp
    pools.cpp
    pools_scan.cpp
    pools_props.cpp
    pools_fs.cpp
    zfs_vfs.cpp
    cache_cmds.cpp
    control_server.cpp
    logger.cpp
)
target_include_directories(userzfsd_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(userzfsd_runtime PRIVATE USERZFS_DEFAULT_CONFIG="${USERZFS_DEFAULT_CONFIG}")
target_link_libraries(userzfsd_runtime PRIVATE userzfs userzfs_common userzfs_bonjour userzfs_iscsi_target userzfs_nbd
                      userzfs_smbfs Threads::Threads)
set_target_properties(userzfsd_runtime PROPERTIES
    OUTPUT_NAME userzfsd
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
if(APPLE)
    target_link_options(userzfsd_runtime PRIVATE
        "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/exports/userzfsd.exp")
    set_target_properties(userzfsd_runtime PROPERTIES
        INSTALL_NAME_DIR "@rpath" BUILD_WITH_INSTALL_NAME_DIR ON
        BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path")
elseif(UNIX)
    target_link_options(userzfsd_runtime PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports/userzfsd.map")
    set_target_properties(userzfsd_runtime PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()

add_executable(userzfsd main.cpp)
target_link_libraries(userzfsd PRIVATE userzfsd_runtime)
# Relative run paths work in the build tree and an install (bin/../lib).
if(APPLE)
    set_target_properties(userzfsd PROPERTIES
        BUILD_RPATH "@executable_path/../lib" INSTALL_RPATH "@executable_path/../lib")
else()
    set_target_properties(userzfsd PROPERTIES BUILD_RPATH "$ORIGIN/../lib" INSTALL_RPATH "$ORIGIN/../lib")
endif()

if(USERZFS_ENABLE_INSTALL)
    install(TARGETS userzfsd RUNTIME DESTINATION bin)
    install(TARGETS userzfsd_runtime LIBRARY DESTINATION lib)
    install(FILES include/userzfsd.h DESTINATION include)
endif()
