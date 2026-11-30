# bundle.cmake — assembles UserZFS.app from the SwiftPM build output.
#   -DBIN=<swift build bin dir> -DAPP=<.app path> -DVERSION=<x.y.z>
#   -DPLIST_IN=<Info.plist.in> -DTESTS_DIR=<dir for userzfs-ui-probe>

file(REMOVE_RECURSE ${APP})
file(MAKE_DIRECTORY ${APP}/Contents/MacOS ${APP}/Contents/Resources)
file(COPY ${BIN}/UserZFS DESTINATION ${APP}/Contents/MacOS)
set(USERZFS_VERSION ${VERSION})
configure_file(${PLIST_IN} ${APP}/Contents/Info.plist @ONLY)
file(WRITE ${APP}/Contents/PkgInfo "APPL????")
execute_process(COMMAND codesign --force --sign - ${APP} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
if(NOT rc EQUAL 0)
    message(WARNING "ad-hoc signing of ${APP} failed")
endif()
file(MAKE_DIRECTORY ${TESTS_DIR})
file(COPY ${BIN}/userzfs-ui-probe DESTINATION ${TESTS_DIR})
