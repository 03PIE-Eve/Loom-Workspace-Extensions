/** @file workspace_online_test.cpp
 * @brief 使用隔离用户目录和受控发行响应测试管理器生命周期与事务边界。
 */
#include "github_releases.hpp"
#include "workspace_extensions.hpp"
#include "workspace_host_fixture.hpp"

#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/host/workspace.hpp>
#include <plugin_runtime/loader/qt_store.hpp>
#include <plugin_runtime/loader/session.hpp>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <algorithm>
#include <atomic>
#include <iostream>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {
using namespace plugin_runtime;
using namespace workspace_test;

const QString moduleId = QStringLiteral("org.example.language.fixture");
const QString repository = QStringLiteral("https://github.com/Example/Language");
const QString otherRepository = QStringLiteral("https://github.com/Other/Language");
const QString businessModuleId = QStringLiteral("org.pluginruntime.test.legacy");
const QString businessRepository = QStringLiteral("https://github.com/Example/Business");
const QString foreignBusinessRepository = QStringLiteral("https://github.com/Other/Business");
const QString platformRepository = QStringLiteral("https://github.com/example/Platform");
const qint64 platformRepositoryId = 4567;
const QString productId = QStringLiteral("a737a890-efad-457a-9955-47b9a18ded4e");
const QString workbenchVersion = QStringLiteral("0.3.1");
const QString currentPlatformNotes = QStringLiteral("## Platform 0.3.1\n\n- Current Workbench changes.");
const QString candidatePlatformNotes = QStringLiteral("## Platform 0.4.0\n\n- New Workbench changes.");
const QByteArray installer = "PluginRuntime installer download fixture\n";

/** @brief 计算归档内容的十六进制摘要。 */
QString sha256(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/** @brief 读取完整的预置归档内容。 */
QByteArray read(const QString& path)
{
    QFile file(path);
    expect(file.open(QIODevice::ReadOnly), "cannot read testing package or staged download");
    const auto data = file.readAll();
    expect(file.error() == QFileDevice::NoError, "could not read all fixture bytes");
    return data;
}

/** @brief 写入测试文件并检查短写。 */
void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    expect(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "cannot write package fixture");
}

/** @brief 调用 SDK 提供的打包程序并返回生成内容。 */
QByteArray pack(const QStringList& args, const QString& descriptor, const QString& package, QStringList options = {})
{
    options << QStringLiteral("-DPACKAGE_JSON=") + descriptor << QStringLiteral("-DOUTPUT=") + package
            << QStringLiteral("-P") << args[2];
    QProcess writer;
    writer.start(args[1], options);
    expect(writer.waitForFinished(30000), "fixture packaging timed out");
    if (writer.exitStatus() != QProcess::NormalExit || writer.exitCode() != 0)
        throw std::runtime_error(writer.readAllStandardError().toStdString());
    return read(package);
}

/** @brief 生成可选带发行来源的语言包。 */
QByteArray languagePackage(const QStringList& args, const QDir& directory, const QString& version, bool withSource = true)
{
    const auto descriptor = directory.filePath("language-fixture.json");
    const auto package = directory.filePath(version + ".pluginpkg");
    const auto message = QStringLiteral("Language version %1").arg(version);
    write(directory.filePath("l10n.fixture.json"), QJsonDocument(QJsonObject{{"hello", message}}).toJson());
    QJsonObject manifest{
        {"formatVersion", 1}, {"kind", "language"}, {"name", "Fixture language"}, {"publisher", "Test"},
        {"locale", "fr"}, {"moduleId", moduleId}, {"version", version},
        {"translations", QJsonArray{QJsonObject{{"id", "org.example.presentation"}, {"path", "l10n.fixture.json"}}}}
    };
    if (withSource) manifest.insert("updateSource", QJsonObject{{"repository", repository}, {"repositoryId", 4242}});
    write(descriptor, QJsonDocument(manifest).toJson());
    return pack(args, descriptor, package);
}

/** @brief 预装角色的当前记录与更新归档。 */
struct BundleFixture {
    extensions::Package current;
    QString nextVersion;
    QByteArray archive;
};

/** @brief 构造带受信来源的预装角色候选。 */
BundleFixture bundledPackage(const QStringList& args, const QDir& directory, const QString& library,
                             const QString& origin, int repositoryId, bool withMessages)
{
    const auto descriptor = directory.filePath("bundled-fixture.json");
    const auto messages = directory.filePath("messages.en.json");
    const auto package = directory.filePath("bundled.pluginpkg");
    write(descriptor, QJsonDocument(QJsonObject{{"formatVersion", 2}, {"kind", "service"},
        {"name", "Fixture service"}, {"publisher", "Test"},
        {"updateSource", QJsonObject{{"repository", origin}, {"repositoryId", repositoryId}}}
    }).toJson());
    QStringList options{QStringLiteral("-DLIBRARY=") + library,
        QStringLiteral("-DWORKBENCH_VERSION=") + workbenchVersion, QStringLiteral("-DWORKBENCH_CONTRACT=1")};
    write(messages, R"({"fixture.hello":"Test service"})");
    options << QStringLiteral("-DMESSAGES=") + messages;
    auto bytes = pack(args, descriptor, package, options);
    auto installed = require(extensions::Catalog::previewBundled(package));
    if (!withMessages) {
        options.removeLast();
        bytes = pack(args, descriptor, package, options);
    }
    const auto version = installed.version;
    installed.version = QStringLiteral("0.0.0");
    installed.packageHash = QString(64, QLatin1Char('a'));
    return {std::move(installed), version, std::move(bytes)};
}

/** @brief 首次确认更新源所需的业务包样本。 */
struct BusinessFixture {
    QByteArray legacy, next, foreign;
};

/** @brief 为同一模块构造不同来源的双版本归档。 */
BusinessFixture businessPackages(const QStringList& args, const QDir& directory)
{
    const auto build = [&](const QString& library, const QString& file, const QString& origin = {}, int originId = 0) {
        const auto descriptor = directory.filePath(QStringLiteral("business-fixture.json"));
        QJsonObject package{{"formatVersion", 2}, {"kind", "business"}, {"name", "Business fixture"}, {"publisher", "Test"}};
        QStringList options{QStringLiteral("-DLIBRARY=") + library};
        options << QStringLiteral("-DWORKBENCH_VERSION=") + workbenchVersion << QStringLiteral("-DWORKBENCH_CONTRACT=1");
        if (!origin.isEmpty())
            package.insert("updateSource", QJsonObject{{"repository", origin}, {"repositoryId", originId}});
        write(descriptor, QJsonDocument(package).toJson());
        return pack(args, descriptor, directory.filePath(file), options);
    };
    return {build(args[6], QStringLiteral("legacy-business.pluginpkg")),
            build(args[7], QStringLiteral("next-business.pluginpkg"), businessRepository, 5042),
            build(args[7], QStringLiteral("foreign-business.pluginpkg"), foreignBusinessRepository, 5043)};
}

