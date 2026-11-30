# Code shared by userzfsd and userzfs_cli: YAML subset reader, JSON, control protocol.

add_library(userzfs_common STATIC
    yaml.cpp
    json.cpp
    control_protocol.cpp
    paths.cpp
)
target_include_directories(userzfs_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
