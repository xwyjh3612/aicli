cmake_minimum_required(VERSION 3.26)
project(aicli LANGUAGES C CXX RC)

set(AICLI_DEPENDENCY_MANIFEST_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../dependencies.json")
if (NOT EXISTS "${AICLI_DEPENDENCY_MANIFEST_PATH}")
    message(FATAL_ERROR "Local dependencies.json is missing. Copy dependencies.example.json and configure the dependency roots.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AICLI_DEPENDENCY_MANIFEST_PATH}")
file(READ "${AICLI_DEPENDENCY_MANIFEST_PATH}" AICLI_DEPENDENCY_MANIFEST)
# Any machine-specific drive restrictions and additional SDK paths stay in the
# ignored local configuration; the repository does not mandate drive letters.
string(JSON AICLI_READ_ONLY_DRIVE_COUNT ERROR_VARIABLE AICLI_POLICY_ERROR
    LENGTH "${AICLI_DEPENDENCY_MANIFEST}" build readOnlyDrives)
if (NOT AICLI_POLICY_ERROR AND AICLI_READ_ONLY_DRIVE_COUNT GREATER 0)
    math(EXPR AICLI_LAST_READ_ONLY_DRIVE "${AICLI_READ_ONLY_DRIVE_COUNT} - 1")
    string(TOLOWER "${CMAKE_BINARY_DIR}" AICLI_NORMALIZED_BUILD_DIRECTORY)
    foreach(index RANGE ${AICLI_LAST_READ_ONLY_DRIVE})
        string(JSON read_only_drive GET "${AICLI_DEPENDENCY_MANIFEST}" build readOnlyDrives ${index})
        string(TOLOWER "${read_only_drive}" read_only_drive)
        if (AICLI_NORMALIZED_BUILD_DIRECTORY MATCHES "^[a-z]:" AND
            AICLI_NORMALIZED_BUILD_DIRECTORY MATCHES "^${read_only_drive}[/\\\\]")
            message(FATAL_ERROR "The local dependency configuration reserves this drive for read-only dependencies. Choose another build location.")
        endif()
    endforeach()
endif()
set(AICLI_LOCAL_INCLUDE_DIRECTORIES)
string(JSON AICLI_LOCAL_INCLUDE_COUNT ERROR_VARIABLE AICLI_INCLUDE_ERROR
    LENGTH "${AICLI_DEPENDENCY_MANIFEST}" build includeDirectories)
if (NOT AICLI_INCLUDE_ERROR AND AICLI_LOCAL_INCLUDE_COUNT GREATER 0)
    math(EXPR AICLI_LAST_LOCAL_INCLUDE "${AICLI_LOCAL_INCLUDE_COUNT} - 1")
    foreach(index RANGE ${AICLI_LAST_LOCAL_INCLUDE})
        string(JSON include_directory GET "${AICLI_DEPENDENCY_MANIFEST}" build includeDirectories ${index})
        list(APPEND AICLI_LOCAL_INCLUDE_DIRECTORIES "${include_directory}")
    endforeach()
endif()
function(aicli_shared_dependency name output)
    string(JSON root_name GET "${AICLI_DEPENDENCY_MANIFEST}" packages "${name}" root)
    string(JSON relative_path GET "${AICLI_DEPENDENCY_MANIFEST}" packages "${name}" path)
    string(TOUPPER "${root_name}" root_variable)
    if (DEFINED ENV{AICLI_${root_variable}_ROOT} AND NOT "$ENV{AICLI_${root_variable}_ROOT}" STREQUAL "")
        set(root_path "$ENV{AICLI_${root_variable}_ROOT}")
    else()
        string(JSON root_path GET "${AICLI_DEPENDENCY_MANIFEST}" roots "${root_name}")
    endif()
    if (NOT IS_ABSOLUTE "${root_path}")
        message(FATAL_ERROR "Configure roots.${root_name} in local dependencies.json or set AICLI_${root_variable}_ROOT to an absolute path.")
    endif()
    file(TO_CMAKE_PATH "${root_path}/${relative_path}" dependency_path)
    set(${output} "${dependency_path}" PARENT_SCOPE)
endfunction()

aicli_shared_dependency(civetweb AICLI_CIVETWEB_ROOT)
aicli_shared_dependency(qrcodegen AICLI_QRCODEGEN_ROOT)
aicli_shared_dependency(nlohmann AICLI_NLOHMANN_ROOT)
aicli_shared_dependency(openssl AICLI_OPENSSL_ROOT)
aicli_shared_dependency(conpty AICLI_CONPTY_ROOT)
aicli_shared_dependency(cppwinrt AICLI_CPPWINRT_ROOT)
aicli_shared_dependency(terminalWinrt AICLI_TERMINAL_WINRT_ROOT)
aicli_shared_dependency(qt AICLI_QT_ROOT)

option(AICLI_SKIP_PACKAGED_ACTIVATION "Run the desktop executable directly for local UI smoke tests" OFF)
option(AICLI_STANDALONE_TEST_BUILD "Isolated portable native test build" OFF)
option(AICLI_USE_QT_UI "Build the Qt desktop UI instead of the legacy Win32 UI" ON)
set(AICLI_DATA_DIRECTORY_OVERRIDE "" CACHE STRING
    "Optional fixed data directory for isolated desktop integration tests")
set(AICLI_APPLICATION_USER_MODEL_ID "AiCli.Desktop.Dev_jw3zr00rmb0ym!App"
    CACHE STRING "Application user model ID used for packaged activation")
set(AICLI_PACKAGE_IDENTITY_NAME "AiCli.Desktop.Dev"
    CACHE STRING "Identity Name written to the staged AppxManifest.xml")

# AppxManifest.xml is the release-version source of truth. Generate the UI
# constant from it so About and packaged/installer builds cannot drift.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/package/AppxManifest.xml"
    AICLI_PACKAGE_MANIFEST_TEXT)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/package/AppxManifest.xml")