/** @brief 以确定性响应模拟仓库、发行与资产下载。 */
class GitHubFixture {
public:
    /** @brief 创建空的模拟仓库。 */
    GitHubFixture() = default;
    /** @brief 按包声明加入发行来源与下载资产。 */
    void publish(const extensions::Package& package, const QByteArray& bytes)
    {
        const auto& origin = *package.updateSource;
        addRepository(origin.repository, static_cast<int>(origin.repositoryId));
        const auto candidate = addPackage(origin.repository, package.version, "fixture.pluginpkg", bytes,
            {{"moduleId", package.moduleId}, {"workbenchVersion", workbenchVersion},
             {"workbenchContract", "1"}, {"platform", "windows-x64"}});
        addJson(api(origin.repository) + "/releases", QJsonDocument(QJsonArray{candidate}));
    }
    /** @brief 预置多种来源、身份冲突和平台候选。 */
    GitHubFixture(const QByteArray& first, const QByteArray& next, const QByteArray& legacy,
                  const BundleFixture& bundle, const BundleFixture& parallel, const BundleFixture& incomplete,
                  const BusinessFixture& business)
    {
        addRepository(repository, 4242);
        const auto v1 = addLanguage(repository, "1.0.0", first, "0.3.0", "1");
        const auto v2 = addLanguage(repository, "1.1.0", next, "0.3.2", "1");
        const auto wrong = addLanguage(repository, "1.2.0", next, "0.3.1", "2");
        const auto legacyRelease = release("v0.9.0", {addAsset(repository, "v0.9.0", "language.pluginpkg", legacy)});
        addJson(api(repository) + "/releases/tags/v0.9.0", QJsonDocument(legacyRelease));
        addJson(api(repository) + "/releases", QJsonDocument(QJsonArray{wrong, v2, v1, legacyRelease}));

        addRepository(otherRepository, 4343);
        const auto foreign = addLanguage(otherRepository, "1.1.0", next, "0.3.2", "1");
        addJson(api(otherRepository) + "/releases", QJsonDocument(QJsonArray{foreign}));

        const QJsonObject native{{"moduleId", businessModuleId}, {"workbenchVersion", workbenchVersion},
                                 {"workbenchContract", "1"}, {"platform", "windows-x64"}};
        addRepository(businessRepository, 5042);
        const auto oldBusiness = release("v1.0.0", {addAsset(businessRepository, "v1.0.0", "business.pluginpkg", business.legacy)});
        addJson(api(businessRepository) + "/releases/tags/v1.0.0", QJsonDocument(oldBusiness));
        const auto nextBusiness = addPackage(businessRepository, "1.1.0", "business.pluginpkg", business.next, native);
        addJson(api(businessRepository) + "/releases", QJsonDocument(QJsonArray{nextBusiness, oldBusiness}));
        addRepository(foreignBusinessRepository, 5043);
        const auto differentOld = release("v1.0.0", {addAsset(foreignBusinessRepository, "v1.0.0", "business.pluginpkg",
                                                             QByteArray("Different bytes at the same release tag."))});
        addJson(api(foreignBusinessRepository) + "/releases/tags/v1.0.0", QJsonDocument(differentOld));
        const auto foreignBusiness = addPackage(foreignBusinessRepository, "1.1.0", "business.pluginpkg", business.foreign, native);
        addJson(api(foreignBusinessRepository) + "/releases", QJsonDocument(QJsonArray{foreignBusiness, differentOld}));

        addRepository(platformRepository, static_cast<int>(platformRepositoryId));
        const auto currentTag = QStringLiteral("v") + workbenchVersion;
        const auto currentPlatform = addPlatform(workbenchVersion, currentPlatformNotes);
        addJson(api(platformRepository) + "/releases/tags/" + currentTag, QJsonDocument(currentPlatform));
        addJson(api(platformRepository) + "/releases",
            QJsonDocument(QJsonArray{addPlatform("0.4.0", candidatePlatformNotes), currentPlatform}));

        for (const auto* fixture : {&bundle, &parallel, &incomplete}) {
            const auto& origin = fixture->current.updateSource.value();
            addRepository(origin.repository, static_cast<int>(origin.repositoryId));
            const auto candidate = addPackage(origin.repository, fixture->nextVersion, "bundled.pluginpkg", fixture->archive,
                {{"moduleId", fixture->current.moduleId}, {"workbenchVersion", workbenchVersion},
                 {"workbenchContract", "1"}, {"platform", "windows-x64"}});
            addJson(api(origin.repository) + "/releases", QJsonDocument(QJsonArray{candidate}));
        }
        heldArchive_ = bundle.current.updateSource->repository + "/releases/download/v" + bundle.nextVersion + "/bundled.pluginpkg";
    }

    /** @brief 提供用于测试请求、取消和进度的传输入口。 */
    github::HttpGet transport()
    {
        return [this](const QUrl& url, const QByteArray& accept, qint64, const github::Cancelled& stop,
                      const github::Receive& receive, const QByteArray&) -> Result<github::HttpResponse> {
            using Output = Result<github::HttpResponse>;
            const auto key = url.toString(QUrl::FullyEncoded);
            const auto path = key.section(QLatin1Char('?'), 0, 0);
            if (path.startsWith(api(platformRepository), Qt::CaseInsensitive)) ++platformMetadataRequests;
            const auto response = routes_.constFind(url.host() == QStringLiteral("api.github.com") ? path.toLower() : path);
            if (response == routes_.cend()) {
                github::HttpResponse missing;
                missing.status = 404;
                return Output::success(missing);
            }
            auto bytes = *response;
            if (key == heldArchive_ && holdBundle) {
                bundleStarted = true;
                while (holdBundle && !(stop && stop())) QThread::msleep(1);
            }
            if (corruptUpdate && key == repository + "/releases/download/v1.1.0/language.pluginpkg")
                bytes[0] = static_cast<char>(bytes.at(0) ^ 1);
            const int chunkSize = accept == "application/octet-stream" ? (bytes.size() + 1) / 2 : bytes.size();
            for (int offset = 0; offset < bytes.size(); offset += chunkSize) {
                if (stop && stop()) return Output::failure(makeError(ErrorCode::OperationCancelled, "cancelled fixture"));
                const auto received = receive(bytes.mid(offset, chunkSize));
                if (!received.hasValue()) return Output::failure(received.error());
            }
            github::HttpResponse ok;
            ok.status = 200;
            return Output::success(ok);
        };
    }

    std::atomic_bool corruptUpdate{false};
    std::atomic_bool holdBundle{false};
    std::atomic_bool bundleStarted{false};
    std::atomic_int platformMetadataRequests{0};

private:
    /** @brief 构造仓库的 API 地址。 */
    static QString api(const QString& repo)
    {
        return QStringLiteral("https://api.github.com/repos/") + repo.mid(QStringLiteral("https://github.com/").size());
    }

    /** @brief 拼装带版本标记、资产和变更说明的发行响应。 */
    static QJsonObject release(const QString& tag, const QJsonArray& assets, const QString& markdown = {})
    {
        return {{"tag_name", tag}, {"draft", false}, {"prerelease", false}, {"immutable", true},
                {"body", markdown}, {"assets", assets}};
    }

    /** @brief 为指定地址登记 JSON 响应。 */
    void addJson(const QString& endpoint, const QJsonDocument& json)
    {
        routes_.insert(endpoint.toLower(), json.toJson(QJsonDocument::Compact));
    }

