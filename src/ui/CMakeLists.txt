# UserZFS — macOS administration app (pure Swift, built with SwiftPM).
#
# Produces <build>/userzfs/UserZFS.app (bundle id com.cetuslab.userzfs.ui)
# with libuserzfsd and libuserzfs in Contents/Frameworks (the app runs its
# daemon by relaunching itself and calling start_userzfs()),
# and, for the product tests, <build>/tests/userzfs-ui-probe.

find_program(SWIFT_EXECUTABLE swift)
if(NOT SWIFT_EXECUTABLE)
    message(STATUS "UserZFS app: swift not found, skipping")
    return()
endif()

set(UI_SCRATCH ${CMAKE_BINARY_DIR}/ui)
set(UI_BIN ${UI_SCRATCH}/release)
set(UI_APP ${USERZFS_OUTPUT_DIR}/UserZFS.app)
file(GLOB_RECURSE UI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Sources/*.swift)

add_custom_command(
    OUTPUT ${UI_APP}/Contents/MacOS/UserZFS ${CMAKE_BINARY_DIR}/tests/userzfs-ui-probe
    COMMAND ${SWIFT_EXECUTABLE} build -c release --package-path ${CMAKE_CURRENT_SOURCE_DIR}
            --scratch-path ${UI_SCRATCH}
    COMMAND ${CMAKE_COMMAND} -DBIN=${UI_BIN} -DAPP=${UI_APP} -DVERSION=${PROJECT_VERSION}
            -DPLIST_IN=${CMAKE_CURRENT_SOURCE_DIR}/Resources/Info.plist.in
            -DTESTS_DIR=${CMAKE_BINARY_DIR}/tests
            -DDAEMONLIB=$<TARGET_SONAME_FILE:userzfsd_runtime> -DLIB=$<TARGET_SONAME_FILE:userzfs>
            -DYAML=${PROJECT_SOURCE_DIR}/share/etc/userzfs.yaml
            -DENTITLEMENTS=${CMAKE_CURRENT_SOURCE_DIR}/Resources/UserZFS.entitlements
            -DICON_SVG=${USERZFS_ICON} -DMAKE_ICNS=${PROJECT_SOURCE_DIR}/share/icon/make-icns.sh
            -P ${CMAKE_CURRENT_SOURCE_DIR}/bundle.cmake
    DEPENDS ${UI_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/Package.swift userzfsd_runtime userzfs
            ${CMAKE_CURRENT_SOURCE_DIR}/Sources/CUserZFSD/include/CUserZFSD.h ${PROJECT_SOURCE_DIR}/src/userzfsd/include/userzfsd.h
            ${PROJECT_SOURCE_DIR}/share/etc/userzfs.yaml ${USERZFS_ICON}
            ${CMAKE_CURRENT_SOURCE_DIR}/Resources/Info.plist.in ${CMAKE_CURRENT_SOURCE_DIR}/bundle.cmake
            ${CMAKE_CURRENT_SOURCE_DIR}/Resources/UserZFS.entitlements
    COMMENT "Building UserZFS.app"
    VERBATIM)
add_custom_target(userzfs_ui ALL DEPENDS ${UI_APP}/Contents/MacOS/UserZFS)

if(USERZFS_BUILD_TESTS)
    add_test(NAME ui-unit
             COMMAND ${SWIFT_EXECUTABLE} test --package-path ${CMAKE_CURRENT_SOURCE_DIR}
                     --scratch-path ${UI_SCRATCH}-test)
    set_tests_properties(ui-unit PROPERTIES TIMEOUT 600)
endif()

if(USERZFS_ENABLE_INSTALL)
    install(DIRECTORY ${UI_APP} DESTINATION Applications USE_SOURCE_PERMISSIONS)
endif()
