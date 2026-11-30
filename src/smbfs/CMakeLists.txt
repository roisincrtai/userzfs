# smbfs — SMB2/3 file server for userzfs filesystems (static library).

add_library(userzfs_smbfs STATIC
    src/smb_service.cpp
)
target_include_directories(userzfs_smbfs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(userzfs_smbfs PROPERTIES POSITION_INDEPENDENT_CODE ON)