    /** @brief 固定测试仓库的数字身份。 */
    void addRepository(const QString& repo, int id)
    {
        addJson(api(repo), QJsonDocument(QJsonObject{
            {"id", id}, {"full_name", repo.mid(QStringLiteral("https://github.com/").size())},
            {"private", false}, {"visibility", "public"}, {"stargazers_count", id + 1}
        }));
    }

    /** @brief 返回已登记资产的元数据。 */
    QJsonObject addAsset(const QString& repo, const QString& tag, const QString& name, const QByteArray& bytes)
    {
        const auto url = repo + "/releases/download/" + tag + '/' + name;
        routes_.insert(url, bytes);
        return {{"name", name}, {"state", "uploaded"}, {"size", bytes.size()},
                {"digest", QStringLiteral("sha256:") + sha256(bytes)}, {"browser_download_url", url}};
    }

    /** @brief 创建指定工作台版本的语言包发行记录。 */
    QJsonObject addLanguage(const QString& repo, const QString& version, const QByteArray& bytes,
                            const QString& sdkVersion, const QString& contract)
    {
        return addPackage(repo, version, "language.pluginpkg", bytes, {{"moduleId", moduleId},
            {"workbenchVersion", sdkVersion}, {"workbenchContract", contract}, {"platform", "any"}});
    }

    /** @brief 创建带安装器的平台发行记录。 */
    QJsonObject addPlatform(const QString& version, const QString& notes)
    {
        const auto tag = QStringLiteral("v") + version;
        const QJsonObject manifest{{"schemaVersion", 1}, {"productId", productId}, {"version", version},
            {"platform", "windows-x64"}, {"kind", "installer"},
            {"asset", QJsonObject{{"size", installer.size()}, {"sha256", sha256(installer)}}}};
        auto descriptor = addAsset(platformRepository, tag, "manifest", QJsonDocument(manifest).toJson());
        descriptor.insert("content_type", QStringLiteral("application/vnd.plugin-runtime.platform-release+json"));
        return release(tag, {descriptor, addAsset(platformRepository, tag, "distribution", installer)}, notes);
    }

    /** @brief 登记插件归档和对应的发行描述。 */
    QJsonObject addPackage(const QString& repo, const QString& version, const QString& name,
                           const QByteArray& bytes, QJsonObject descriptor)
    {
        const auto tag = QStringLiteral("v") + version;
        descriptor.insert("schemaVersion", 1);
        descriptor.insert("version", version);
        descriptor.insert("asset", QJsonObject{{"name", name}, {"sha256", sha256(bytes)}});
        const auto value = release(tag, {addAsset(repo, tag, name, bytes), addAsset(repo, tag, "plugin-release.json",
            QJsonDocument(descriptor).toJson(QJsonDocument::Compact))});
        addJson(api(repo) + "/releases/tags/" + tag, QJsonDocument(value));
        return value;
    }

    QHash<QString, QByteArray> routes_;
    QString heldArchive_;
};

/** @brief 记录界面收到的分段传输进度。 */
class Progress {
public:
    /** @brief 返回收集下载进度的回调。 */
    ui::ExtensionProgress observer()
    {
        return [this](qint64 received, qint64 total) {
            onOwner_ = onOwner_ && QThread::currentThread() == QCoreApplication::instance()->thread();
            if (samples_.empty()) initial_ = received;
            samples_.push_back({received, total});
        };
    }

    /** @brief 检查报告的总字节数与最终进度。 */
    void verify(qint64 bytes) const
    {
        expect(onOwner_ && samples_.size() >= 3 && initial_ == 0 && samples_.back().first == bytes,
               "worker progress must reach the owner thread from zero through completion");
        qint64 previous = -1;
        for (const auto& [received, total] : samples_) {
            expect(received > previous && total == bytes, "progress must grow monotonically with the advertised total");
            previous = received;
        }
    }

private:
    bool onOwner_ = true;
    qint64 initial_ = -1;
    std::vector<std::pair<qint64, qint64>> samples_;
};

/** @brief 每次从当前管理器读取状态，不能沿用上一步的安装记录。 */
ui::ExtensionItem listedItem(const ui::ExtensionControls& controls, const QString& id)
{
    const auto items = require(controls.list());
    const auto item = std::find_if(items.cbegin(), items.cend(), [&](const auto& row) { return row.id == id; });
    expect(item != items.cend(), "extension absent from inventory");
    return *item;
}

/** @brief 只执行当前清单明确提供的动作。 */
bool hasAction(const ui::ExtensionItem& item, ui::ExtensionAction action)
{
    return std::find(item.actions.cbegin(), item.actions.cend(), action) != item.actions.cend();
}

