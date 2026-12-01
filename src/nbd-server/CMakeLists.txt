# nbd-server — NBD server for userzfs volumes (static library linked into userzfsd).

add_library(userzfs_nbd STATIC
    src/backend.cpp
    src/nbd_service.cpp
)
target_include_directories(userzfs_nbd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src/common)
target_link_libraries(userzfs_nbd PRIVATE Threads::Threads)
set_target_properties(userzfs_nbd PROPERTIES POSITION_INDEPENDENT_CODE ON)
