# 只有测试宿主需要构造具体目录。管理器插件使用 WorkspaceInputs 提供的契约。
add_library(plugin_runtime_extensions INTERFACE)
target_link_libraries(plugin_runtime_extensions INTERFACE WorkbenchHost::ExtensionPackage)
if(BUILD_TESTING)
    set(fixture_source "${WorkbenchHost_PRIVATE_INCLUDE_DIR}/../../templates/qt-ui-plugin/plugin.cpp")
    plugin_runtime_add_qt_ui_plugin(plugin_runtime_catalog_fixture SOURCE "${fixture_source}"
        MODULE_ID org.pluginruntime.test.catalog PLUGIN_ID test.catalog MODULE_VERSION 1.0.0)
    plugin_runtime_add_qt_ui_plugin(plugin_runtime_catalog_fixture_next SOURCE "${fixture_source}"
        MODULE_ID org.pluginruntime.test.catalog PLUGIN_ID test.catalog MODULE_VERSION 1.1.0)
    add_executable(plugin_runtime_extension_catalog_tests tests/catalog_test.cpp)
    plugin_runtime_target_defaults(plugin_runtime_extension_catalog_tests)
    target_include_directories(plugin_runtime_extension_catalog_tests PRIVATE "${extension_contracts}")
    target_link_libraries(plugin_runtime_extension_catalog_tests PRIVATE WorkbenchHost::HostCatalog)
    add_dependencies(plugin_runtime_extension_catalog_tests plugin_runtime_catalog_fixture plugin_runtime_catalog_fixture_next plugin_runtime_workspace_extensions_package)
    add_test(NAME extensions.offline_catalog COMMAND plugin_runtime_extension_catalog_tests
        "${CMAKE_COMMAND}" "${WorkbenchHost_CMAKE_DIR}/WriteExtensionPackage.cmake"
        "$<TARGET_FILE:plugin_runtime_catalog_fixture>" "$<TARGET_FILE:plugin_runtime_catalog_fixture_next>"
        "${CMAKE_BINARY_DIR}/bin/system/packages/plugin_runtime_workspace_extensions.pluginpkg")
    set_tests_properties(extensions.offline_catalog PROPERTIES ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1")
endif()