/** @brief 验证管理器的发行来源、更新确认和并发下载约束。 */
void verify(const QByteArray& first, const QByteArray& next, const QByteArray& legacy,
            const BundleFixture& bundle, const BundleFixture& parallel, const BundleFixture& incomplete,
            const BusinessFixture& business)
{
    GitHubFixture server(first, next, legacy, bundle, parallel, incomplete, business);
    auto github = std::make_shared<github::Releases>(server.transport());
    auto scheduler = std::make_shared<qt::QtScheduler>();
    auto kernel = std::make_shared<Kernel>(scheduler);
    auto inputs = std::make_shared<workbench::WorkspaceInputs>();
    QTemporaryDir workspaceDirectory;
    expect(workspaceDirectory.isValid(), "workspace directory unavailable");
    const auto hostCatalog = std::make_shared<extensions::Catalog>();
    inputs->catalog = hostCatalog;
    inputs->scheduler = scheduler;
    inputs->closing = [] { return false; };
    inputs->selected = [] { return QString{}; };
    inputs->requested = [] { return Result<QString>::success({}); };
    inputs->platformVersion = workbenchVersion;
    inputs->workbenchContract = QStringLiteral("1");
    inputs->platformReleaseSource = workbench::PlatformReleaseSource{{platformRepository, platformRepositoryId}, productId};
    inputs->bundled = {bundle.current, parallel.current, incomplete.current};
    int stages = 0;
    int restarts = 0;
    inputs->stageBundledUpdate = [&](const workbench::BundledUpdateSetup& setup) {
        const auto& expected = setup.moduleId == bundle.current.moduleId ? bundle : parallel;
        expect(setup.moduleId == expected.current.moduleId && setup.sha256 == sha256(expected.archive) &&
               setup.installedHash == expected.current.packageHash && setup.source == *expected.current.updateSource &&
               setup.workbenchVersion == workbenchVersion && setup.workbenchContract == "1" &&
               read(setup.packagePath) == expected.archive, "confirm must stage the bound built-in archive");
        ++stages;
        return Result<void>::success();
    };
    inputs->restart = [&] {
        ++restarts;
        return Result<void>::success();
    };
    QString stagedInstaller;
    bool rejectPlatformSetup = false;
    inputs->installPlatformUpdate = [&](const workbench::PlatformUpdateSetup& setup) {
        expect(setup.version == "0.4.0" && setup.sha256 == sha256(installer) && read(setup.installerPath) == installer &&
               QFileInfo(setup.installerPath).fileName() == QStringLiteral("installer.exe"),
               "the install hook must receive the checked private installer");
        stagedInstaller = setup.installerPath;
        if (rejectPlatformSetup)
            return Result<void>::failure(makeError(ErrorCode::ConfigIo, "Fixture could not stage the installer."));
        return Result<void>::success();
    };

    auto inputProvider = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    auto logProvider = require(kernel->services().stage<workbench::DesktopRunLogSink>(
        {workbench::desktopRunLogSinkKey}, std::make_shared<LogSink>()));
    require(inputProvider.publish());
    require(logProvider.publish());
    const auto contract = workbench::workspaceExtensionsContract();
    const auto runtime = require(kernel->registerPlugin(contract.id, [github](Context context) {
        return workbench::activateWorkspaceExtensions(std::move(context), github);
    }, contract.dependencies, contract.outputs));
    require(*wait(require(kernel->mount(runtime)).ready()));
    const auto service = require(kernel->services().find<workbench::ExtensionControlsHandle>({workbench::extensionsService}));
    auto session = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    workbench::ExtensionControlsHandle controls;
    require(service.withService([&](const auto& handle) { controls = handle; }));
    const auto installed = [&] { return require(inputs->catalog->installed()); };
    const auto stars = [&](const QString& id) {
        std::optional<Result<qint64>> count;
        require(*wait(session.invoke([&](auto& active) {
            const auto stats = dynamic_cast<workbench::ExtensionRepositoryService*>(&active);
            expect(stats != nullptr, "repository statistics extend the scoped workspace session");
            return stats->repositoryStars(id).thenOn(scheduler, [&](const auto& value) { count.emplace(value); });
        })));
        expect(count.has_value(), "the scoped invocation delivers repository statistics");
        return *count;
    };
    const auto platformStatus = [&] {
        workbench::PlatformUpdateStatus status;
        require(session.withService([&](auto& active) {
            const auto updates = dynamic_cast<workbench::PlatformUpdateService*>(&active);
            expect(updates != nullptr, "platform discovery extends the scoped workspace session");
            status = updates->platformUpdateStatus();
        }));
        return status;
    };
    expect(!stars(moduleId).hasValue(), "uninstalled repository metadata is not queried through the workspace service");
    expect(require(stars(bundle.current.moduleId)) == bundle.current.updateSource->repositoryId + 1,
           "repository statistics use the registered bundled repository");

    const auto releases = require(*wait(controls->findGitHub(repository)));
    expect(releases.size() == 3 && releases[0].version == "1.1.0" && releases[1].version == "1.0.0",
           "compatible data-only releases may cross product versions but must retain the Workbench contract");

    require(*wait(controls->checkUpdates()));
    const auto unchecked = platformStatus();
    expect(unchecked.supported && !unchecked.checked && !unchecked.checking && !unchecked.candidate &&
           !controls->availableUpdate({}) && server.platformMetadataRequests.load() == 0,
           "refreshing plugins does not query or change platform update status");
    require(*wait(session.invoke([](auto& active) {
        const auto updates = dynamic_cast<workbench::PlatformUpdateService*>(&active);
        expect(updates != nullptr, "platform discovery is available from the workspace session");
        return updates->checkPlatformUpdates();
    })));
    const auto checked = platformStatus();
    expect(checked.checked && !checked.checking && checked.error.isEmpty() &&
           checked.currentVersion == workbenchVersion && checked.currentMarkdown == currentPlatformNotes &&
           checked.candidate && checked.candidate->version == "0.4.0" &&
           checked.candidateMarkdown == candidatePlatformNotes && server.platformMetadataRequests.load() > 0,
           "explicit platform discovery reads release Markdown for the installed and candidate versions");
    const auto workspaceHost = emptyWorkspace(kernel, hostCatalog, *inputs, workspaceDirectory.filePath("online.yaml"));
    require(session.withService([&](auto& manager) { manager.bindWorkspace(workspaceHost); }));
    const auto invalid = controls->availableUpdate(incomplete.current.moduleId);
    expect(invalid && invalid->version == incomplete.nextVersion, "the malformed archive has valid Release metadata");
    Progress invalidProgress;
    expect(!wait(controls->previewGitHub(*invalid, {}, invalidProgress.observer()))->hasValue() && stages == 0,
           "a built-in archive without English messages must fail before confirmation");
    invalidProgress.verify(incomplete.archive.size());

    const auto& bundledId = bundle.current.moduleId;
    const auto candidate = controls->availableUpdate(bundledId);
    expect(candidate && candidate->version == bundle.nextVersion, "offer the compatible built-in Release");
    const auto inventory = [&](const QString& id) { return listedItem(*controls, id); };
    expect(hasAction(inventory(bundledId), ui::ExtensionAction::Update), "the built-in update must be selectable");
    const auto& parallelId = parallel.current.moduleId;
    const auto parallelCandidate = controls->availableUpdate(parallelId);
    expect(parallelCandidate && parallelCandidate->version == parallel.nextVersion, "offer the second built-in Release");
    QString bundleStaging;
    {
        Progress bundleProgress;
        server.holdBundle = true;
        const auto releaseBundle = qScopeGuard([&] { server.holdBundle = false; });
        const auto blocked = controls->previewGitHub(*candidate, {}, bundleProgress.observer());
        QElapsedTimer entered;
        entered.start();
        while (!server.bundleStarted) {
            expect(entered.elapsed() < 5000, "the first built-in download did not start");
            QThread::msleep(1);
        }
        expect(!wait(controls->previewGitHub(*candidate, {}, {}))->hasValue(),
               "a second request for the same module must not share the first archive");
        Progress parallelProgress;
        {
            const auto reviewed = require(*wait(controls->previewGitHub(*parallelCandidate, {}, parallelProgress.observer())));
            parallelProgress.verify(parallel.archive.size());
            expect(reviewed.item.id == parallelId && reviewed.download && !blocked.isReady() && stages == 0,
                   "a different module finishes its download while the first is in progress");
            require(*wait(controls->installReviewed(reviewed)));
        }
        expect(inventory(parallelId).pending && !inventory(bundledId).pending && stages == 1 && restarts == 0 &&
               !controls->availableUpdate(parallelId),
               "one staged module stays pending independently of the in-progress download");
        server.holdBundle = false;
        const auto review = require(*wait(blocked));
        bundleProgress.verify(bundle.archive.size());
        expect(review.item.builtin && review.item.id == bundledId && review.item.version == bundle.nextVersion &&
               review.installedVersion == bundle.current.version && review.installedHash == bundle.current.packageHash &&
               review.download && stages == 1, "review must preserve the current and incoming built-in identities");
        bundleStaging = review.path;
        require(*wait(controls->installReviewed(review)));
    }
    const auto pending = inventory(bundledId);
    expect(stages == 2 && !QFileInfo::exists(bundleStaging) && installed().isEmpty() && pending.pending &&
           pending.version == bundle.current.version && !controls->availableUpdate(bundledId) &&
           hasAction(pending, ui::ExtensionAction::Restart) && hasAction(inventory(parallelId), ui::ExtensionAction::Restart),
           "both staged extensions must await the same restart outside the user catalog");
    require(*wait(controls->apply(ui::ExtensionAction::Restart, bundledId, {}, {})));
    expect(restarts == 1, "the built-in extension restart must reach the host");

    const auto platform = controls->availableUpdate({});
    expect(platform && platform->version == "0.4.0" && !controls->installPlatformUpdate().hasValue(),
           "the platform installer needs a successful preparation");
    const auto legacyOptions = require(*wait(controls->findGitHub(repository + "/releases/download/v0.9.0/language.pluginpkg")));
    expect(legacyOptions.size() == 1 && legacyOptions.front().moduleId.isEmpty(),
           "the exact legacy asset may have no module identity before download");
    Progress platformProgress;
    Progress legacyProgress;
    QString legacyStaging;
    {
        const auto reviewingLegacy = controls->previewGitHub(legacyOptions.front(), {}, legacyProgress.observer());
        const auto preparingPlatform = controls->preparePlatformUpdate({}, platformProgress.observer());
        const auto review = require(*wait(reviewingLegacy));
        require(*wait(preparingPlatform));
        legacyProgress.verify(legacy.size());
        platformProgress.verify(installer.size());
        expect(review.item.id == moduleId && review.sha256 == sha256(legacy) && review.download &&
               review.sourceRepository == repository && review.sourceRepositoryId == 4242 && installed().isEmpty(),
               "the legacy archive must still pass review independently of platform preparation");
        legacyStaging = review.path;
        require(controls->installPlatformUpdate());
        expect(QFileInfo::exists(legacyStaging) && QFileInfo::exists(stagedInstaller) && legacyStaging != stagedInstaller,
               "the legacy review and platform installer must hold separate staging leases");
    }
    expect(!QFileInfo::exists(legacyStaging) && QFileInfo::exists(stagedInstaller),
           "releasing the legacy review must retain the staged platform installer");
    rejectPlatformSetup = true;
    expect(!controls->installPlatformUpdate().hasValue(), "a host staging failure must reach the caller");
    const auto rejectedInstaller = stagedInstaller;
    expect(!QFileInfo::exists(rejectedInstaller), "a rejected handoff must discard its prepared installer");
    rejectPlatformSetup = false;
    Progress retryProgress;
    require(*wait(controls->preparePlatformUpdate({}, retryProgress.observer())));
    retryProgress.verify(installer.size());
    require(controls->installPlatformUpdate());
    expect(stagedInstaller != rejectedInstaller && QFileInfo::exists(stagedInstaller),
           "a retry must hand the host a freshly downloaded installer");

    Progress firstProgress;
    QString firstStaging;
    {
        const auto review = require(*wait(controls->previewGitHub(releases[1], {}, firstProgress.observer())));
        firstProgress.verify(first.size());
        expect(review.item.id == moduleId && review.sha256 == sha256(first) && review.download &&
               review.sourceRepository == repository && review.sourceRepositoryId == 4242 && review.installedHash.isEmpty(),
               "GitHub review must bind the actual archive bytes and the approved source");
        firstStaging = review.path;
        expect(QFileInfo::exists(firstStaging) && installed().isEmpty(), "download remains staged before confirmation");
        require(*wait(controls->installReviewed(review)));
        const auto saved = installed();
        expect(saved.size() == 1 && saved.front().version == "1.0.0" && saved.front().updateSource &&
               saved.front().updateSource->repository == repository.toLower() && saved.front().updateSource->repositoryId == 4242 &&
               saved.front().downloadedFrom == saved.front().updateSource,
               "first confirmation must persist exact source provenance");
    }
    expect(!QFileInfo::exists(firstStaging), "releasing the review must remove the temporary archive");
    expect(require(stars(moduleId)) == 4243, "repository statistics use the installed package source");

    const auto foreign = require(*wait(controls->findGitHub(otherRepository)));
    expect(foreign.size() == 1 && !wait(controls->previewGitHub(foreign.front(), {}, {}))->hasValue() &&
           installed().front().version == "1.0.0", "another repository may not replace the installed module");

    require(*wait(controls->checkUpdates()));
    const auto update = controls->availableUpdate(moduleId);
    expect(update && update->version == "1.1.0" && update->repository == repository && update->repositoryId == 4242,
           "check updates from the recorded source and skip wrong-contract releases");
    server.corruptUpdate = true;
    expect(!wait(controls->previewGitHub(*update, {}, {}))->hasValue() && installed().front().version == "1.0.0",
           "a corrupted response must never become a review or change installed state");
    server.corruptUpdate = false;

    {
        Progress updateProgress;
        const auto review = require(*wait(controls->previewGitHub(*update, {}, updateProgress.observer())));
        updateProgress.verify(next.size());
        expect(review.installedVersion == "1.0.0" && review.installedHash == sha256(first) &&
               review.sha256 == sha256(next), "an update review must bind the installed and incoming revisions");
        require(*wait(controls->installReviewed(review)));
        const auto saved = installed();
        expect(saved.size() == 1 && saved.front().version == "1.1.0" && saved.front().updateSource &&
               saved.front().updateSource->repository == repository.toLower() && saved.front().updateSource->repositoryId == 4242 &&
               saved.front().downloadedFrom == saved.front().updateSource,
               "confirmation replaces the actual package and keeps the approved repository");
    }

    require(*wait(controls->apply(ui::ExtensionAction::Uninstall, moduleId, {}, sha256(next))));
    QTemporaryDir localPackage;
    expect(localPackage.isValid(), "could not create a local legacy install fixture");
    const auto legacyPath = localPackage.filePath("legacy.pluginpkg");
    write(legacyPath, legacy);
    const auto localReview = require(*wait(controls->preview(legacyPath)));
    require(*wait(controls->installReviewed(localReview)));
    const auto unsourced = installed();
    expect(unsourced.size() == 1 && unsourced.front().version == "0.9.0" &&
           unsourced.front().packageHash == sha256(legacy) && !unsourced.front().updateSource && !unsourced.front().downloadedFrom,
           "the locally installed legacy language fixture has no recorded update origin");
    const auto platformRequests = server.platformMetadataRequests.load();
    require(*wait(controls->checkUpdates()));
    expect(!controls->availableUpdate(moduleId) && server.platformMetadataRequests.load() == platformRequests,
           "plugin refresh cannot authorize an unsourced language and does not recheck the platform");
    expect(!wait(controls->previewGitHub(foreign.front(), {}, {}))->hasValue(),
           "a package declaring a different repository cannot establish the first approved update source");
    const auto approvedReview = require(*wait(controls->previewGitHub(releases.front(), {}, {})));
    expect(approvedReview.installedVersion == "0.9.0" && approvedReview.installedHash == sha256(legacy) &&
           approvedReview.item.version == "1.1.0" && approvedReview.sha256 == sha256(next) &&
           approvedReview.sourceRepository == repository && approvedReview.sourceRepositoryId == 4242 &&
           installed().front().packageHash == sha256(legacy),
           "manual GitHub review binds the previous language archive and the incoming declared origin before confirmation");
    require(*wait(controls->installReviewed(approvedReview)));
    const auto approved = installed();
    expect(approved.size() == 1 && approved.front().version == "1.1.0" && approved.front().updateSource &&
           approved.front().updateSource->repository == repository.toLower() && approved.front().updateSource->repositoryId == 4242 &&
           approved.front().downloadedFrom == approved.front().updateSource,
           "explicitly confirming the newer package records its approved source");

    require(*wait(controls->apply(ui::ExtensionAction::Uninstall, moduleId, {}, sha256(next))));
    const auto businessPath = localPackage.filePath("legacy-business.pluginpkg");
    write(businessPath, business.legacy);
    require(*wait(controls->installReviewed(require(*wait(controls->preview(businessPath))))));
    require(*wait(controls->checkUpdates()));
    expect(!controls->availableUpdate(businessModuleId), "automatic checks cannot attach a new source to a local install");
    const auto foreignBusiness = require(*wait(controls->findGitHub(foreignBusinessRepository)));
    expect(!foreignBusiness.empty() && !wait(controls->previewGitHub(foreignBusiness.front(), {}, {}))->hasValue(),
           "a matching module and version do not authorize a source with different legacy bytes");
    const auto official = require(*wait(controls->findGitHub(businessRepository)));
    expect(official.size() == 2 && official[0].version == "1.1.0" && official[1].version == "1.0.0",
           "find the pinned newer release and the prior archive");
    const auto businessReview = require(*wait(controls->previewGitHub(official[0], {}, {})));
    expect(businessReview.installedHash == sha256(business.legacy) && !installed().front().updateSource,
           "review of the verified release does not mutate the installed package");
    auto tamperedReview = businessReview;
    tamperedReview.installedHash = QString(64, QLatin1Char('f'));
    expect(!wait(controls->installReviewed(tamperedReview))->hasValue(), "review binds the exact installed hash");
    require(*wait(controls->installReviewed(businessReview)));
    expect(installed().front().version == "1.1.0" && installed().front().updateSource &&
           installed().front().updateSource->repositoryId == 5042, "the first verified update pins the repository");

    require(*wait(controls->apply(ui::ExtensionAction::Uninstall, businessModuleId, {}, sha256(business.next))));
    require(*wait(controls->installReviewed(require(*wait(controls->previewGitHub(official[1], {}, {}))))));
    expect(!installed().front().updateSource && installed().front().downloadedFrom &&
           installed().front().downloadedFrom->repositoryId == 5042, "a verified download stores its original repository");
    require(*wait(controls->checkUpdates()));
    const auto knownSourceUpdate = controls->availableUpdate(businessModuleId);
    expect(knownSourceUpdate && knownSourceUpdate->version == "1.1.0" && knownSourceUpdate->repositoryId == 5042,
           "a source-less business package uses its verified download origin for update discovery");
    expect(!wait(controls->previewGitHub(foreignBusiness.front(), {}, {}))->hasValue(),
           "a previously verified download origin cannot be replaced");
    require(*wait(controls->installReviewed(require(*wait(controls->previewGitHub(*knownSourceUpdate, {}, {}))))));
    expect(installed().front().updateSource == installed().front().downloadedFrom, "confirmation pins the existing authority");

    require(*wait(workspaceHost->session()->close()));
    expect(require(*wait(kernel->close())).quiescent, "the workspace extension instance must shut down");
    expect(!QFileInfo::exists(stagedInstaller), "closing the workspace clears its installer lease");
    require(inputProvider.retire());
    require(inputProvider.release());
    require(logProvider.retire());
    require(logProvider.release());
    require(scheduler->close());
}

