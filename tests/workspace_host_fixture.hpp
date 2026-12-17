/** @file workspace_host_fixture.hpp
 * @brief 为管理器集成用例装配真实目录、会话与生命周期，只有测试业务工厂由本地提供。
 */
#pragma once
#include "workspace_test_support.hpp"
#include <plugin_runtime/host/workspace.hpp>
#include <plugin_runtime/loader/qt_store.hpp>

namespace workspace_test {
/** @brief 返回经内核登记的无业务逻辑工厂和对应的实际运行身份。 */
inline workbench::HostWorkspace::Load fixtureLoader(const std::shared_ptr<Kernel>& kernel)
{
    return [kernel](const extensions::Package& package, extensions::ExtensionSource) {
        auto runtime = kernel->registerPlugin(package.pluginId.toStdString(), [](Context) { return completedTask(); });
        using Output = Result<workbench::LoadedWorkspaceRuntime>;
        if (!runtime.hasValue()) return Output::failure(runtime.error());
        return Output::success({runtime.value(), {runtime.value().id(), GenerationId{1},
            package.moduleId.toStdString(), package.version.toStdString(), package.pluginId.toStdString()}});
    };
}

/** @brief 以独立磁盘基线启动空工作区，管理器只能通过会话绑定拿到只读观察和受控提交入口。 */
inline std::shared_ptr<workbench::HostWorkspace> emptyWorkspace(const std::shared_ptr<Kernel>& kernel,
    const std::shared_ptr<extensions::Catalog>& catalog, const workbench::WorkspaceInputs& inputs,
    const QString& path, workbench::WorkspacePolicy policy = {})
{
    auto protection = std::make_unique<workbench::WorkspacePurgeRegistry>(
        QDir(extensions::Catalog::defaultRoot()).filePath("uninstall"));
    require(protection->enter());
    require(catalog->recover(path));
    policy.contract = inputs.workbenchContract;
    auto host = std::make_shared<workbench::HostWorkspace>(inputs.scheduler, kernel, catalog, std::move(protection),
        fixtureLoader(kernel), workbench::HostWorkspace::Log{}, inputs.bundled, extensions::Language{}, std::move(policy));
    const auto target = require(loader::parseConfiguration(loader::emptyWorkspaceYaml));
    require(host->open(target, {}, std::make_shared<loader::QtConfigurationWriter>(path),
                       require(loader::readConfigurationFile(path))));
    expect(require(*wait(require(host->apply(target)).settled)).outcome == loader::PlanOutcome::Applied,
           "empty host workspace did not start");
    return host;
}
} // namespace workspace_test
