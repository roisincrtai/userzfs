# smbfs — SMB2/3 file server for userzfs filesystems (static library).

add_library(userzfs_smbfs STATIC
    src/auth.cpp
    src/crypto.cpp
    src/files.cpp
    src/info.cpp
    src/memory_vfs.cpp
    src/rpc.cpp
    src/security.cpp
    src/server.cpp
    src/smb_service.cpp
    src/transform.cpp
    src/wire.cpp
)
target_include_directories(userzfs_smbfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(userzfs_smbfs PRIVATE Threads::Threads)
set_target_properties(userzfs_smbfs PROPERTIES POSITION_INDEPENDENT_CODE ON)