/** @brief 模拟首次清单保存失败，后续写入实际文件。 */
class LinkedWriter final : public loader::IConfigurationWriter {
public:
    /** @brief 绑定当前测试工作区。 */
    explicit LinkedWriter(const QString& file) : writer(file) {}
    /** @brief 仅第一次拒绝提交，随后保留版本校验。 */
    Task<loader::ConfigurationFileCommit> commit(std::shared_ptr<const loader::ValidatedCandidate> target,
                                                loader::ConfigurationFileVersion expected) override
    {
        ++attempts;
        if (attempts != 1) return writer.commit(std::move(target), std::move(expected));
        Promise<loader::ConfigurationFileCommit> failed;
        failed.reject(makeError(ErrorCode::ConfigIo, "simulated workspace save failure"));
        return failed.task();
    }
    int attempts = 0;
    loader::QtConfigurationWriter writer;
};

/** @brief 经真实服务引用审阅和执行选择，事务完成前必须拒绝卸下管理器。 */
void commitSuite(const ServiceRef<workbench::WorkspaceExtensionSession>& session, const workbench::SuiteRequest& request,
                 const QStringList& independent)
{
    const auto progress = std::make_shared<workbench::SuiteProgress>();
    const auto submitted = session.invoke([&](auto& manager) {
        auto* provider = dynamic_cast<workbench::SuiteService*>(&manager);
        expect(provider != nullptr, "manager must expose the private suite capability");
        const auto plan = require(provider->reviewSuite(request));
        expect(!plan.fingerprint.isEmpty() && plan.order.size() == request.selected.size(), "review exact suite scope");
        for (const auto& member : plan.members)
            if (independent.contains(member.moduleId))
                expect(member.reason == workbench::SuiteReason::Independent && !member.selectable(), "retain independent installs");
        auto task = provider->applySuite(request, plan.fingerprint, progress);
        expect(!manager.canDetach() && !provider->reviewSuite(request).hasValue(), "one suite mutation at a time");
        return task;
    });
    require(*wait(submitted));
    auto actual = progress->completed;
    auto expected = request.selected;
    actual.sort();
    expected.sort();
    expect(std::equal(actual.cbegin(), actual.cend(), expected.cbegin(), expected.cend()) && progress->current.isEmpty(), "read back precisely the confirmed members");
    require(session.withService([](auto& manager) { expect(manager.canDetach(), "release suite mutation barrier"); }));
}

