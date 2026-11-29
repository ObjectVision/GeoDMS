# GeoDmsGuiQt - Qt GUI application
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS ${CMAKE_CURRENT_SOURCE_DIR}/res/ui)

file(GLOB QTGUI_SOURCES CONFIGURE_DEPENDS src/*.cpp)
file(GLOB QTGUI_HEADERS CONFIGURE_DEPENDS src/*.h)
file(GLOB QTGUI_UI      CONFIGURE_DEPENDS res/ui/*.ui)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

add_executable(GeoDmsGuiQt
    ${QTGUI_SOURCES}
    ${QTGUI_HEADERS}
    ${QTGUI_UI}
    GeoDmsGuiQt.qrc
)

target_include_directories(GeoDmsGuiQt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}          # AUTOUIC generated ui_*.h
)

target_link_libraries(GeoDmsGuiQt PRIVATE
    DmRtc DmStx DmStg DmClc DmGeo DmShv
    Qt6::Core Qt6::Gui Qt6::Widgets
)

target_precompile_headers(GeoDmsGuiQt PRIVATE src/GuiPCH.h)

if(WIN32)
    target_link_libraries(GeoDmsGuiQt PRIVATE Shcore shell32)
    set_target_properties(GeoDmsGuiQt PROPERTIES WIN32_EXECUTABLE TRUE)
    # Embed the UTF-8 active-code-page manifest (process ACP = UTF-8). See res/utf8.manifest.
    target_sources(GeoDmsGuiQt PRIVATE ${CMAKE_SOURCE_DIR}/res/utf8.manifest)
    # Match msbuild's 64 MB stack reserve and 1 MB initial commit (DmsDef.props,
    # #1269). See run/exe/CMakeLists.txt for context.
    target_link_options(GeoDmsGuiQt PRIVATE "/STACK:67108864,1048576")
elseif(UNIX AND NOT APPLE)
    # Linux parity with the 64 MB Windows stack reserve; see
    # run/exe/CMakeLists.txt for caveats about worker-thread inheritance.
    target_link_options(GeoDmsGuiQt PRIVATE "-Wl,-z,stack-size=67108864")
endif()

# Deploy Qt plugins and translations alongside the executable.
get_target_property(_qt_bin_dir Qt6::qmake IMPORTED_LOCATION)
get_filename_component(_qt_bin_dir ${_qt_bin_dir} DIRECTORY)
get_filename_component(_qt_prefix  ${_qt_bin_dir} DIRECTORY)

if(WIN32)
    # On Windows use windeployqt as a post-build step -- it correctly picks
    # debug vs release variants (*d.dll vs *.dll) and copies all required plugins,
    # translations, and runtime DLLs.
    # --skip-plugin-types generic, as in qtgui/exe/DmsQtDeployFix.targets (#1374):
    # the one plugin of that type, qtuiotouchplugin, imports Qt6Network.dll, so
    # windeployqt then also deployed Qt6Network.dll and the Qt Network plugins in
    # networkinformation and tls, none of which GeoDmsGuiQt uses or a setup can load.
    find_program(_windeployqt windeployqt HINTS ${_qt_bin_dir} REQUIRED)
    add_custom_command(TARGET GeoDmsGuiQt POST_BUILD
        COMMAND ${_windeployqt}
            --skip-plugin-types generic
            --dir "$<TARGET_FILE_DIR:GeoDmsGuiQt>"
            --plugindir "$<TARGET_FILE_DIR:GeoDmsGuiQt>"
            --translationdir "$<TARGET_FILE_DIR:GeoDmsGuiQt>/translations"
            $<IF:$<CONFIG:Debug>,--debug,--release>
            --no-compiler-runtime
            "$<TARGET_FILE:GeoDmsGuiQt>"
        COMMENT "Running windeployqt for GeoDmsGuiQt"
    )
else()
    # On Linux with a system Qt the plugins are found automatically at runtime,
    # but copy them here so the bin/ dir is self-contained without a Qt install.
    # POST_BUILD (not configure-time file(COPY)) so they are restored when
    # GeoDmsGuiQt relinks after BuildSignAndCreateSetupLinux.bat wipes bin/.
    set(_qt_plugins ${_qt_prefix}/lib/qt6/plugins)
    if(NOT IS_DIRECTORY ${_qt_plugins})
        set(_qt_plugins ${_qt_prefix}/lib/x86_64-linux-gnu/qt6/plugins)
    endif()
    foreach(_plugin_dir platforms imageformats xcbglintegrations iconengines tls networkinformation generic styles)
        if(IS_DIRECTORY ${_qt_plugins}/${_plugin_dir})
            add_custom_command(TARGET GeoDmsGuiQt POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory
                    ${_qt_plugins}/${_plugin_dir}
                    ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${_plugin_dir}
                COMMENT "Deploying Qt plugin dir ${_plugin_dir}"
                VERBATIM)
        endif()
    endforeach()
endif()

# Deploy font files next to the executable. POST_BUILD (not configure-time
# file(COPY)) so they are restored when GeoDmsGuiQt relinks after the build
# scripts wipe bin/. copy_if_different skips the copy when already up to date.
add_custom_command(TARGET GeoDmsGuiQt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/misc/fonts
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/res/fonts/dmstext.ttf
        ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/misc/fonts/
    COMMENT "Deploying fonts into misc/fonts"
    VERBATIM
)
if(EXISTS ${CMAKE_SOURCE_DIR}/res/fonts/dms.ttf)
    add_custom_command(TARGET GeoDmsGuiQt POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/res/fonts/dms.ttf
            ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/misc/fonts/
        VERBATIM
    )
endif()
