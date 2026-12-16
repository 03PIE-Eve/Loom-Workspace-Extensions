/** @file workspace_uninstall_test.cpp
 * @brief 验证工作区安装审阅、混合启用状态、卸载与回滚。
 */
#include "workspace_extensions.hpp"
#include "workspace_test_support.hpp"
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
QString package(const QStringList& args, const QDir& directory, int library)
{
    const auto metadata = directory.filePath("fixture.json");
    write(metadata, R"({"formatVersion":2,"kind":"business","name":"Uninstall fixture","publisher":"Test","lifecycle":"replaceWhenIdle","defaultConfig":{"generation":"fresh"}})");
    const auto output = directory.filePath(QStringLiteral("fixture-%1.pluginpkg").arg(library));
    QProcess cmake;
    cmake.start(args[1], {"-DWORKBENCH_CONTRACT=1", "-DWORKBENCH_VERSION=0.3.1",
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
    ui::ExtensionImpact impact{QStringLiteral("active-revision-1"), {QStringLiteral("active")}, true};
    int submissions = 0;
    inputs->previewInstalled = [&](const QString& id, const QString& archive) {
        expect(id == first.moduleId && archive == next.packageHash, "unexpected replacement preview identity");
        return Result<ui::ExtensionImpact>::success(impact);
    };
    inputs->replaceInstalled = [&](const extensions::ReviewedPackage& review, const QString& fingerprint) {
        ++submissions;
        expect(review.moduleId == first.moduleId && review.installedHash == first.packageHash &&
               review.archiveHash == next.packageHash && fingerprint == impact.fingerprint,
               "replacement lost reviewed identities or impact");
        return failedTask(makeError(ErrorCode::ConfigConflict, "fixture refused replacement"));
    };
    const auto load = [kernel](const extensions::Package& package, extensions::ExtensionSource) {
        auto runtime = kernel->registerPlugin(package.pluginId.toStdString(), [](Context) { return completedTask(); });
        if (!runtime.hasValue()) return Result<workbench::LoadedWorkspaceRuntime>::failure(runtime.error());
        return Result<workbench::LoadedWorkspaceRuntime>::success({std::move(runtime).value(), {}});
    };
    extensions::Package protectedPackage;
    protectedPackage.moduleId = protectedId;
    protectedPackage.pluginId = "fixture.protected";
    protectedPackage.kind = "service";
    inputs->bundled = {protectedPackage};

    auto provider = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    require(provider.publish());
    auto dataUninstall = std::make_shared<workbench::WorkspacePluginDataUninstall>();
    dataUninstall->canDeleteLocalData = [&](const extensions::Package& current) {
        return Result<bool>::success(current.moduleId == first.moduleId && current.packageHash == first.packageHash);
    };
    auto purgeProvider = require(kernel->services().stage({workbench::workspaceDataUninstallKey}, dataUninstall));
    require(purgeProvider.publish());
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
    const auto workspaceHost = std::make_shared<workbench::HostWorkspace>(scheduler, kernel, inputs->catalog,
                                                                            std::move(protection), load,
                                                                            workbench::HostWorkspace::Log{}, inputs->bundled);
    require(workspaceHost->open(target, {}, writer, require(loader::readConfigurationFile(path))));
    const auto session = workspaceHost->session();
    const auto driver = workspaceHost->driver();
    require(service.withService([&](auto& manager) { controls = manager.controls(); }));
    const auto applied = require(session->apply(require(session->preview(source))));
    expect(require(*wait(applied.settled)).outcome == loader::PlanOutcome::Applied, "fixture workspace did not start");
    require(service.withService([&](auto& instance) { instance.bindWorkspace(workspaceHost); }));
    expect(require(session->snapshot()).coordinator.running.size() == 1, "active fixture instance is missing");

    const auto stale = require(*wait(controls->preview(nextPath)));
    expect(stale.impactFingerprint == impact.fingerprint && stale.affectedInstances == impact.instances &&
           stale.waitingForIdle, "replacement preview did not include its impact and idle state");
    auto changed = stale;
    changed.affectedInstances.clear();
    expect(!wait(controls->installReviewed(changed))->hasValue() && submissions == 0,
           "altered affected instance list reached the host");
    impact.fingerprint = QStringLiteral("active-revision-2");
    expect(!wait(controls->installReviewed(stale))->hasValue() &&
           !wait(controls->apply(ExtensionAction::Install, next.moduleId, nextPath, next.packageHash))->hasValue() &&
           submissions == 0, "stale or unreviewed replacement reached the host");
    const auto current = require(*wait(controls->preview(nextPath)));
    impact.waitingForIdle = false;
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
    dataUninstall->deleteLocalData = [&](const extensions::Package& current, const QStringList& configurations) {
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
    require(purgeProvider.retire());
    require(purgeProvider.release());
    require(scheduler->close());
}
}

/** @brief 在隔离用户目录中创建双版本包并执行回归测试。 */
int main(int argc, char** argv)
{
    const QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        expect(args.size() == 5, "missing native fixture libraries or package writer");
        auto profile = isolatedProfile(QStringLiteral("LoomWorkspaceUninstall-"));
        QTemporaryDir stage;
        expect(stage.isValid(), "cannot create uninstall fixture directory");
        const QDir directory(stage.path());
        verify(package(args, directory, 3), package(args, directory, 4), directory);
        removeProfile(profile);
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