/** @brief 联装入口不能替用户决定已有成员的启停和卸载。重绑后仍应按最新状态重新审阅。 */
void verifyCompanionOwnership(const ui::ExtensionControls& controls, const QString& primary, const QString& requiredPath,
                              const ServiceRef<workbench::WorkspaceExtensionSession>& session)
{
    using Action = ui::ExtensionAction;
    using State = ui::ExtensionEnablement;
    const auto preview = [&](const QString& path) { return require(*wait(controls.preview(path))); };
    const auto act = [&](const QString& id, Action action) {
        const auto current = listedItem(controls, id);
        expect(hasAction(current, action), "individual member operation must be offered");
        require(*wait(controls.apply(action, id, {}, current.packageHash)));
    };
    const auto all = preview(primary);
    expect(all.companions.size() == 2 && all.companions.front().reuse && all.companions.back().reuse,
           "a remounted manager must recognize both installed companions");
    const auto& rootId = all.item.id;
    const auto& requiredId = all.companions.front().item.id;
    const auto& optionalId = all.companions.back().item.id;
    const auto unchanged = [&](const ui::ExtensionPreview& original, State state) {
        const auto current = listedItem(controls, original.item.id);
        expect(!current.missing && !current.pending && current.instances == 1 && current.enablement == state &&
               current.packageHash == original.sha256, "companion version, instance or enablement changed");
    };
    const QStringList folder{rootId, requiredId, optionalId};
    const QStringList original{rootId, requiredId};
    commitSuite(session, {host::Action::Disable, folder, original}, {optionalId});
    unchanged(all, State::Disabled);
    unchanged(all.companions.front(), State::Disabled);
    unchanged(all.companions.back(), State::Enabled);
    commitSuite(session, {host::Action::Enable, folder, original}, {optionalId});
    act(rootId, Action::Disable);
    unchanged(all.companions.front(), State::Enabled);
    unchanged(all.companions.back(), State::Enabled);
    act(rootId, Action::Enable);
    act(rootId, Action::UninstallAndRemoveWorkspaceConfig);
    unchanged(all.companions.front(), State::Enabled);
    unchanged(all.companions.back(), State::Enabled);

    // 独立安装并停用必需项，再从主包安装。取消可选项不能触碰已装版本。
    act(requiredId, Action::UninstallAndRemoveWorkspaceConfig);
    require(*wait(controls.installReviewed(preview(requiredPath))));
    act(requiredId, Action::Disable);
    auto review = preview(primary);
    expect(review.installedHash.isEmpty() && review.companions.size() == 2 &&
           review.companions.front().reuse && review.companions.back().reuse, "reuse manual members before reinstall");
    review.companions.back().selected = false;
    require(*wait(controls.installReviewed(review)));
    unchanged(all, State::Enabled);
    unchanged(all.companions.front(), State::Disabled);
    unchanged(all.companions.back(), State::Enabled);
    commitSuite(session, {host::Action::Uninstall, folder, {rootId}}, {requiredId, optionalId});
    const auto remaining = require(controls.list());
    expect(std::none_of(remaining.cbegin(), remaining.cend(), [&](const auto& row) { return row.id == rootId; }),
           "removing the root configuration must not leave a missing reference");
    unchanged(all.companions.front(), State::Disabled);
    unchanged(all.companions.back(), State::Enabled);
    act(optionalId, Action::Disable);
    unchanged(all.companions.front(), State::Disabled);
    unchanged(all.companions.back(), State::Disabled);
}