string(REGEX MATCH
    "<Identity[^>]*Version=\"([0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+)\""
    AICLI_VERSION_MATCH "${AICLI_PACKAGE_MANIFEST_TEXT}")
if (NOT AICLI_VERSION_MATCH)
    message(FATAL_ERROR "AppxManifest.xml does not contain a valid package version")
endif()
set(AICLI_VERSION "${CMAKE_MATCH_1}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ${AICLI_USE_QT_UI})
if (NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")
endif()
if (NOT CMAKE_LIBRARY_OUTPUT_DIRECTORY)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")
endif()
if (NOT CMAKE_ARCHIVE_OUTPUT_DIRECTORY)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")
endif()

if (AICLI_USE_QT_UI)
    if (EXISTS "${AICLI_QT_ROOT}/lib/cmake/Qt6")
        list(PREPEND CMAKE_PREFIX_PATH "${AICLI_QT_ROOT}")
    endif()
    find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Test)
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/build_identity.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/aicli_build_identity.h"
    @ONLY
)

set(AICLI_COMMON_SOURCES
    src/agent/conversation_bridge.cpp
    src/agent/remote_agent.cpp
    src/agent/terminal_snapshot_publisher.cpp
    src/agent/terminal_stream_publisher.cpp
    src/agent/terminal_wire_codec.cpp
    src/app/application_activation.cpp
    src/app/project_launcher.cpp
    src/app/powershell_runtime.cpp
    src/app/runtime_components.cpp
    src/app/single_instance.cpp
    src/core/process_metrics.cpp
    src/core/text_utils.cpp
    src/data/data_store.cpp
    src/features/git_repository.cpp
    src/features/mobile_file_uploads.cpp
    src/features/mobile_project_creation.cpp
    "${AICLI_CIVETWEB_ROOT}/src/civetweb.c"
    "${AICLI_QRCODEGEN_ROOT}/qrcodegen.cpp"
    src/terminal/conpty_connection_bridge.cpp
    src/terminal/terminal_working_detector.cpp
    src/terminal/xaml_island_adapter.cpp
    src/ui/theme.cpp
    src/ui/taskbar_working_indicator.cpp
    src/app/aicli.rc
)

