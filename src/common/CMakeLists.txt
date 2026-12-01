# Code shared by userzfsd and userzfs_cli: YAML subset reader, JSON, control protocol.

add_library(userzfs_common STATIC
    yaml.cpp
    json.cpp
    control_protocol.cpp
    paths.cpp
)
target_include_directories(userzfs_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Bonjour / DNS-SD advertisement (system dns_sd on macOS, Avahi's dns_sd
# compatibility library on Linux when installed).
add_library(userzfs_bonjour STATIC bonjour.cpp)
target_include_directories(userzfs_bonjour PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Threads REQUIRED)
target_link_libraries(userzfs_bonjour PUBLIC Threads::Threads)
if(APPLE)
    target_compile_definitions(userzfs_bonjour PRIVATE USERZFS_HAVE_DNSSD=1)
else()
    find_path(DNSSD_INCLUDE_DIR dns_sd.h PATH_SUFFIXES avahi-compat-libdns_sd)
    find_library(DNSSD_LIBRARY dns_sd)
    if(DNSSD_INCLUDE_DIR AND DNSSD_LIBRARY)
        target_compile_definitions(userzfs_bonjour PRIVATE USERZFS_HAVE_DNSSD=1)
        target_include_directories(userzfs_bonjour PRIVATE ${DNSSD_INCLUDE_DIR})
        target_link_libraries(userzfs_bonjour PUBLIC ${DNSSD_LIBRARY})
    endif()
endif()