/** @brief 验证联装回滚及恢复管理器后工作区实例与修订保持不变。 */
void verifyLinked(const QStringList& args, const QDir& directory)
{
    GitHubFixture server;
    const auto make = [&](int index, const QJsonArray& companions = {}) {
        const auto name = QStringLiteral("fixture%1").arg(index);
        const auto descriptor = directory.filePath(name + ".json");
        const auto path = directory.filePath(name + ".pluginpkg");
        const auto origin = "https://github.com/example/" + name;
        QJsonObject package{{"formatVersion", 2}, {"kind", "business"}, {"name", name}, {"publisher", "Test"},
            {"updateSource", QJsonObject{{"repository", origin}, {"repositoryId", 100 + index}}}};
        if (!companions.isEmpty()) package.insert("companions", companions);
        write(descriptor, QJsonDocument(package).toJson());
        const auto bytes = pack(args, descriptor, path, {"-DLIBRARY=" + args[index],
            "-DWORKBENCH_VERSION=" + workbenchVersion, "-DWORKBENCH_CONTRACT=1"});
        const auto inspected = require(extensions::Catalog::preview(path));
        server.publish(inspected, bytes);
        return path;
    };
    const auto link = [](const QString& path, bool optional) {
        const auto package = require(extensions::Catalog::preview(path));
        return QJsonObject{{"moduleId", package.moduleId}, {"repository", package.updateSource->repository},
            {"repositoryId", int(package.updateSource->repositoryId)}, {"minVersion", "1.1.0"},
            {"maxVersion", "2.0.0"}, {"optional", optional}};
    };
    const auto requiredPath = make(3), optionalPath = make(4);
    const auto primary = make(7, {link(requiredPath, false), link(optionalPath, true)});
    const auto root = require(extensions::Catalog::preview(primary));
    const auto hostCatalog = std::make_shared<extensions::Catalog>();
    auto& catalog = *hostCatalog;
    auto protection = std::make_unique<workbench::WorkspacePurgeRegistry>(QDir(extensions::Catalog::defaultRoot()).filePath("uninstall"));
    require(protection->enter());
    require(catalog.recover(directory.filePath("linked.yaml")));
    expect(!catalog.install(primary, root.packageHash).hasValue() && require(catalog.installed()).isEmpty(),
           "single install cannot bypass the required companion");

    auto scheduler = std::make_shared<qt::QtScheduler>();
    auto kernel = std::make_shared<Kernel>(scheduler);
    auto inputs = std::make_shared<workbench::WorkspaceInputs>();
    inputs->catalog = hostCatalog;
    inputs->scheduler = scheduler;
    inputs->closing = [] { return false; };
    inputs->selected = [] { return QString{}; };
    inputs->requested = [] { return Result<QString>::success({}); };
    inputs->workbenchContract = QStringLiteral("1");
    workbench::WorkspacePolicy policy;
    policy.contract = inputs->workbenchContract;
    auto input = require(kernel->services().stage({workbench::workspaceInputsKey}, inputs));
    require(input.publish());
    const auto contract = workbench::workspaceExtensionsContract();
    auto github = std::make_shared<github::Releases>(server.transport());
    const auto runtime = require(kernel->registerPlugin(contract.id, [github](Context context) {
        return workbench::activateWorkspaceExtensions(std::move(context), github);
    }, contract.dependencies, contract.outputs));
    auto managerInstance = require(kernel->mount(runtime));
    require(*wait(managerInstance.ready()));
    auto service = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    std::shared_ptr<ui::ExtensionControls> controls;
    const auto path = directory.filePath("linked.yaml");
    const QByteArray empty("formatVersion: 1\nplugins: []\n");
    write(path, empty);
    const auto source = require(loader::parseConfiguration(empty.toStdString()));
    const auto writer = std::make_shared<LinkedWriter>(path);
    const auto workspaceHost = std::make_shared<workbench::HostWorkspace>(scheduler, kernel, hostCatalog,
        std::move(protection), fixtureLoader(kernel), workbench::HostWorkspace::Log{}, inputs->bundled,
        extensions::Language{}, std::move(policy));
    require(workspaceHost->open(source, {}, writer, require(loader::readConfigurationFile(path))));
    const auto session = workspaceHost->session();
    require(service.withService([&](auto& manager) { controls = manager.controls(); }));
    const auto accepted = require(session->apply(require(session->preview(empty.toStdString()))));
    expect(require(*wait(accepted.settled)).outcome == loader::PlanOutcome::Applied, "initial empty workspace");
    require(service.withService([&](auto& workspace) { workspace.bindWorkspace(workspaceHost); }));

    const auto requiredBytes = read(requiredPath);
    write(requiredPath, "wrong");
    expect(!wait(controls->preview(primary))->hasValue(), "a missing required archive blocks preview");
    write(requiredPath, requiredBytes);
    const auto optionalBytes = read(optionalPath);
    write(optionalPath, "wrong");
    const auto partial = require(*wait(controls->preview(primary)));
    expect(partial.companions.size() == 2 && partial.companions[0].selected && !partial.companions[0].optional &&
        !partial.companions[1].selected && partial.companions[1].optional, "optional archive may be absent");
    write(optionalPath, optionalBytes);
    auto local = require(*wait(controls->preview(primary)));
    expect(local.companions.size() == 2 && local.companions.back().selected, "default local selection");
    local.companions.front().selected = false;
    expect(!wait(controls->installReviewed(local))->hasValue(), "required package cannot be unchecked");
    local.companions.front().selected = true;
    write(optionalPath, "changed");
    expect(!wait(controls->installReviewed(local))->hasValue() && require(catalog.installed()).isEmpty() && !writer->attempts,
           "changed final archive rolls back all staged packages before workspace changes");
    write(optionalPath, optionalBytes);
    const auto releases = require(*wait(controls->findGitHub(root.updateSource->repository)));
    expect(releases.size() == 1, "linked root release");
    auto online = require(*wait(controls->previewGitHub(releases.front(), {}, {})));
    expect(online.companions.size() == 2 && online.companions.front().download && online.companions.back().download,
           "linked GitHub release downloads independently staged packages");
    online.companions.back().selected = false;
    expect(!wait(controls->installReviewed(online))->hasValue() && writer->attempts == 1 &&
           require(catalog.installed()).isEmpty() && read(path) == empty && require(session->snapshot()).coordinator.running.empty(),
           "failed workspace save must restore running instances and leave catalog unpublished");
    expect(require(catalog.origins()).records.isEmpty(), "no ownership on failed save");
    require(*wait(controls->installReviewed(online)));
    const auto first = require(catalog.origins());
    const auto batch = first.records.value(root.moduleId).batch;
    expect(!batch.isEmpty() && first.records.size() == 2 &&
           first.records.value(online.companions.front().item.id).batch == batch,
           "commit ownership with the package selection");
    expect(require(catalog.installed()).size() == 2 && writer->attempts == 2 &&
           require(session->snapshot()).coordinator.running.size() == 2, "one commit installs both required packages");
    expect(!wait(controls->installReviewed(local))->hasValue(), "stale review cannot overwrite the new selection");
    const auto reuse = require(*wait(controls->preview(primary)));
    expect(reuse.companions.front().reuse && !reuse.companions.back().reuse, "reuse compatible installed companion");
#ifdef Q_OS_WIN
    {
        // 只禁止替换索引，工作区仍可正常写入新目标和回滚目标。
        const auto storage = QDir(extensions::Catalog::defaultRoot());
        const auto index = storage.filePath("extensions.json");
        const auto beforeIndex = read(index);
        const auto beforeWorkspace = read(path);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(index.utf16()), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        expect(handle != INVALID_HANDLE_VALUE, "cannot hold the installation index");
        const auto release = qScopeGuard([handle] { CloseHandle(handle); });
        const auto blocked = wait(controls->installReviewed(reuse));
        expect(!blocked->hasValue() && blocked->error().code == ErrorCode::ConfigIo && writer->attempts == 4,
               "an index publish failure must save both the new and the restored target");
        expect(read(index) == beforeIndex && read(path) == beforeWorkspace && !storage.exists("catalog.pending.json") &&
               require(catalog.installed()).size() == 2 && require(session->snapshot()).coordinator.running.size() == 2,
               "completed rollback must release the journal before a retry");
    }
#endif
    require(*wait(controls->installReviewed(reuse)));
    expect(require(catalog.installed()).size() == 3 && require(session->snapshot()).coordinator.running.size() == 3,
           "optional package joins existing workspace without duplicate instances");
    // 真实管理器退役后，旧入口必须失效，重挂只能绑定宿主先前的会话。
    const auto before = require(session->snapshot()).coordinator;
    const auto previous = controls;
    require(service.withService([](auto& manager) { expect(manager.canDetach(), "settled manager can leave"); }));
    expect(require(*wait(managerInstance.stop())).quiescent, "manager shutdown must finish");
    expect(!previous->list().hasValue(), "retired controls must be rejected");
    expect(require(session->snapshot()).coordinator.running.size() == 3, "business is still running");
    const auto next = require(kernel->remount(managerInstance));
    require(*wait(next.ready()));
    const auto restored = require(kernel->services().find<workbench::WorkspaceExtensionSession>({workbench::workspaceSessionKey}));
    require(restored.withService([&](auto& manager) {
        manager.bindWorkspace(workspaceHost);
        controls = manager.controls();
    }));
    expect(controls != previous && require(controls->outputSources()).size() == 3, "single resident catalog on rebind");
    const auto after = require(session->snapshot()).coordinator;
    expect(workspaceHost->session() == session && before.desiredRevision == after.desiredRevision &&
           before.running.size() == after.running.size(), "manager cannot replace workspace state");
    for (std::size_t i = 0; i < before.running.size(); ++i)
        expect(before.running[i].instance == after.running[i].instance && before.running[i].epoch == after.running[i].epoch,
               "manager restart must not rebuild a running business instance");
    extensions::Catalog reopened;
    require(reopened.recover(path));
    const auto reopenedReceipts = require(reopened.origins());
    expect(reopenedReceipts.records.value(root.moduleId).batch == batch && reopenedReceipts.workspace == first.workspace,
           "reopen the original batch after rollback, optional additions and manager remount");
    verifyCompanionOwnership(*controls, primary, requiredPath, restored);
    expect(require(catalog.installed()).size() == 2 && require(session->snapshot()).coordinator.running.empty(),
           "both independent packages must remain installed and stopped");
    require(*wait(session->close()));
    expect(require(*wait(kernel->close())).quiescent, "linked workspace closes");
    require(input.retire());
    require(input.release());
    require(scheduler->close());
}

