/** @file workspace_uninstall_test.cpp
 * @brief 验证工作区安装审阅、混合启用状态、卸载与回滚。
 */
#include "workspace_extensions.hpp"
#include "workspace_host_fixture.hpp"
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/host/workspace.hpp>
#include <plugin_runtime/loader/qt_store.hpp>
#include <plugin_runtime/loader/session.hpp>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <algorithm>
#include <iostream>
#include <utility>

namespace {
using namespace plugin_runtime;
using namespace workspace_test;
using ui::ExtensionAction;

const QString missingId = QStringLiteral("extension/fixture.absent");
const QString protectedId = QStringLiteral("org.example.protected");

/** @brief 写入完整测试数据，短写时使测试失败。 */
void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    expect(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "cannot write fixture");
}

/** @brief 由真实动态库打包声明支持空闲换代的候选。 */
QString package(const QStringList& args, const QDir& directory, int library, bool single)
{
    const auto metadata = directory.filePath("fixture.json");
    write(metadata, single ? R"({"formatVersion":2,"kind":"business","name":"Single fixture","publisher":"Test","lifecycle":"restartOnly"})"
                           : R"({"formatVersion":2,"kind":"business","name":"Uninstall fixture","publisher":"Test","lifecycle":"replaceWhenIdle","defaultConfig":{"generation":"fresh"}})");
    const auto output = directory.filePath(QStringLiteral("fixture-%1.pluginpkg").arg(library));
    QProcess cmake;
    cmake.start(args[1], {single ? "-DWORKBENCH_CONTRACT=9" : "-DWORKBENCH_CONTRACT=1", "-DWORKBENCH_VERSION=2.2.0",
                         "-DLIBRARY=" + args[library], "-DPACKAGE_JSON=" + metadata, "-DOUTPUT=" + output, "-P", args[2]});
    expect(cmake.waitForFinished(30000), "fixture packaging timed out");
    if (cmake.exitStatus() != QProcess::NormalExit || cmake.exitCode() != 0)
        throw std::runtime_error(cmake.readAllStandardError().toStdString());
    return output;
}

/** @brief 可模拟保存失败，也可在保存过程中注入并发安装。 */
class Writer final : public loader::IConfigurationWriter {
public:
    /** @brief 使用测试工作区的实际文件作为提交目标。 */
    explicit Writer(const QString& path) : writer_(path) {}
    /** @brief 只对下次提交注入指定故障或回调。 */
    Task<loader::ConfigurationFileCommit> commit(std::shared_ptr<const loader::ValidatedCandidate> target,
                                                loader::ConfigurationFileVersion expected) override
    {
        if (std::exchange(fail, false)) {
            Promise<loader::ConfigurationFileCommit> failed;
            failed.reject(makeError(ErrorCode::ConfigIo, "fixture rejected workspace save"));
            return failed.task();
        }
        auto task = writer_.commit(std::move(target), std::move(expected));
        if (auto hook = std::exchange(onWrite, {})) hook();
        return task;
    }
    bool fail = false;
    std::function<void()> onWrite;
private:
    loader::QtConfigurationWriter writer_;
};

/** @brief 判断管理界面能否请求卸载。 */
bool offersRemoval(const ui::ExtensionItem& item)
{
    return std::find(item.actions.begin(), item.actions.end(), ExtensionAction::Uninstall) != item.actions.end();
}

