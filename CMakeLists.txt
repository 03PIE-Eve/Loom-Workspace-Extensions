cmake_minimum_required(VERSION 3.21)
project(PluginRuntimeWorkspaceExtensions VERSION 2.2.2 LANGUAGES CXX)

if(NOT PROJECT_IS_TOP_LEVEL)
    message(FATAL_ERROR "Build Workspace Extensions independently with the installed PluginRuntime Workbench SDK.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(MSVC AND PLUGIN_RUNTIME_MSVC_SHOWINCLUDES_PREFIX)
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "${PLUGIN_RUNTIME_MSVC_SHOWINCLUDES_PREFIX}")
endif()

find_package(WorkbenchHost 2.2.7 EXACT CONFIG REQUIRED)
if(NOT WorkbenchHost_BUNDLE_CONTRACT STREQUAL "9" OR NOT PluginRuntime_VERSION STREQUAL "1.0.0")
    message(FATAL_ERROR "This plugin requires Workbench contract 9 and PluginRuntime SDK 1.0.0")
endif()
set(PLUGIN_RUNTIME_SDK_VERSION "${PluginRuntime_VERSION}")
set(extension_contracts "${WorkbenchHost_PRIVATE_INCLUDE_DIR}")
include("${WorkbenchHost_CMAKE_DIR}/BundledService.cmake")
include(CTest)

function(plugin_runtime_target_defaults target)
    target_compile_features(${target} PUBLIC cxx_std_17)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
endfunction()

set(extension_messages "${CMAKE_BINARY_DIR}/bin/system/workspace-extensions/messages.en.json")
configure_file(i18n/messages.en.json "${extension_messages}" COPYONLY)

add_subdirectory(catalog)
add_library(plugin_runtime_workspace_extension_runtime STATIC
    workspace_extensions.cpp github_account.cpp github_releases.cpp)
plugin_runtime_target_defaults(plugin_runtime_workspace_extension_runtime)
target_include_directories(plugin_runtime_workspace_extension_runtime PRIVATE "${extension_contracts}")
target_link_libraries(plugin_runtime_workspace_extension_runtime PRIVATE plugin_runtime_extensions
    PluginRuntime::Qt)
if(WIN32)
    target_sources(plugin_runtime_workspace_extension_runtime PRIVATE winhttp_exchange.cpp)
    target_link_libraries(plugin_runtime_workspace_extension_runtime PRIVATE winhttp advapi32)
endif()