/** @brief 按入口参数选择联装或在线更新场景。 */
void run(const QStringList& args)
{
    expect(args.size() == 8 || args.size() == 9, "missing SDK package writer or native fixture");
    auto profile = isolatedProfile(QStringLiteral("PluginRuntimeWorkspaceOnline-"));
    QTemporaryDir stage;
    expect(stage.isValid(), "cannot create the package fixture directory");
    const QDir directory(stage.path());
    if (args.last() == "--linked") {
        verifyLinked(args, directory);
        removeProfile(profile);
        return;
    }
    const auto first = languagePackage(args, directory, "1.0.0");
    const auto next = languagePackage(args, directory, "1.1.0");
    const auto legacy = languagePackage(args, directory, "0.9.0", false);
    const auto bundle = bundledPackage(args, directory, args[3], "https://github.com/Example/Bundle", 4848, true);
    const auto parallel = bundledPackage(args, directory, args[4], "https://github.com/Example/Parallel", 4949, true);
    const auto incomplete = bundledPackage(args, directory, args[5], "https://github.com/Example/Incomplete", 4747, false);
    verify(first, next, legacy, bundle, parallel, incomplete, businessPackages(args, directory));
    removeProfile(profile);
}
}

/** @brief 建立 Qt 应用并报告失败原因。 */
int main(int argc, char** argv)
{
    const QCoreApplication application(argc, argv);
    try { run(application.arguments()); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return EXIT_FAILURE; }
}
