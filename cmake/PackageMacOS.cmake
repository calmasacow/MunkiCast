# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Invoked by the package-macos target after all application executables have built.
function(run)
    execute_process(COMMAND ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
endfunction()

set(stage "${BUILD_DIR}/package")
file(REMOVE_RECURSE "${stage}")
run("${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${stage}")
file(RENAME "${stage}/munkicast-ui.app" "${stage}/MunkiCast.app")
set(app "${stage}/MunkiCast.app")
set(executables "${app}/Contents/MacOS")
file(COPY_FILE "${FFMPEG}" "${executables}/ffmpeg")
file(COPY_FILE "${FFPROBE}" "${executables}/ffprobe")
file(CHMOD "${executables}/ffmpeg" "${executables}/ffprobe"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
# Remove build-tree QML paths so Qt uses its bundle-relative plugin and import defaults.
file(REMOVE "${app}/Contents/Resources/qt.conf")
get_filename_component(qt_bin "${MACDEPLOYQT}" DIRECTORY)
get_filename_component(qt_prefix "${qt_bin}" DIRECTORY)
# Source workers render without windows; macdeployqt only selects Cocoa by default.
execute_process(COMMAND "${qt_bin}/qtpaths" --query QT_INSTALL_PLUGINS
    OUTPUT_VARIABLE qt_plugins OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
file(MAKE_DIRECTORY "${app}/Contents/PlugIns/platforms")
file(COPY_FILE "${qt_plugins}/platforms/libqoffscreen.dylib"
    "${app}/Contents/PlugIns/platforms/libqoffscreen.dylib")
# Homebrew splits Qt across formulae; QML plugins can reference sibling frameworks absent
# from the executable's original rpaths. Supply the aggregate Qt prefix during deployment.
execute_process(COMMAND /usr/bin/otool -l "${executables}/munkicast-ui" OUTPUT_VARIABLE load_commands)
if(load_commands MATCHES "minos ([0-9.]+)")
    file(CHMOD "${app}/Contents/Info.plist"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    run(/usr/libexec/PlistBuddy -c "Set :LSMinimumSystemVersion ${CMAKE_MATCH_1}"
        "${app}/Contents/Info.plist")
endif()
if(NOT load_commands MATCHES "path ${qt_prefix}/lib ")
    run(/usr/bin/install_name_tool -add_rpath "${qt_prefix}/lib" "${executables}/munkicast-ui")
endif()
# macdeployqt retains only rpaths used by a dependency. Homebrew links QtCore absolutely;
# resolve it through the aggregate prefix so sibling QML frameworks use that prefix too.
execute_process(COMMAND /usr/bin/otool -L "${executables}/munkicast-ui" OUTPUT_VARIABLE dependencies)
string(REGEX MATCH "/[^ \t\n]+/QtCore.framework/Versions/[^/]+/QtCore" qt_core "${dependencies}")
if(qt_core)
    run(/usr/bin/install_name_tool -change "${qt_core}"
        "@rpath/QtCore.framework/Versions/A/QtCore" "${executables}/munkicast-ui")
endif()
run("${MACDEPLOYQT}" "${app}" "-libpath=${qt_prefix}/lib" "-qmldir=${SOURCE_DIR}/apps/munkicast-ui/qml"
    "-executable=${executables}/munkicast-source" "-executable=${executables}/munkicast-render"
    "-executable=${executables}/munkicast-vst" "-executable=${executables}/ffmpeg"
    "-executable=${executables}/ffprobe" -no-codesign -no-strip)
# Homebrew's WebEngine helper also links sibling Qt formulae absolutely. Deploy its
# dependencies after macdeployqt has copied the nested helper into the framework.
set(webengine "${app}/Contents/Frameworks/QtWebEngineCore.framework/Helpers/QtWebEngineProcess.app/Contents/MacOS/QtWebEngineProcess")
if(EXISTS "${webengine}")
    file(REAL_PATH "${webengine}" webengine)
    run("${MACDEPLOYQT}" "${app}" "-executable=${webengine}" -no-plugins -no-codesign -no-strip)
endif()
find_program(python python3 REQUIRED)
run("${python}" "${SOURCE_DIR}/cmake/check_macos_bundle.py" "${app}")
run(/usr/bin/codesign --force --deep --sign - "${app}")
run(/usr/bin/codesign --verify --deep --strict "${app}")
file(CREATE_LINK /Applications "${stage}/Applications" SYMBOLIC)
file(REMOVE "${BUILD_DIR}/MunkiCast-arm64.dmg")
run(/usr/bin/hdiutil create -volname MunkiCast -srcfolder "${stage}"
    -format UDZO "${BUILD_DIR}/MunkiCast-arm64.dmg")