plugin_runtime_add_bundled_service(plugin_runtime_workspace_extensions org.pluginruntime.workspace.extensions plugin_runtime.workspace.extensions
    activateWorkspaceExtensions workspace-extensions
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.png" MESSAGES "${extension_messages}"
    README "${CMAKE_CURRENT_SOURCE_DIR}/extension-readme.md" CHANGELOG "${CMAKE_CURRENT_SOURCE_DIR}/CHANGELOG.md"
    LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
target_link_libraries(plugin_runtime_workspace_extensions PRIVATE plugin_runtime_workspace_extension_runtime)

if(BUILD_TESTING)
    plugin_runtime_add_qt_ui_plugin(plugin_runtime_catalog_parallel_fixture
        SOURCE "${WorkbenchHost_PRIVATE_INCLUDE_DIR}/../../templates/qt-ui-plugin/plugin.cpp"
        MODULE_ID org.pluginruntime.test.parallel PLUGIN_ID test.parallel MODULE_VERSION 1.1.0)
    plugin_runtime_add_qt_ui_plugin(plugin_runtime_legacy_business_old
        SOURCE "${WorkbenchHost_PRIVATE_INCLUDE_DIR}/../../templates/qt-ui-plugin/plugin.cpp"
        MODULE_ID org.pluginruntime.test.legacy PLUGIN_ID test.legacy MODULE_VERSION 1.0.0)
    plugin_runtime_add_qt_ui_plugin(plugin_runtime_legacy_business_next
        SOURCE "${WorkbenchHost_PRIVATE_INCLUDE_DIR}/../../templates/qt-ui-plugin/plugin.cpp"
        MODULE_ID org.pluginruntime.test.legacy PLUGIN_ID test.legacy MODULE_VERSION 1.1.0)
    add_executable(plugin_runtime_workspace_online_tests tests/workspace_online_test.cpp)
    plugin_runtime_target_defaults(plugin_runtime_workspace_online_tests)
    target_include_directories(plugin_runtime_workspace_online_tests PRIVATE "${extension_contracts}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(plugin_runtime_workspace_online_tests PRIVATE plugin_runtime_workspace_extension_runtime
        WorkbenchHost::HostCatalog WorkbenchHost::HostWorkspace WorkbenchHost::ConfigStoreQt PluginRuntime::Qt)
    add_dependencies(plugin_runtime_workspace_online_tests plugin_runtime_catalog_fixture_next
        plugin_runtime_catalog_parallel_fixture plugin_runtime_workspace_extensions
        plugin_runtime_legacy_business_old plugin_runtime_legacy_business_next)
    set(online_fixtures
        "${CMAKE_COMMAND}" "${WorkbenchHost_CMAKE_DIR}/WriteExtensionPackage.cmake"
        "$<TARGET_FILE:plugin_runtime_catalog_fixture_next>" "$<TARGET_FILE:plugin_runtime_catalog_parallel_fixture>"
        "$<TARGET_FILE:plugin_runtime_workspace_extensions>"
        "$<TARGET_FILE:plugin_runtime_legacy_business_old>" "$<TARGET_FILE:plugin_runtime_legacy_business_next>")
    add_test(NAME extensions.workspace_online COMMAND plugin_runtime_workspace_online_tests ${online_fixtures})
    add_test(NAME extensions.linked_install COMMAND plugin_runtime_workspace_online_tests ${online_fixtures} --linked)
    set_tests_properties(extensions.workspace_online extensions.linked_install PROPERTIES TIMEOUT 45)

    add_executable(plugin_runtime_workspace_uninstall_tests tests/workspace_uninstall_test.cpp)
    plugin_runtime_target_defaults(plugin_runtime_workspace_uninstall_tests)
    target_include_directories(plugin_runtime_workspace_uninstall_tests PRIVATE "${extension_contracts}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(plugin_runtime_workspace_uninstall_tests PRIVATE plugin_runtime_workspace_extension_runtime
        WorkbenchHost::HostCatalog WorkbenchHost::HostWorkspace WorkbenchHost::ConfigStoreQt PluginRuntime::Qt)
    add_dependencies(plugin_runtime_workspace_uninstall_tests plugin_runtime_catalog_fixture plugin_runtime_catalog_fixture_next)
    set(uninstall_fixtures
        "${CMAKE_COMMAND}" "${WorkbenchHost_CMAKE_DIR}/WriteExtensionPackage.cmake"
        "$<TARGET_FILE:plugin_runtime_catalog_fixture>" "$<TARGET_FILE:plugin_runtime_catalog_fixture_next>")
    add_test(NAME extensions.workspace_uninstall COMMAND plugin_runtime_workspace_uninstall_tests ${uninstall_fixtures})
    add_test(NAME extensions.single_lifecycle COMMAND plugin_runtime_workspace_uninstall_tests ${uninstall_fixtures} --single)
    set_tests_properties(extensions.workspace_uninstall extensions.single_lifecycle PROPERTIES TIMEOUT 45)

    add_executable(plugin_runtime_configured_desktop_tests tests/configured_desktop_test.cpp)
    plugin_runtime_target_defaults(plugin_runtime_configured_desktop_tests)
    target_include_directories(plugin_runtime_configured_desktop_tests PRIVATE "${extension_contracts}")
    target_link_libraries(plugin_runtime_configured_desktop_tests PRIVATE WorkbenchHost::HostCatalog
        WorkbenchHost::HostWorkspace WorkbenchHost::ConfigStoreQt PluginRuntime::Qt)
    add_dependencies(plugin_runtime_configured_desktop_tests plugin_runtime_workspace_extensions plugin_runtime_catalog_fixture)
    add_test(NAME extensions.configured_default_desktop COMMAND plugin_runtime_configured_desktop_tests
        "$<TARGET_FILE:plugin_runtime_workspace_extensions>" "${CMAKE_COMMAND}"
        "${WorkbenchHost_CMAKE_DIR}/WriteExtensionPackage.cmake" "$<TARGET_FILE:plugin_runtime_catalog_fixture>")

    add_executable(plugin_runtime_github_releases_tests tests/github_releases_test.cpp)
    plugin_runtime_target_defaults(plugin_runtime_github_releases_tests)
    target_include_directories(plugin_runtime_github_releases_tests PRIVATE "${extension_contracts}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(plugin_runtime_github_releases_tests PRIVATE plugin_runtime_workspace_extension_runtime PluginRuntime::Qt)
    if(WIN32)
        target_link_libraries(plugin_runtime_github_releases_tests PRIVATE ws2_32)
    endif()
    add_test(NAME plugin_runtime_github_releases_tests COMMAND plugin_runtime_github_releases_tests)

    if(WIN32)
        add_executable(plugin_runtime_github_account_tests tests/github_account_test.cpp)
        plugin_runtime_target_defaults(plugin_runtime_github_account_tests)
        target_include_directories(plugin_runtime_github_account_tests PRIVATE "${extension_contracts}" "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(plugin_runtime_github_account_tests PRIVATE plugin_runtime_workspace_extension_runtime PluginRuntime::Qt ws2_32)
        add_test(NAME plugin_runtime_github_account_tests COMMAND plugin_runtime_github_account_tests)
        set_tests_properties(plugin_runtime_github_account_tests PROPERTIES TIMEOUT 45)
        set_tests_properties(plugin_runtime_github_releases_tests PROPERTIES TIMEOUT 90)
    endif()
endif()
