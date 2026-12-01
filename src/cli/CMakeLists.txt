# userzfs_cli — administration client (zpool/zfs syntax) for userzfsd.

add_executable(userzfs_cli main.cpp zfs_format.cpp cache_cli.cpp)
target_compile_definitions(userzfs_cli PRIVATE USERZFS_DEFAULT_CONFIG="${USERZFS_DEFAULT_CONFIG}")
target_link_libraries(userzfs_cli PRIVATE userzfs_common)
if(USERZFS_ENABLE_INSTALL)
    install(TARGETS userzfs_cli RUNTIME DESTINATION bin)
endif()
