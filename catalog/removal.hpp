#pragma once
#include <plugin_runtime/extensions/catalog.hpp>
#include <functional>

namespace plugin_runtime::extensions {
Result<void> removeInstallation(const QString& root, const QString& moduleId, const QString& expectedPackageHash,
                                 const std::function<Result<void>()>& deleteData = {});
}
