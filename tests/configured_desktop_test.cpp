/** @file configured_desktop_test.cpp
 * @brief 以宿主注入的目录验证可配置桌面和当前管理服务契约。
 */
#include "workspace_host_fixture.hpp"
#include "github_account_service.hpp"

#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/module/qt_plugin.hpp>
#include <QFile>
#include <QPluginLoader>
#include <QProcess>
#include <QTemporaryDir>
#include <QUuid>
#include <algorithm>
#include <iostream>

namespace {
using namespace plugin_runtime;
using namespace workspace_test;
using ui::ExtensionAction;
constexpr char workbenchContract[] = "2";

/** @brief 检查默认桌面选择、语言覆盖和安装审阅约束。 */
void verify(module::IQtPluginV1& factory, const QString& packagePath, const QString& undeclaredPath, bool hasDefault)
{
    const QString configured = QStringLiteral("org.example.configured.desktop");
    const QString external = QStringLiteral("org.example.external.desktop");
    const QStringList categories{QStringLiteral("Test desktop")};
    std::unique_ptr<QObject> object(factory.create(factory.pluginIds().front()));
    auto* manager = qobject_cast<module::IQtInstanceV1*>(object.get());
    expect(manager != nullptr, "the workspace plugin must create a management instance");

    auto scheduler = std::make_shared<qt::QtScheduler>();
    auto kernel = std::make_shared<Kernel>(scheduler);
    auto inputs = std::make_shared<workbench::WorkspaceInputs>();
    QTemporaryDir workspaceDirectory;
    expect(workspaceDirectory.isValid(), "workspace directory unavailable");
    const auto hostCatalog = std::make_shared<extensions::Catalog>();
    inputs->catalog = hostCatalog;
    bool readablePreference = false;
    bool writablePreference = true;
    QString requested;
    int selections = 0;
    inputs->scheduler = scheduler;
    inputs->closing = [] { return false; };
    inputs->workbenchContract = QLatin1String(workbenchContract);
    inputs->selected = [external] { return external; };
    inputs->requested = [&] {
        return readablePreference ? Result<QString>::success(requested) :
            Result<QString>::failure(makeError(ErrorCode::ConfigIo, "test unreadable preference"));
    };
    inputs->select = [&](QString module) {
        if (!writablePreference)
            return Result<void>::failure(makeError(ErrorCode::ConfigIo, "test unwritable preference"));
        requested = module;
        ++selections;
        return Result<void>::success();
    };
#ifdef Q_OS_WIN
    if (hasDefault)
        inputs->githubOAuthClientId = QStringLiteral("test-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
#endif
    if (hasDefault) {
        extensions::Package desktop;
        desktop.moduleId = configured;
        desktop.pluginId = QStringLiteral("configured.desktop");
        desktop.kind = QStringLiteral("desktop");
        desktop.name = QStringLiteral("Configured desktop");
        desktop.description = QStringLiteral("Description from the package");
        desktop.readme = QStringLiteral("# Package desktop documentation");
        desktop.categories = categories;
        inputs->bundled.push_back(desktop);
    }

    auto inputProvider = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    require(inputProvider.publish());
    const auto contract = workbench::workspaceExtensionsContract();
    const auto runtime = require(kernel->registerPlugin(contract.id,
        [manager](Context context) { return manager->activate(std::move(context)); },
        contract.dependencies, contract.outputs));
    const auto running = require(kernel->mount(runtime));
    require(*wait(running.ready()));
    const auto service = require(kernel->services().find<workbench::ExtensionControlsHandle>({workbench::extensionsService}));
    workbench::ExtensionControlsHandle controls;
    require(service.withService([&](const auto& handle) { controls = handle; }));

    const auto workspace = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    workbench::WorkspacePolicy policy;
    policy.releaseDesktop = [&](const QString& id) {
        if (requested != id) return Result<void>::success();
        if (!hasDefault) return Result<void>::failure(makeError(ErrorCode::ConfigConflict, "no desktop fallback"));
        return inputs->select(configured);
    };
    const auto workspaceHost = emptyWorkspace(kernel, hostCatalog, *inputs, workspaceDirectory.filePath("desktop.yaml"),
                                              std::move(policy));
    require(workspace.withService([&](auto& session) {
        session.bindWorkspace(workspaceHost);
        auto* account = dynamic_cast<workbench::GitHubAccountService*>(&session);
        using State = workbench::GitHubAccountStatus::State;
        const auto expected = inputs->githubOAuthClientId.isEmpty() ? State::Unavailable : State::Disconnected;
        expect(account && account->gitHubAccountStatus().state == expected,
               "the loaded extension must use the GitHub Client ID supplied by the host");
    }));

    auto rows = require(controls->list());
    if (hasDefault) {
        expect(rows.size() == 1, "discover the configured desktop without a fixed module ID");
        expect(rows[0].id == configured && rows[0].kind == ui::ExtensionKind::Desktop && rows[0].builtin &&
            rows[0].defaultOnNextLaunch, "use the configured desktop when no preference can be read");
        expect(rows[0].name == "Configured desktop" && rows[0].description == "Description from the package" &&
            rows[0].readme == "# Package desktop documentation" && rows[0].categories.size() == 1 &&
            rows[0].categories.front() == categories.front(),
            "preserve the configured desktop package presentation");
        require(workspace.withService([&](auto& session) {
            session.setActiveLanguage({"fr", "org.example.french", {}, {{configured, QJsonObject{
                {"metadata.name", "Bureau de test"}, {"metadata.category.Test desktop", "Bureau"}}}}});
        }));
        const auto translated = require(controls->list()).front();
        expect(translated.name == "Bureau de test" && translated.categories.front() == "Bureau" &&
               translated.readme == rows.front().readme, "translate package presentation by module ID with package defaults");
    } else {
        expect(rows.empty(), "an isolated workspace must not fabricate a default desktop");
    }

    readablePreference = true;
    requested = external;
    if (hasDefault) {
        const auto options = require(controls->list()).front().actions;
        expect(std::find(options.begin(), options.end(), ExtensionAction::UseDesktop) != options.end(),
               "offer selecting the configured desktop");
        require(*wait(controls->apply(ExtensionAction::UseDesktop, configured, {}, {})));
        expect(requested == configured && selections == 1, "select the configured desktop by its module identity");
    }

    expect(!wait(controls->preview(undeclaredPath))->hasValue(),
           "a full desktop must declare its workbench contract before installation");
    const auto review = require(*wait(controls->preview(packagePath)));
    require(*wait(controls->installReviewed(review)));
    requested = review.item.id;
    const auto uninstall = [&](const QString& digest) {
        return wait(controls->apply(ExtensionAction::Uninstall, review.item.id, {}, digest));
    };
    if (hasDefault) {
        expect(!uninstall(QStringLiteral("old hash"))->hasValue() && requested == review.item.id,
               "stale uninstall must preserve the requested desktop");
        writablePreference = false;
        expect(!uninstall(review.sha256)->hasValue() && requested == review.item.id,
               "a failed preference write must preserve the requested desktop package");
        writablePreference = true;
    }
    const auto removed = uninstall(review.sha256);
    if (hasDefault) {
        require(*removed);
        expect(requested == configured && selections == 2, "reset a removed requested desktop to the configured fallback");
    } else {
        expect(!removed->hasValue() && requested == review.item.id && selections == 0,
               "do not orphan the requested desktop when the host config has no fallback");
        requested.clear();
        require(*uninstall(review.sha256));
    }

    require(*wait(workspaceHost->session()->close()));
    expect(require(*wait(kernel->close())).quiescent, "the workspace extension instance must shut down");
    require(inputProvider.retire());
    require(inputProvider.release());
    require(scheduler->close());
}

/** @brief 打包声明契约和未声明契约的两种桌面测试数据。 */
void run(const QStringList& args)
{
    expect(args.size() == 5, "missing packaged-test inputs");
    auto profile = isolatedProfile(QStringLiteral("PluginRuntimeConfiguredDesktop-"));
    QTemporaryDir temp;
    expect(temp.isValid(), "cannot make the desktop package fixture directory");
    const auto package = temp.filePath("desktop.pluginpkg");
    const auto undeclared = temp.filePath("desktop-undeclared.pluginpkg");
    QFile descriptor(temp.filePath("package.json"));
    expect(descriptor.open(QIODevice::WriteOnly) && descriptor.write(R"({"formatVersion":2,"kind":"desktop","name":"Test desktop","publisher":"Test"})") > 0,
           "cannot write the full-desktop descriptor fixture");
    descriptor.close();
    const auto write = [&](const QString& output, bool declareContract) {
        QStringList arguments{QStringLiteral("-DPACKAGE_JSON=") + descriptor.fileName(),
                              QStringLiteral("-DLIBRARY=") + args[4], QStringLiteral("-DOUTPUT=") + output};
        if (declareContract)
            arguments << QStringLiteral("-DWORKBENCH_VERSION=0.3.1")
                      << (QStringLiteral("-DWORKBENCH_CONTRACT=") + QLatin1String(workbenchContract));
        arguments << QStringLiteral("-P") << args[3];
        QProcess writer;
        writer.start(args[2], arguments);
        expect(writer.waitForFinished(30000), "desktop fixture packaging timed out");
        if (writer.exitStatus() != QProcess::NormalExit || writer.exitCode() != 0)
            throw std::runtime_error(writer.readAllStandardError().toStdString());
    };
    write(package, true);
    write(undeclared, false);

    QPluginLoader plugin(args[1]);
    auto* factory = qobject_cast<module::IQtPluginV1*>(plugin.instance());
    expect(factory != nullptr && factory->pluginIds().size() == 1, "cannot load the actual extension service module");
    verify(*factory, package, undeclared, true);
    verify(*factory, package, undeclared, false);
    removeProfile(profile);
}
}

/** @brief 在独立用户目录执行动态管理器测试。 */
int main(int argc, char** argv)
{
    const QCoreApplication application(argc, argv);
    try { run(application.arguments()); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