/** @brief 在同一宿主中验证确认指纹、事务失败与卸载后的配置保留策略。 */
void verify(const QString& firstPath, const QString& nextPath, const QDir& directory)
{
    const auto owner = std::make_shared<extensions::Catalog>();
    auto& catalog = *owner;
    auto protection = std::make_unique<workbench::WorkspacePurgeRegistry>(QDir(extensions::Catalog::defaultRoot()).filePath("uninstall"));
    require(protection->enter());
    require(catalog.recover(directory.filePath("current.yaml")));
    const auto first = require(extensions::Catalog::preview(firstPath));
    const auto next = require(extensions::Catalog::preview(nextPath));
    expect(first.kind == "business" && first.moduleId == next.moduleId && first.pluginId == next.pluginId &&
           first.packageHash != next.packageHash, "fixture must offer two versions of a business plugin");
    require(catalog.install(firstPath, first.packageHash));

    const auto scheduler = std::make_shared<qt::QtScheduler>();
    const auto kernel = std::make_shared<Kernel>(scheduler);
    auto inputs = std::make_shared<workbench::WorkspaceInputs>();
    inputs->workbenchContract = QStringLiteral("1");
    inputs->catalog = owner;
    inputs->scheduler = scheduler;
    inputs->closing = [] { return false; };
    inputs->selected = [] { return QString{}; };
    inputs->requested = [] { return Result<QString>::success({}); };
    int submissions = 0;
    workbench::WorkspacePolicy policy;
    policy.contract = inputs->workbenchContract;
    policy.replace = [&](const extensions::ReviewedPackage& review, const host::OperationPreview& preview) {
        ++submissions;
        expect(review.moduleId == first.moduleId && review.installedHash == first.packageHash &&
               review.archiveHash == next.packageHash && preview.affected.size() == 1 &&
               preview.request.mode == host::ApplyMode::WhenIdle, "replacement lost reviewed identities or impact");
        return Result<host::Execution>::failure(makeError(ErrorCode::ConfigConflict, "fixture refused replacement"));
    };
    extensions::Package protectedPackage;
    protectedPackage.moduleId = protectedId;
    protectedPackage.pluginId = "fixture.protected";
    protectedPackage.kind = "service";
    inputs->bundled = {protectedPackage};

    auto provider = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    require(provider.publish());
    std::function<Result<void>(const extensions::Package&, const QStringList&)> cleanup;
    policy.deleteLocalData = [&](const extensions::Package& current, const QStringList& configs) {
        return cleanup(current, configs);
    };
    policy.canDeleteLocalData = [&](const extensions::Package& current) {
        return Result<bool>::success(current.moduleId == first.moduleId && current.packageHash == first.packageHash);
    };
    const auto contract = workbench::workspaceExtensionsContract();
    const auto runtime = require(kernel->registerPlugin(contract.id, [](Context context) {
        return workbench::activateWorkspaceExtensions(std::move(context));
    }, contract.dependencies, contract.outputs));
    require(*wait(require(kernel->mount(runtime)).ready()));
    const auto service = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    std::shared_ptr<ui::ExtensionControls> controls;

    // 两个已安装引用与一条尚未解析的旧引用共存。
    const auto source = QStringLiteral(
        "formatVersion: 1\n"
        "modules:\n"
        "  %1: {manifest: module.json}\n"
        "  extension: {manifest: module.json}\n"
        "plugins:\n"
        "  - {id: active, plugin: %2, module: %1, config: {old-active: keep-only-in-other-workspace}}\n"
        "  - {id: off, plugin: %2, module: %1, disabled: true, config: {old-disabled: another-former-setting}}\n"
        "  - {id: absent, plugin: fixture.absent, module: extension, disabled: true, config: {key: 9007199254740993}}\n")
        .arg(first.moduleId, first.pluginId).toStdString();
    const auto target = require(loader::parseConfiguration(source));
    const auto path = directory.filePath("current.yaml");
    const auto otherPath = directory.filePath("other.yaml");
    const auto untrackedPath = directory.filePath("untracked.yaml");
    write(path, QByteArray::fromStdString(source));
    write(otherPath, QByteArray::fromStdString(source));
    write(untrackedPath, QByteArray::fromStdString(source));
    {
        auto otherWorkbench = workbench::WorkspacePurgeRegistry(QDir(extensions::Catalog::defaultRoot()).filePath("uninstall"));
        require(otherWorkbench.enter());
        require(otherWorkbench.remember(otherPath));
    }
    const auto writer = std::make_shared<Writer>(path);
    const auto workspaceHost = std::make_shared<workbench::HostWorkspace>(scheduler, kernel, owner,
        std::move(protection), fixtureLoader(kernel), workbench::HostWorkspace::Log{}, inputs->bundled,
        extensions::Language{}, std::move(policy));
    require(workspaceHost->open(target, {}, writer, require(loader::readConfigurationFile(path))));
    const auto session = workspaceHost->session();
    const auto driver = workspaceHost->driver();
    require(service.withService([&](auto& manager) { controls = manager.controls(); }));
    const auto applied = require(session->apply(require(session->preview(source))));
    expect(require(*wait(applied.settled)).outcome == loader::PlanOutcome::Applied, "fixture workspace did not start");
    require(service.withService([&](auto& instance) { instance.bindWorkspace(workspaceHost); }));
    expect(require(session->snapshot()).coordinator.running.size() == 1, "active fixture instance is missing");

    const auto stale = require(*wait(controls->preview(nextPath)));
    expect(!stale.item.pending && !stale.impactFingerprint.isEmpty() && stale.affectedInstances.size() == 1 &&
           !stale.waitingForIdle, "replacement preview did not include its impact and idle state");
    auto changed = stale;
    changed.affectedInstances.clear();
    expect(!wait(controls->installReviewed(changed))->hasValue() && submissions == 0,
           "altered affected instance list reached the host");
    const auto refreshed = require(workspaceHost->apply(target));
    expect(require(*wait(refreshed.settled)).outcome == loader::PlanOutcome::Applied &&
           refreshed.revision != applied.revision, "preview must cover the actual workspace revision");
    expect(!wait(controls->installReviewed(stale))->hasValue() &&
           !wait(controls->apply(ExtensionAction::Install, next.moduleId, nextPath, next.packageHash))->hasValue() &&
           submissions == 0, "stale or unreviewed replacement reached the host");
    const auto current = require(*wait(controls->preview(nextPath)));
    expect(!wait(controls->installReviewed(current))->hasValue() && submissions == 1 &&
           require(catalog.installed()).front().packageHash == first.packageHash,
           "host rejection must not fall back to replacing installed files");

    const auto uninstall = [&](const QString& id, const QString& digest,
                               ExtensionAction action = ExtensionAction::UninstallAndRemoveWorkspaceConfig) {
        return wait(controls->apply(action, id, {}, digest));
    };
    const auto find = [&](const QString& id) -> std::optional<ui::ExtensionItem> {
        const auto rows = require(controls->list());
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.id == id; });
        return row == rows.end() ? std::nullopt : std::optional<ui::ExtensionItem>{*row};
    };
    const auto enabled = find(first.moduleId);
    const auto genuinelyMissing = find(missingId);
    expect(enabled && enabled->instances == 2 && !enabled->missing && offersRemoval(*enabled) &&
           std::find(enabled->actions.begin(), enabled->actions.end(),
                     ExtensionAction::UninstallAndRemoveWorkspaceConfig) != enabled->actions.end(),
           "an installed mixed state must offer both uninstall policies");
    expect(genuinelyMissing && genuinelyMissing->missing && offersRemoval(*genuinelyMissing),
           "a preexisting missing reference must stay visible with an explicit removal");
    expect(!uninstall(protectedId, {})->hasValue(), "protected installation must reject removal");
    expect(!uninstall(first.moduleId, QString(64, QLatin1Char('0')))->hasValue() &&
           require(loader::readConfigurationFile(path)).text == source, "stale package review changed configuration");

    writer->fail = true;
    expect(!uninstall(first.moduleId, first.packageHash)->hasValue() &&
           require(catalog.installed()).front().packageHash == first.packageHash &&
           require(loader::readConfigurationFile(path)).text == source && find(first.moduleId)->instances == 2 &&
           require(session->snapshot()).coordinator.running.size() == 1,
           "a failed workspace save must preserve the package, references and running state");

    writer->onWrite = [&] {
        const auto repeated = controls->apply(ExtensionAction::UninstallAndRemoveWorkspaceConfig,
                                               first.moduleId, {}, first.packageHash).tryResult();
        expect(repeated && !repeated->hasValue(), "a repeated action bypassed the in-progress workspace save");
        require(catalog.install(nextPath, next.packageHash, first.moduleId, first.packageHash));
    };
    expect(!uninstall(first.moduleId, first.packageHash)->hasValue(), "concurrent catalog upgrade must invalidate removal");
    const auto installed = require(catalog.installed());
    const auto restored = require(loader::parseConfiguration(require(loader::readConfigurationFile(path)).text));
    expect(installed.size() == 1 && installed.front().packageHash == next.packageHash &&
           restored.structure().entries().count("active") && restored.structure().entries().count("off") &&
           require(session->snapshot()).coordinator.running.size() == 1,
           "catalog CAS failure must restore the saved workspace without replacing the newer package");

    // 恢复当前进程映射的版本，再执行两组卸载与重装操作。
    require(catalog.install(firstPath, first.packageHash, first.moduleId, next.packageHash));
    const auto reinstall = [&] {
        const auto review = require(*wait(controls->preview(firstPath)));
        expect(review.item.id == first.moduleId && review.sha256 == first.packageHash && review.installedHash.isEmpty(),
               "reinstall must review the same archive against an empty catalog");
        require(*wait(controls->installReviewed(review)));
    };
    const auto readTarget = [&] {
        return require(loader::parseConfiguration(require(loader::readConfigurationFile(path)).text));
    };

    require(*uninstall(first.moduleId, first.packageHash, ExtensionAction::Uninstall));
    const auto kept = readTarget();
    const auto keptCard = find(first.moduleId);
    expect(require(catalog.installed()).isEmpty() && keptCard && keptCard->missing && keptCard->instances == 2 &&
           require(session->snapshot()).coordinator.running.empty() &&
           kept.structure().entries().at("active").config == R"({"old-active":"keep-only-in-other-workspace"})" &&
           kept.structure().entries().at("off").config == R"({"old-disabled":"another-former-setting"})" &&
           require(loader::readConfigurationFile(otherPath)).text == source,
           "uninstall with configuration retention must stop the package and persist its previous settings");
    reinstall();
    const auto preserved = readTarget();
    expect(preserved.normalizedYaml() == kept.normalizedYaml() &&
           require(session->snapshot()).coordinator.running.size() == 1 && find(first.moduleId)->instances == 2,
           "reinstall after keeping configuration must revive the same workspace settings");

    require(*uninstall(first.moduleId, first.packageHash));
    const auto final = require(loader::parseConfiguration(require(loader::readConfigurationFile(path)).text));
    expect(require(catalog.installed()).isEmpty() && !find(first.moduleId) &&
           require(session->snapshot()).coordinator.running.empty() &&
           !driver->configurationDefinitions()->module(first.pluginId.toStdString()).hasValue() &&
           final.structure().entries().size() == 1 &&
           final.structure().entries().at("absent").config.find("9007199254740993") != std::string::npos &&
           !final.structure().modules().count(first.moduleId.toStdString()) &&
           require(loader::readConfigurationFile(otherPath)).text == source,
           "uninstall must remove only this workspace's owned references and release their running instance");
    expect(find(missingId) && !uninstall(missingId, first.packageHash, ExtensionAction::Uninstall)->hasValue(),
           "missing references remain visible and a stale package removal cannot delete one");
    require(*uninstall(missingId, {}, ExtensionAction::Uninstall));
    const auto cleaned = require(loader::parseConfiguration(require(loader::readConfigurationFile(path)).text));
    expect(!find(missingId) && cleaned.structure().entries().empty() && cleaned.structure().modules().empty() &&
           require(loader::readConfigurationFile(otherPath)).text == source,
           "explicit reference cleanup must persist only in the current workspace");

    reinstall();
    const auto reinstalled = find(first.moduleId);
    const auto fresh = readTarget();
    const auto& entries = fresh.structure().entries();
    const auto newEntry = entries.find(first.pluginId.toStdString());
    expect(reinstalled && reinstalled->instances == 1 && !reinstalled->missing &&
           require(session->snapshot()).coordinator.running.size() == 1 &&
           entries.size() == 1 && newEntry != entries.end() && !newEntry->second.disabled &&
           newEntry->second.config == R"({"generation":"fresh"})" && !entries.count("active") && !entries.count("off") &&
           require(loader::readConfigurationFile(otherPath)).text == source,
           "reinstalling the exact package must persist one fresh default instance without reviving old settings");

    const auto purge = ExtensionAction::UninstallAndDeleteData;
    expect(std::find(reinstalled->actions.begin(), reinstalled->actions.end(), purge) != reinstalled->actions.end(),
           "the compatible provider must offer complete data removal");
    const auto dataPath = directory.filePath("plugin-data");
    write(dataPath, "fake private plugin data");
    int cleanupCalls = 0;
    bool failCleanup = true;
    cleanup = [&](const extensions::Package& current, const QStringList& configurations) {
        expect(current.moduleId == first.moduleId && current.packageHash == first.packageHash,
               "cleanup must receive the exact reviewed package identity");
        expect(require(session->snapshot()).coordinator.running.empty(),
               "plugin cleanup must wait for workspace instances to stop");
        expect(configurations.contains(R"({"generation":"fresh"})") &&
               configurations.contains(R"({"old-disabled":"another-former-setting"})"),
               "cleanup must receive active and disabled configurations from managed workspaces");
        ++cleanupCalls;
        if (failCleanup) return Result<void>::failure(makeError(ErrorCode::ConfigIo, "fixture data is locked"));
        expect(QFile::remove(dataPath), "fixture plugin data could not be removed");
        return Result<void>::success();
    };
    {
        auto otherWorkbench = workbench::WorkspacePurgeRegistry(QDir(extensions::Catalog::defaultRoot()).filePath("uninstall"));
        require(otherWorkbench.enter());
        expect(!uninstall(first.moduleId, first.packageHash, purge)->hasValue() && cleanupCalls == 0 &&
               QFileInfo::exists(dataPath), "another workbench must prevent any removal");
    }
    expect(!uninstall(first.moduleId, next.packageHash, purge)->hasValue() && cleanupCalls == 0,
           "stale full uninstall must not invoke plugin cleanup");
    expect(!uninstall(first.moduleId, first.packageHash, purge)->hasValue() && cleanupCalls == 1 &&
           require(catalog.installed()).size() == 1 && QFileInfo::exists(dataPath) &&
           readTarget().normalizedYaml() == fresh.normalizedYaml() &&
           require(loader::readConfigurationFile(otherPath)).text == source &&
           require(session->snapshot()).coordinator.running.size() == 1,
           "cleanup failure must retain the package and restore the in-memory workspace");
    failCleanup = false;
    require(*uninstall(first.moduleId, first.packageHash, purge));
    const auto other = require(loader::parseConfiguration(require(loader::readConfigurationFile(otherPath)).text));
    expect(cleanupCalls == 2 && !QFileInfo::exists(dataPath) && require(catalog.installed()).isEmpty() &&
           readTarget().structure().entries().empty() &&
           other.structure().entries().size() == 1 && other.structure().entries().count("absent") &&
           require(loader::readConfigurationFile(untrackedPath)).text == source,
           "complete removal must delete plugin data and all managed references while preserving unrelated data");
    reinstall();
    expect(readTarget().structure().entries().at(first.pluginId.toStdString()).config == R"({"generation":"fresh"})",
           "reinstall after complete removal starts with package defaults");

    require(*wait(session->close()));
    expect(require(*wait(kernel->close())).quiescent, "the fixture kernel must shut down");
    require(provider.retire());
    require(provider.release());
    require(scheduler->close());
}

