# userzfsd — the userzfs daemon.

add_executable(userzfsd
    main.cpp
    config.cpp
    daemon.cpp
    control_server.cpp
    logger.cpp
)
target_compile_definitions(userzfsd PRIVATE USERZFS_DEFAULT_CONFIG="${USERZFS_DEFAULT_CONFIG}")
target_link_libraries(userzfsd PRIVATE userzfs userzfs_common userzfs_iscsi_target userzfs_nbd userzfs_smbfs
                      Threads::Threads)
if(APPLE)
    set_target_properties(userzfsd PROPERTIES INSTALL_RPATH "@executable_path/../lib")
else()
    set_target_properties(userzfsd PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
endif()
if(USERZFS_ENABLE_INSTALL)
    install(TARGETS userzfsd RUNTIME DESTINATION bin)
endif()