if (AICLI_USE_QT_UI)
    list(APPEND AICLI_COMMON_SOURCES
        src/app/desktop_controller.cpp
        src/app/qt_main.cpp
        src/ui/qt_binding_dialog.cpp
        src/ui/qt_main_window.cpp
        src/ui/qt_project_dialog.cpp
        src/ui/qt_settings_dialog.cpp
        src/ui/qt_widgets.cpp
    )
    set(AICLI_APPLICATION_LOGO
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/aicli-logo.png")
else()
    set(AICLI_NATIVE_DIALOG_SOURCES
        src/ui/management_dialog.cpp
        src/ui/group_name_dialog.cpp
        src/ui/project_type_editor_dialog.cpp
        src/ui/project_editor_dialog.cpp
        src/ui/settings_content.cpp
        src/ui/management_renderer.cpp
        src/ui/management_actions.cpp
        src/ui/management_controls.cpp
    )
    list(APPEND AICLI_COMMON_SOURCES
        src/app/auto_update.cpp
        src/app/diagnostics.cpp
        src/services/service_manager.cpp
        src/services/codex_shell_integration.cpp
        src/services/local_service_tools.cpp
        src/ui/service_toolbar.cpp
        src/ui/service_panel_controls.cpp
        src/ui/service_output_panel.cpp
        src/app/update_restart.cpp
        src/app/native_remote_bridge.cpp
        src/features/project_configuration.cpp
        src/features/project_group_views.cpp
        src/data/data_migration.cpp
        src/app/update_manifest.cpp
        src/app/main.cpp
        src/ui/drawing_utils.cpp
        src/ui/footer_status.cpp
        src/ui/main_window_renderer.cpp
        src/ui/overlay_scrollbar.cpp
        src/ui/project_list_view.cpp
        src/ui/rounded_context_menu.cpp
        src/terminal/terminal_context_menu.cpp
        src/terminal/native_file_drop.cpp
        src/ui/rounded_select_popup.cpp
        src/ui/styled_input.cpp
        ${AICLI_NATIVE_DIALOG_SOURCES}
        src/ui/window_chrome.cpp
    )
    set(AICLI_APPLICATION_LOGO
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/aicli-logo.png")
endif()

add_executable(aicli WIN32 ${AICLI_COMMON_SOURCES})

add_executable(aicli_data_store_tests
    tests/data_store_tests.cpp
    src/data/data_store.cpp
)

add_executable(aicli_terminal_stream_tests
    tests/terminal_stream_publisher_tests.cpp
    src/agent/terminal_stream_publisher.cpp
    src/agent/terminal_wire_codec.cpp
    src/core/text_utils.cpp
)

add_executable(aicli_terminal_working_detector_tests
    tests/terminal_working_detector_tests.cpp
    src/terminal/terminal_working_detector.cpp
)

add_executable(aicli_powershell_runtime_tests
    tests/powershell_runtime_tests.cpp
    src/app/powershell_runtime.cpp
)

add_executable(aicli_update_manifest_tests
    tests/update_manifest_tests.cpp
    src/app/update_manifest.cpp
)
target_include_directories(aicli_update_manifest_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src" "${AICLI_NLOHMANN_ROOT}")
add_executable(aicli_keep_awake_tests tests/keep_awake_tests.cpp)
target_include_directories(aicli_keep_awake_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if (NOT AICLI_USE_QT_UI)
    if (AICLI_STANDALONE_TEST_BUILD)
        target_compile_definitions(aicli PRIVATE AICLI_STANDALONE_TEST_BUILD=1)
    endif()
    add_executable(aicli_session_process_tests tests/session_process_tests.cpp
        src/terminal/conpty_connection_bridge.cpp src/app/powershell_runtime.cpp
        src/services/codex_shell_integration.cpp src/services/service_manager.cpp
        src/core/text_utils.cpp src/data/data_store.cpp)
    target_include_directories(aicli_session_process_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${AICLI_CONPTY_ROOT}/inc"
        "${AICLI_CPPWINRT_ROOT}/sdkplus" "${AICLI_CPPWINRT_ROOT}/sdk"
        "${AICLI_CPPWINRT_ROOT}" "${AICLI_TERMINAL_WINRT_ROOT}")
    target_compile_definitions(aicli_session_process_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(aicli_session_process_tests PRIVATE "${AICLI_NLOHMANN_ROOT}")
    target_link_libraries(aicli_session_process_tests PRIVATE ole32 runtimeobject userenv advapi32
        winhttp ws2_32 shell32 winsqlite3
        "${AICLI_CONPTY_ROOT}/runtimes/win-x64/lib/uap10.0/conpty.lib")
    add_custom_command(TARGET aicli_session_process_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${AICLI_CONPTY_ROOT}/runtimes/win-x64/native/conpty.dll" "$<TARGET_FILE_DIR:aicli_session_process_tests>"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:aicli_session_process_tests>/x64"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${AICLI_CONPTY_ROOT}/build/native/runtimes/x64/OpenConsole.exe" "$<TARGET_FILE_DIR:aicli_session_process_tests>/x64")
    if (MSVC)
        target_compile_options(aicli_session_process_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_styled_input_paint_tests tests/styled_input_paint_tests.cpp
        src/ui/styled_input.cpp src/ui/drawing_utils.cpp src/ui/theme.cpp)
    target_include_directories(aicli_styled_input_paint_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(aicli_styled_input_paint_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_styled_input_paint_tests PRIVATE comctl32 gdiplus)
    if (MSVC)
        target_compile_options(aicli_styled_input_paint_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_ui_redraw_tests tests/ui_redraw_tests.cpp
        src/ui/styled_input.cpp src/ui/drawing_utils.cpp src/ui/theme.cpp)
    target_include_directories(aicli_ui_redraw_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(aicli_ui_redraw_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_ui_redraw_tests PRIVATE comctl32 dwmapi gdiplus)
    if (MSVC)
        target_compile_options(aicli_ui_redraw_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli-data-upgrade src/data/data_upgrade_main.cpp src/data/data_migration.cpp)
    add_executable(aicli_data_upgrade_tests tests/data_upgrade_tests.cpp src/data/data_migration.cpp)
    foreach(upgrade_target aicli-data-upgrade aicli_data_upgrade_tests)
        target_include_directories(${upgrade_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(${upgrade_target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(${upgrade_target} PRIVATE winsqlite3 shell32 ole32)
        if (MSVC)
            target_compile_options(${upgrade_target} PRIVATE /W4 /EHsc /utf-8)
        endif()
    endforeach()
    add_dependencies(aicli aicli-data-upgrade)
    add_executable(aicli_project_reorder_tests tests/project_reorder_tests.cpp
        src/ui/project_list_view.cpp src/ui/drawing_utils.cpp src/data/data_store.cpp)
    target_include_directories(aicli_project_reorder_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(aicli_project_reorder_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_project_reorder_tests PRIVATE gdiplus comctl32 winsqlite3 shell32 ole32)
    if (MSVC)
        target_compile_options(aicli_project_reorder_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_project_group_views_tests tests/project_group_views_tests.cpp
        src/features/project_group_views.cpp src/core/text_utils.cpp src/data/data_store.cpp)
    target_include_directories(aicli_project_group_views_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${AICLI_NLOHMANN_ROOT}")
    target_compile_definitions(aicli_project_group_views_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_project_group_views_tests PRIVATE winsqlite3 shell32 ole32)
    if (MSVC)
        target_compile_options(aicli_project_group_views_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_installer_update_tests tests/installer_update_probe.cpp)
    target_compile_definitions(aicli_installer_update_tests PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_installer_update_tests PRIVATE ole32 shell32)
    if (MSVC)
        target_compile_options(aicli_installer_update_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_update_check_tests tests/update_check_tests.cpp
        src/app/auto_update.cpp src/app/update_manifest.cpp)
    add_executable(aicli_update_flow_tests tests/update_flow_tests.cpp
        src/app/auto_update.cpp src/app/update_manifest.cpp src/app/update_restart.cpp
        src/data/data_store.cpp src/core/text_utils.cpp src/ui/drawing_utils.cpp)
    target_include_directories(aicli_update_flow_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated" "${AICLI_NLOHMANN_ROOT}")
    target_compile_definitions(aicli_update_flow_tests PRIVATE
        AICLI_UPDATE_TESTING UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_update_flow_tests PRIVATE
        winhttp bcrypt comctl32 shell32 ole32 winsqlite3 gdiplus)
    if (MSVC)
        target_compile_options(aicli_update_flow_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    target_include_directories(aicli_update_check_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated" "${AICLI_NLOHMANN_ROOT}")
    target_compile_definitions(aicli_update_check_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_update_check_tests PRIVATE winhttp bcrypt comctl32 shell32 ole32)
    if (MSVC)
        target_compile_options(aicli_update_check_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
endif()
if (MSVC)
    target_compile_options(aicli_update_manifest_tests PRIVATE /W4 /EHsc /utf-8)
    target_compile_options(aicli_keep_awake_tests PRIVATE /W4 /EHsc /utf-8)
endif()

if (AICLI_USE_QT_UI)
    add_executable(aicli_qt_project_list_tests
        tests/qt_project_list_tests.cpp
        src/ui/qt_widgets.cpp
    )
endif()

target_compile_definitions(aicli PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN USE_WEBSOCKET NO_SSL_DL OPENSSL_API_3_0
    $<$<CONFIG:Debug>:AICLI_DEBUG_BUILD=1>
)
if (AICLI_USE_QT_UI)
    target_compile_definitions(aicli PRIVATE AICLI_QT_UI_BUILD=1)
endif()
if (AICLI_DATA_DIRECTORY_OVERRIDE)
    file(TO_CMAKE_PATH "${AICLI_DATA_DIRECTORY_OVERRIDE}" AICLI_DATA_DIRECTORY_OVERRIDE_NORMALIZED)
    target_compile_definitions(aicli PRIVATE
        "AICLI_DATA_DIRECTORY_OVERRIDE=L\"${AICLI_DATA_DIRECTORY_OVERRIDE_NORMALIZED}\"")
endif()
if (AICLI_SKIP_PACKAGED_ACTIVATION)
    target_compile_definitions(aicli PRIVATE AICLI_SKIP_PACKAGED_ACTIVATION)
endif()

target_compile_definitions(aicli_data_store_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
)

target_compile_definitions(aicli_terminal_stream_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
)

target_compile_definitions(aicli_terminal_working_detector_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
)

target_compile_definitions(aicli_powershell_runtime_tests PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
)

if (AICLI_USE_QT_UI)
    target_compile_definitions(aicli_qt_project_list_tests PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    )
endif()

set_source_files_properties("${AICLI_CIVETWEB_ROOT}/src/civetweb.c" PROPERTIES LANGUAGE C)

target_include_directories(aicli PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${AICLI_CONPTY_ROOT}/inc"
    "${AICLI_CPPWINRT_ROOT}/sdkplus"
    "${AICLI_CPPWINRT_ROOT}/sdk"
    "${AICLI_CPPWINRT_ROOT}"
    ${AICLI_LOCAL_INCLUDE_DIRECTORIES}
    "${AICLI_TERMINAL_WINRT_ROOT}"
    "${AICLI_CIVETWEB_ROOT}/include"
    "${AICLI_NLOHMANN_ROOT}"
    "${AICLI_QRCODEGEN_ROOT}"
    "${AICLI_OPENSSL_ROOT}/include"
)

target_include_directories(aicli_data_store_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_include_directories(aicli_terminal_stream_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${AICLI_NLOHMANN_ROOT}"
)

target_include_directories(aicli_terminal_working_detector_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_include_directories(aicli_powershell_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

if (AICLI_USE_QT_UI)
    target_include_directories(aicli_qt_project_list_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
endif()

target_link_libraries(aicli PRIVATE
    comctl32
    user32
    gdi32
    gdiplus
    kernel32
    imm32
    ole32
    runtimeobject
    dwmapi
    shell32
    winsqlite3
    ws2_32
    advapi32
    userenv
    crypt32
    psapi
    "${AICLI_CONPTY_ROOT}/runtimes/win-x64/lib/uap10.0/conpty.lib"
    "$<$<CONFIG:Debug>:${AICLI_OPENSSL_ROOT}/lib/VC/x64/MDd/libssl.lib>"
    "$<$<NOT:$<CONFIG:Debug>>:${AICLI_OPENSSL_ROOT}/lib/VC/x64/MD/libssl.lib>"
    "$<$<CONFIG:Debug>:${AICLI_OPENSSL_ROOT}/lib/VC/x64/MDd/libcrypto.lib>"
    "$<$<NOT:$<CONFIG:Debug>>:${AICLI_OPENSSL_ROOT}/lib/VC/x64/MD/libcrypto.lib>"
)

if (NOT AICLI_USE_QT_UI)
    target_link_libraries(aicli PRIVATE winhttp bcrypt oleaut32)
    add_executable(aicli-service-tools src/services/service_tool_main.cpp
        src/services/local_service_tools.cpp src/services/service_manager.cpp
        src/app/powershell_runtime.cpp src/core/text_utils.cpp src/data/data_store.cpp)
    target_include_directories(aicli-service-tools PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${AICLI_NLOHMANN_ROOT}")
    target_compile_definitions(aicli-service-tools PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    if (AICLI_STANDALONE_TEST_BUILD)
        target_compile_definitions(aicli-service-tools PRIVATE AICLI_STANDALONE_TEST_BUILD=1)
    endif()
    target_link_libraries(aicli-service-tools PRIVATE winhttp ws2_32 advapi32 crypt32 shell32 ole32 winsqlite3)
    if(MSVC)
        target_compile_options(aicli-service-tools PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_dependencies(aicli aicli-service-tools)
    add_executable(aicli_service_tests tests/service_tests.cpp
        src/services/service_manager.cpp src/services/local_service_tools.cpp src/services/codex_shell_integration.cpp
        src/app/powershell_runtime.cpp src/core/text_utils.cpp src/data/data_store.cpp
        src/ui/service_toolbar.cpp src/ui/service_panel_controls.cpp src/ui/service_output_panel.cpp src/ui/overlay_scrollbar.cpp src/ui/rounded_context_menu.cpp src/ui/drawing_utils.cpp src/ui/theme.cpp)
    target_include_directories(aicli_service_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${AICLI_NLOHMANN_ROOT}")
    target_compile_definitions(aicli_service_tests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    if (AICLI_STANDALONE_TEST_BUILD)
        target_compile_definitions(aicli_service_tests PRIVATE AICLI_STANDALONE_TEST_BUILD=1)
    endif()
    target_link_libraries(aicli_service_tests PRIVATE winhttp ws2_32 advapi32 crypt32 shell32 ole32 winsqlite3 comctl32 gdiplus dwmapi msimg32)
    add_dependencies(aicli_service_tests aicli-service-tools)
    if(MSVC)
        target_compile_options(aicli_service_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    if (MSVC)
        # Preserve matching native symbols for diagnostic module offsets.
        target_compile_options(aicli PRIVATE "$<$<CONFIG:Release>:/Zi>")
        target_link_options(aicli PRIVATE "$<$<CONFIG:Release>:/DEBUG:FULL>"
            "$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
    endif()
    add_executable(aicli_diagnostics_tests tests/diagnostics_tests.cpp src/app/diagnostics.cpp)
    target_include_directories(aicli_diagnostics_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_definitions(aicli_diagnostics_tests PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_diagnostics_tests PRIVATE shell32 ole32 oleaut32 runtimeobject)
    if (MSVC)
        target_compile_options(aicli_diagnostics_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(aicli_native_module_tests
        tests/native_module_tests.cpp
        ${AICLI_NATIVE_DIALOG_SOURCES}
        src/ui/drawing_utils.cpp
        src/ui/styled_input.cpp
        src/ui/theme.cpp
        src/ui/overlay_scrollbar.cpp
        src/ui/rounded_select_popup.cpp
        src/app/native_remote_bridge.cpp
        src/app/diagnostics.cpp
        src/app/auto_update.cpp
        src/app/update_manifest.cpp
        src/app/powershell_runtime.cpp
        src/agent/remote_agent.cpp
        src/agent/conversation_bridge.cpp
        src/agent/terminal_stream_publisher.cpp
        src/agent/terminal_wire_codec.cpp
        src/core/text_utils.cpp
        src/data/data_store.cpp
        src/features/mobile_file_uploads.cpp
        src/features/mobile_project_creation.cpp
        src/features/project_configuration.cpp
        "${AICLI_CIVETWEB_ROOT}/src/civetweb.c"
    )
    get_target_property(AICLI_APP_INCLUDES aicli INCLUDE_DIRECTORIES)
    get_target_property(AICLI_APP_LIBRARIES aicli LINK_LIBRARIES)
    add_executable(aicli_terminal_context_menu_tests
        tests/terminal_context_menu_tests.cpp
        src/terminal/xaml_island_adapter.cpp
        src/terminal/terminal_context_menu.cpp
        src/terminal/native_file_drop.cpp
        src/terminal/terminal_working_detector.cpp
        src/terminal/conpty_connection_bridge.cpp
        src/app/runtime_components.cpp src/app/powershell_runtime.cpp
        src/app/diagnostics.cpp
        src/core/text_utils.cpp src/ui/rounded_context_menu.cpp
        src/ui/drawing_utils.cpp src/ui/theme.cpp)
    target_include_directories(aicli_terminal_context_menu_tests PRIVATE ${AICLI_APP_INCLUDES})
    target_link_libraries(aicli_terminal_context_menu_tests PRIVATE ${AICLI_APP_LIBRARIES})
    target_compile_definitions(aicli_terminal_context_menu_tests PRIVATE
        AICLI_TERMINAL_TESTING UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(aicli_terminal_context_menu_tests PROPERTIES OUTPUT_NAME aicli
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/terminal-menu-tests/$<CONFIG>")
    # Installer builds set a global Release output directory. CMake initializes
    # per-configuration target properties from it, which takes precedence over
    # the generic property above and would replace the real aicli.exe.
    foreach(configuration IN LISTS CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${configuration}" configuration_upper)
        set_target_properties(aicli_terminal_context_menu_tests PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${configuration_upper}"
            "${CMAKE_CURRENT_BINARY_DIR}/terminal-menu-tests/${configuration}")
    endforeach()
    if (MSVC)
        target_compile_options(aicli_terminal_context_menu_tests PRIVATE /W4 /EHsc /utf-8 /FS)
        target_link_options(aicli_terminal_context_menu_tests PRIVATE "/MANIFEST:EMBED"
            "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app/aicli.manifest")
    endif()
    add_custom_command(TARGET aicli_terminal_context_menu_tests POST_BUILD
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_SOURCE_DIR}/tools/stage-runtime.ps1"
            -Output "$<TARGET_FILE_DIR:aicli_terminal_context_menu_tests>"
            -Configuration "$<CONFIG>" -Platform x64
            -PackageIdentityName "AiCli.Desktop.MenuProbe"
            -ApplicationLogo "${AICLI_APPLICATION_LOGO}" -UnvirtualizedData)
    add_executable(aicli_hyperlink_launcher_tests tests/hyperlink_launcher_tests.cpp)
    target_include_directories(aicli_hyperlink_launcher_tests PRIVATE ${AICLI_APP_INCLUDES})
    target_compile_definitions(aicli_hyperlink_launcher_tests PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(aicli_hyperlink_launcher_tests PRIVATE user32 shell32 ole32 runtimeobject)
    if (MSVC)
        target_compile_options(aicli_hyperlink_launcher_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    target_include_directories(aicli_native_module_tests PRIVATE ${AICLI_APP_INCLUDES})
    target_link_libraries(aicli_native_module_tests PRIVATE ${AICLI_APP_LIBRARIES})
    target_compile_definitions(aicli_native_module_tests PRIVATE
        AICLI_UPDATE_TESTING
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN USE_WEBSOCKET NO_SSL_DL OPENSSL_API_3_0)
    if (MSVC)
        target_compile_options(aicli_native_module_tests PRIVATE /W4 /EHsc /utf-8 /FS)
    endif()
endif()

if (AICLI_USE_QT_UI)
    target_link_libraries(aicli PRIVATE Qt6::Widgets)
    target_link_libraries(aicli_qt_project_list_tests PRIVATE
        Qt6::Widgets
        Qt6::Test
    )
endif()

if (AICLI_USE_QT_UI)
    add_custom_command(TARGET aicli POST_BUILD
        COMMAND "${AICLI_QT_ROOT}/bin/windeployqt.exe"
            "$<$<CONFIG:Debug>:--debug>"
            "$<$<NOT:$<CONFIG:Debug>>:--release>"
            --no-translations
            --no-system-d3d-compiler
            --no-opengl-sw
            --no-compiler-runtime
            "$<TARGET_FILE:aicli>"
    )
endif()

set(AICLI_STAGE_DATA_FLAGS "")
if (NOT AICLI_USE_QT_UI)
    list(APPEND AICLI_STAGE_DATA_FLAGS -UnvirtualizedData)
endif()
add_custom_command(TARGET aicli POST_BUILD
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
        -File "${CMAKE_CURRENT_SOURCE_DIR}/tools/stage-runtime.ps1"
        -Output "$<TARGET_FILE_DIR:aicli>"
        -Configuration "$<CONFIG>"
        -Platform x64
        -PackageIdentityName "${AICLI_PACKAGE_IDENTITY_NAME}"
        -ApplicationLogo "${AICLI_APPLICATION_LOGO}"
        ${AICLI_STAGE_DATA_FLAGS}
)

target_link_libraries(aicli_data_store_tests PRIVATE
    winsqlite3
    ole32
    shell32
)

target_link_libraries(aicli_terminal_stream_tests PRIVATE
    ole32
)

target_link_libraries(aicli_powershell_runtime_tests PRIVATE
    advapi32
)

if (MSVC)
    # Merge the Windows 10/11 compatibility declaration into the executable's
    # real RT_MANIFEST resource. A manifest embedded from the .rc file is
    # overwritten by link.exe's generated UAC manifest, which leaves loose Qt
    # builds without MaxVersionTested and makes WindowsXamlManager fail with
    # 0x8000FFFF before the first window is created.
    target_link_options(aicli PRIVATE
        "/MANIFEST:EMBED"
        "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app/aicli.manifest"
    )
    target_compile_options(aicli PRIVATE /W4 /EHsc /utf-8 /FS)
    target_compile_options(aicli_data_store_tests PRIVATE /W4 /EHsc /utf-8 /FS)
    target_compile_options(aicli_terminal_stream_tests PRIVATE /W4 /EHsc /utf-8 /FS)
    target_compile_options(aicli_terminal_working_detector_tests PRIVATE
        /W4 /EHsc /utf-8 /FS)
    target_compile_options(aicli_powershell_runtime_tests PRIVATE
        /W4 /EHsc /utf-8 /FS)
    if (AICLI_USE_QT_UI)
        target_compile_options(aicli_qt_project_list_tests PRIVATE /W4 /EHsc /utf-8 /FS)
    endif()
endif()
