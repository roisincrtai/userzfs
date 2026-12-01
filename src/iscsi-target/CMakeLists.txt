# iSCSI target core for userzfsd (static library).
#
# common/ and target/ are a copy of the Cetus iSCSI target core; service/
# adapts it to the daemon's configuration and status model.

add_library(userzfs_iscsi_target STATIC
    common/iscsi/digest.cpp
    common/iscsi/iscsi_auth.cpp
    common/iscsi/iscsi_logger.cpp
    common/iscsi/iscsi_pdu.cpp
    common/net/tcp_connection.cpp
    common/net/tcp_server.cpp
    common/platform/platform_paths.cpp
    common/scsi/scsi_command.cpp
    target/config/iscsi_config.cpp
    target/config/target_config_manager.cpp
    target/config/target_config_manager_json_stub.cpp
    target/iscsi/iscsi_portal.cpp
    target/iscsi/iscsi_target.cpp
    target/iscsi/iscsi_target_connection.cpp
    target/iscsi/iscsi_target_session.cpp
    target/iscsi/session_context.cpp
    target/lun/lun_manager.cpp
    target/storage/disk_manager.cpp
    target/storage/virtual_disk_store.cpp
    service/iscsi_service.cpp
)

# The copied core is C++17 code; it builds unchanged under the project's C++20.
target_include_directories(userzfs_iscsi_target
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/service
            ${PROJECT_SOURCE_DIR}/src/common
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common
            ${CMAKE_CURRENT_SOURCE_DIR}/target
            ${CMAKE_CURRENT_SOURCE_DIR}/target/iscsi
            ${CMAKE_CURRENT_SOURCE_DIR}/target/config
            ${CMAKE_CURRENT_SOURCE_DIR}/target/lun
            ${CMAKE_CURRENT_SOURCE_DIR}/target/storage)

set_target_properties(userzfs_iscsi_target PROPERTIES POSITION_INDEPENDENT_CODE ON)
find_package(Threads REQUIRED)
target_link_libraries(userzfs_iscsi_target PRIVATE Threads::Threads)

# Warnings in the copied core are tracked separately; keep the build output clean.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(userzfs_iscsi_target PRIVATE
        -Wno-unused-parameter -Wno-unused-function)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(userzfs_iscsi_target PRIVATE
            -Wno-mismatched-tags -Wno-reorder-ctor -Wno-unused-private-field)
    else()
        target_compile_options(userzfs_iscsi_target PRIVATE -Wno-reorder)
    endif()
endif()