/** @brief 从空工作区走管理器的真实单包入口。业务工厂无外部服务，工作区、目录及宿主均为生产实现。 */
void verifySingle(const QString& firstPath, const QString& nextPath, const QDir& directory)
{
    const auto scheduler = std::make_shared<qt::QtScheduler>();
    const auto kernel = std::make_shared<Kernel>(scheduler);
    const auto catalog = std::make_shared<extensions::Catalog>();
    auto inputs = std::make_shared<workbench::WorkspaceInputs>();
    inputs->workbenchContract = QStringLiteral("9");
    inputs->scheduler = scheduler;
    inputs->catalog = catalog;
    inputs->closing = [] { return false; };
    inputs->selected = [] { return QString{}; };
    inputs->requested = [] { return Result<QString>::success({}); };
    auto provider = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    require(provider.publish());
    const auto contract = workbench::workspaceExtensionsContract();
    const auto runtime = require(kernel->registerPlugin(contract.id, [](Context context) {
        return workbench::activateWorkspaceExtensions(std::move(context));
    }, contract.dependencies, contract.outputs));
    require(*wait(require(kernel->mount(runtime)).ready()));
    const auto service = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    const auto path = directory.filePath("single.yaml");
    const auto workspace = emptyWorkspace(kernel, catalog, *inputs, path);
    std::shared_ptr<ui::ExtensionControls> controls;
    require(service.withService([&](auto& manager) {
        manager.bindWorkspace(workspace);
        controls = manager.controls();
    }));
    const auto review = [&](const QString& file) { return require(*wait(controls->preview(file))); };
    const auto first = review(firstPath);
    const auto id = first.item.id;
    const auto inspect = [&] {
        const auto inventory = require(workspace->inventory());
        return inventory.states.at(id);
    };
    const auto card = [&] {
        const auto items = require(controls->list());
        expect(items.size() == 1 && items.front().id == id, "inventory must show this module exactly once");
        return items.front();
    };
    const auto commit = [&](const ui::ExtensionPreview& item) { require(*wait(controls->installReviewed(item))); };
    const auto apply = [&](ExtensionAction action, const QString& digest) {
        require(*wait(controls->apply(action, id, {}, digest)));
    };
    expect(!first.item.pending && first.installedHash.isEmpty() && require(catalog->installed()).isEmpty(),
           "preview or cancellation may not change the catalog");
    commit(first);
    const auto current = inspect();
    expect(!card().pending && current.configured == 1 && current.runningVersion == first.item.version.toStdString(),
           "first activation of a restart-only package should run immediately");
    expect(!wait(controls->installReviewed(first))->hasValue(), "a stale fresh-install confirmation was accepted");
    apply(ExtensionAction::Disable, first.sha256);
    commit(review(firstPath));
    expect(!card().pending && inspect().enablement == host::Enablement::Disabled &&
           inspect().configured == 1 && !inspect().runningVersion, "same-archive reinstall must keep disabled state");
    apply(ExtensionAction::Enable, first.sha256);
    expect(!card().pending && inspect().runningVersion == current.runningVersion, "re-enable should use resident code");

    const auto damaged = directory.filePath("damaged.pluginpkg");
    write(damaged, "invalid package");
    expect(!wait(controls->preview(damaged))->hasValue() && inspect().installedHash == current.installedHash,
           "damaged package changed the installed selection");
    const auto update = review(nextPath);
    expect(update.installedHash == first.sha256 && update.impactFingerprint.isEmpty(),
           "restart-only update must bind the previous package without requesting live replacement");
    expect(update.item.pending && !update.item.state.isEmpty(), "the update preview did not disclose the required restart");
    auto outdated = update;
    outdated.item.pending = false;
    expect(!wait(controls->installReviewed(outdated))->hasValue() && inspect().installedHash == current.installedHash,
           "changed application mode must be reviewed again");
    auto altered = update;
    altered.path = damaged;
    expect(!wait(controls->installReviewed(altered))->hasValue() && inspect().runningVersion == current.runningVersion,
           "changed archive replaced a running plugin");
    commit(update);
    const auto staged = inspect();
    expect(card().pending && staged.update == host::UpdateState::RestartRequired &&
           staged.installedVersion == update.item.version.toStdString() && staged.nextVersion == staged.installedVersion &&
           staged.runningVersion == current.runningVersion && staged.configured == 1, "pending update lost the running version");
    expect(!wait(controls->installReviewed(update))->hasValue(), "an outdated update confirmation was accepted");
    const auto restore = review(firstPath);
    commit(restore);
    expect(!restore.item.pending && !card().pending && inspect().runningVersion == current.runningVersion &&
           inspect().installedVersion == current.installedVersion && !inspect().nextVersion,
           "reselecting the running package should cancel the need to restart");
    apply(ExtensionAction::Uninstall, first.sha256);
    expect(card().missing && !card().pending && offersRemoval(card()) && require(catalog->installed()).isEmpty(),
           "uninstall keeping settings must allow reference removal without restarting");
    const auto newer = review(nextPath);
    expect(newer.installedHash.isEmpty() && newer.item.pending, "a new package must still account for the old resident");
    commit(newer);
    const auto pending = card();
    expect(inspect().unavailable && !inspect().missingFile && pending.pending && !pending.missing &&
           pending.packageHash == newer.sha256 && pending.instances == 1 &&
           std::find(pending.actions.begin(), pending.actions.end(), ExtensionAction::Restart) != pending.actions.end(),
           "an unavailable prior generation must not hide the installed restart target");
    const auto manifest = require(catalog->installed()).first().manifestPath;
    const auto backup = manifest + ".held";
    expect(QFile::rename(manifest, backup), "cannot temporarily move the fixture manifest");
    const auto broken = card();
    expect(QFile::rename(backup, manifest), "cannot restore the fixture manifest");
    expect(broken.missing && !broken.pending &&
           std::find(broken.actions.begin(), broken.actions.end(), ExtensionAction::Restart) == broken.actions.end(),
           "a missing target file requires repair even with an older image resident");
    expect(!card().missing && card().pending, "restoring the file should reveal the existing restart plan");
    apply(ExtensionAction::Uninstall, newer.sha256);
    expect(card().missing && !card().pending && card().instances == 1, "removing the pending package must retain settings");
    apply(ExtensionAction::Uninstall, {});
    expect(require(controls->list()).empty() && require(loader::parseConfiguration(
        require(loader::readConfigurationFile(path)).text)).structure().entries().empty(),
        "reference cleanup left a card or workspace configuration");
    commit(review(firstPath));
    expect(!card().pending && inspect().configured == 1 && inspect().runningVersion == current.runningVersion,
           "reinstalling after cleanup must reuse the actual resident version");
    apply(ExtensionAction::UninstallAndRemoveWorkspaceConfig, first.sha256);
    expect(require(controls->list()).empty() && require(catalog->installed()).isEmpty(),
           "clear-settings uninstall left visible inventory");
    const auto reinstallDifferent = review(nextPath);
    expect(reinstallDifferent.installedHash.isEmpty() && reinstallDifferent.item.pending,
           "a different resident image still matters after uninstalling the package");
    require(*wait(workspace->session()->close()));
    expect(require(*wait(kernel->close())).quiescent, "single-package kernel must close cleanly");
    require(provider.retire());
    require(provider.release());
    require(scheduler->close());
}
}

/** @brief 在隔离用户目录中创建双版本包并执行回归测试。 */
int main(int argc, char** argv)
{
    const QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        const bool single = args.size() == 6 && args.last() == "--single";
        expect(single || args.size() == 5, "missing native fixture libraries or package writer");
        auto profile = isolatedProfile(QStringLiteral("LoomWorkspaceUninstall-"));
        QTemporaryDir stage;
        expect(stage.isValid(), "cannot create uninstall fixture directory");
        const QDir directory(stage.path());
        const auto first = package(args, directory, 3, single);
        const auto next = package(args, directory, 4, single);
        if (single) verifySingle(first, next, directory);
        else verify(first, next, directory);
        removeProfile(profile);
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
