# bundle.cmake — assembles UserZFS.app from the SwiftPM build output.
#   -DBIN=<swift build bin dir> -DAPP=<.app path> -DVERSION=<x.y.z>
#   -DPLIST_IN=<Info.plist.in> -DTESTS_DIR=<dir for userzfs-ui-probe>
#   -DDAEMON=<userzfsd> -DLIB=<libuserzfs.N.dylib> -DYAML=<userzfs.yaml template>
#
# The app runs its bundled userzfsd as a child process (see ManagedDaemon).

file(REMOVE_RECURSE ${APP})
file(MAKE_DIRECTORY ${APP}/Contents/MacOS ${APP}/Contents/Frameworks ${APP}/Contents/Resources)
file(COPY ${BIN}/UserZFS DESTINATION ${APP}/Contents/MacOS)
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${DAEMON} ${APP}/Contents/MacOS/userzfsd)
get_filename_component(LIBNAME ${LIB} NAME)
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${LIB} ${APP}/Contents/Frameworks/${LIBNAME})
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${YAML} ${APP}/Contents/Resources/userzfs.yaml)
set(USERZFS_VERSION ${VERSION})
configure_file(${PLIST_IN} ${APP}/Contents/Info.plist @ONLY)
file(WRITE ${APP}/Contents/PkgInfo "APPL????")

# Ad-hoc signature, nested code first.
foreach(item ${APP}/Contents/Frameworks/${LIBNAME} ${APP}/Contents/MacOS/userzfsd ${APP})
    execute_process(COMMAND codesign --force --sign - ${item} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
    if(NOT rc EQUAL 0)
        message(WARNING "ad-hoc signing of ${item} failed")
    endif()
endforeach()

file(MAKE_DIRECTORY ${TESTS_DIR})
file(COPY ${BIN}/userzfs-ui-probe DESTINATION ${TESTS_DIR})
