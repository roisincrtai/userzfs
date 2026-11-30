# bundle.cmake — assembles UserZFS.app from the SwiftPM build output.
#   -DBIN=<swift build bin dir> -DAPP=<.app path> -DVERSION=<x.y.z>
#   -DPLIST_IN=<Info.plist.in> -DTESTS_DIR=<dir for userzfs-ui-probe>
#   -DDAEMONLIB=<libuserzfsd.N.dylib> -DLIB=<libuserzfs.N.dylib> -DYAML=<userzfs.yaml template>
#   -DICON_SVG=<icon.svg> -DMAKE_ICNS=<share/icon/make-icns.sh>
#
# The app runs its daemon by relaunching itself and calling start_userzfs()
# from libuserzfsd (see DaemonEntry and ManagedDaemon).

file(REMOVE_RECURSE ${APP})
file(MAKE_DIRECTORY ${APP}/Contents/MacOS ${APP}/Contents/Frameworks ${APP}/Contents/Resources)
file(COPY ${BIN}/UserZFS DESTINATION ${APP}/Contents/MacOS)
get_filename_component(LIBNAME ${LIB} NAME)
get_filename_component(DLIBNAME ${DAEMONLIB} NAME)
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${LIB} ${APP}/Contents/Frameworks/${LIBNAME})
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${DAEMONLIB} ${APP}/Contents/Frameworks/${DLIBNAME})
execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${YAML} ${APP}/Contents/Resources/userzfs.yaml)
if(ICON_SVG AND EXISTS ${ICON_SVG})
    execute_process(COMMAND ${MAKE_ICNS} ${ICON_SVG} ${APP}/Contents/Resources/AppIcon.icns RESULT_VARIABLE irc)
    if(NOT irc EQUAL 0)
        message(WARNING "could not render the app icon from ${ICON_SVG}")
    endif()
endif()
set(USERZFS_VERSION ${VERSION})
configure_file(${PLIST_IN} ${APP}/Contents/Info.plist @ONLY)
file(WRITE ${APP}/Contents/PkgInfo "APPL????")

# Ad-hoc signature, nested code first; the app itself with its sandbox entitlements.
foreach(item ${APP}/Contents/Frameworks/${LIBNAME} ${APP}/Contents/Frameworks/${DLIBNAME})
    execute_process(COMMAND codesign --force --sign - ${item} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
    if(NOT rc EQUAL 0)
        message(WARNING "ad-hoc signing of ${item} failed")
    endif()
endforeach()
execute_process(COMMAND codesign --force --sign - --entitlements ${ENTITLEMENTS} ${APP} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
if(NOT rc EQUAL 0)
    message(WARNING "ad-hoc signing of ${APP} failed")
endif()

file(MAKE_DIRECTORY ${TESTS_DIR})
file(COPY ${BIN}/userzfs-ui-probe DESTINATION ${TESTS_DIR})
