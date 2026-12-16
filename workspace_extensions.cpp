/** @file workspace_extensions.cpp
 * @brief 联接扩展目录、操作确认和管理视图，宿主负责维护运行目录和工作区。
 */
#include "desktop_text.hpp"
#include "github_account.hpp"
#include "github_releases.hpp"
#include "package_compatibility.hpp"
#include "package_p.hpp"
#include "workspace_extensions.hpp"
#include "startup_result.hpp"
#include <plugin_runtime/loader/session.hpp>
#include <QFileInfo>
#include <QRunnable>
#include <QScopedValueRollback>
#include <QCoreApplication>
#include <QFile>
#include <QVersionNumber>
#include <algorithm>
#include <set>

namespace plugin_runtime::workbench {
using extensions::Package;
using ui::ExtensionAction;
using ui::ExtensionItem;
ExtensionItem WorkspaceExtensions::describe(const Package& package) const
{
    ExtensionItem item;
    item.id = package.moduleId;
    item.pluginId = package.pluginId;
    item.name = package.name.isEmpty() ? package.moduleId : package.name;
    item.publisher = package.publisher;
    item.description = package.description;
    item.readme = package.readme;
    item.changelog = package.changelog;
    item.defaultConfig = package.defaultConfig;
    item.categories = package.categories;
    item.homepage = package.homepage;
    item.repository = package.repository;
    item.issues = package.issues;
    item.license = package.license;
    item.packageBytes = package.packageBytes;
    item.installedAt = package.installedAt;
    item.version = package.version;
    item.packageHash = package.packageHash;
    item.icon = package.icon;
    if (package.kind == "desktop") item.kind = ui::ExtensionKind::Desktop;
    if (package.kind == "language") item.kind = ui::ExtensionKind::Language;
    if (package.kind == "service") item.kind = ui::ExtensionKind::Service;
    if (activeLanguage_.locale != QStringLiteral("en")) {
        const auto messages = resolveLocalization(package).messages;
        item.name = messages.value("metadata.name").toString(item.name);
        item.description = messages.value("metadata.description").toString(item.description);
        if (!item.readme.startsWith(QStringLiteral("<!-- plugin_runtime:readme-locales -->")))
            item.readme = messages.value("metadata.readme").toString(item.readme);
        for (auto& category : item.categories)
            category = messages.value("metadata.category." + category).toString(category);
    }
    return item;
}

namespace {
/** @brief 识别允许在工作区目标中登记的扩展类型。 */
bool workspacePackage(const Package& package)
{
    return package.kind == "business" || package.kind == "service" || package.kind == "desktop-layout";
}

/** @brief 优先使用声明的来源，旧业务包可沿用核验过的下载来源。 */
const extensions::UpdateSource* updateAuthority(const Package& package)
{
    if (package.updateSource) return &*package.updateSource;
    if (package.kind == "business" && package.downloadedFrom) return &*package.downloadedFrom;
    return nullptr;
}

/** @brief 同时核对动态库和本地化资源的实际摘要。 */
bool matchesRunningPackage(const Package& current, const Package& candidate)
{
    return current.sha256 == candidate.sha256 && current.localizationHash == candidate.localizationHash;
}

/** @brief 保留已有配置引用的模块别名。 */
std::string moduleAlias(const loader::ParsedConfiguration& target, const Package& package)
{
    for (const auto& entry : target.structure().entries())
        if (entry.second.plugin == package.pluginId.toStdString())
            return entry.second.module;
    return package.moduleId.toStdString();
}
/** @brief 把管理操作冲突转换为配置错误。 */
ErrorInfo unavailable(const QString& message) { return makeError(ErrorCode::ConfigConflict, message.toStdString()); }

/** @brief 在线程池执行可取消的发行请求，任务结束时完成一次答复。 */
template<class T, class F>
Task<T> githubJob(QThreadPool& queue, std::shared_ptr<std::atomic_bool> stopping,
                  ui::ExtensionCancellation cancellation, F work)
{
    Promise<T> reply;
    auto cancelled = [stopping = std::move(stopping), cancellation = std::move(cancellation)] {
        return stopping->load() || (cancellation && cancellation());
    };
    queue.start(QRunnable::create([reply, cancelled = std::move(cancelled), work = std::move(work)] {
        try {
            if (cancelled()) {
                reply.reject(unavailable(workspaceText("github.cancelled")));
                return;
            }
            auto result = work(cancelled);
            if (result.hasValue()) reply.resolve(std::move(result).value());
            else reply.reject(result.error());
        } catch (...) {
            reply.reject(unavailable(workspaceText("github.responseFailed")));
        }
    }));
    return reply.task();
}

/** @brief 将已验证的发行资产投影为界面可审阅的数据。 */
ui::ExtensionRelease onlineRelease(const github::ReleaseAsset& release, const QString& id = {})
{
    return {release.repository, release.version, release.name, release.sha256,
        release.url.toString(QUrl::FullyEncoded), id.isEmpty() ? release.moduleId : id, release.repositoryId,
        release.size, release.workbenchVersion, release.workbenchContract, release.platform};
}

/** @brief 按不区分大小写的模块或插件身份保护预装角色。 */
bool installationIdentity(const QVector<Package>& packages, const QString& module, const QString& plugin = {})
{
    return std::any_of(packages.cbegin(), packages.cend(), [&](const auto& package) {
        return package.moduleId.compare(module, Qt::CaseInsensitive) == 0 ||
               (!plugin.isEmpty() && package.pluginId.compare(plugin, Qt::CaseInsensitive) == 0);
    });
}

/** @brief 仅在预装桌面身份唯一时允许自动回退。 */
const Package* defaultDesktop(const QVector<Package>& packages)
{
    const Package* desktop = nullptr;
    for (const auto& package : packages) {
        if (package.kind != "desktop") continue;
        if (desktop || package.moduleId.isEmpty()) return nullptr;
        desktop = &package;
    }
    return desktop;
}
}

Task<void> activateWorkspaceExtensions(Context context)
{
    return activateWorkspaceExtensions(std::move(context), std::make_shared<github::Releases>());
}

Task<void> activateWorkspaceExtensions(Context context, std::shared_ptr<github::Releases> github)
{
    auto inputs = context.consume<WorkspaceInputs>({workspaceInputsKey});
    if (!inputs.hasValue()) return failedTask(inputs.error());
    std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall;
    const auto deletion = context.consume<WorkspacePluginDataUninstall>({workspaceDataUninstallKey});
    if (deletion.hasValue()) dataUninstall.emplace(deletion.value());
    std::shared_ptr<WorkspaceExtensions> extensions;
    const auto read = inputs.value().withService([&](const WorkspaceInputs& values) {
        if (!values.catalog) return;
        extensions = std::make_shared<WorkspaceExtensions>(context, values, std::move(github),
                                                           std::move(dataUninstall));
    });
    if (!read.hasValue()) return failedTask(read.error());
    if (!extensions) return failedTask(makeError(ErrorCode::DependencyMissing, "Host catalog is unavailable."));
    auto controls = context.provide({extensionsService}, std::make_shared<ExtensionControlsHandle>(extensions->controls()));
    if (!controls.hasValue()) return failedTask(controls.error());
    auto session = context.provide<WorkspaceExtensionSession>({workspaceSessionKey}, std::move(extensions));
    return session.hasValue() ? completedTask() : failedTask(session.error());
}

WorkspaceExtensions::WorkspaceExtensions(Context owner, WorkspaceInputs inputs,
                                         std::shared_ptr<github::Releases> github,
                                         std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall)
    : owner_(owner), inputs_(std::move(inputs)), catalog_(inputs_.catalog),
      dataUninstall_(std::move(dataUninstall)),
      controls_(std::make_shared<ui::ExtensionControls>()),
      github_(std::move(github)),
      githubAccount_(std::make_unique<github::Account>(std::move(inputs_.githubOAuthClientId), [this] { gitHubAccountChanged(); }))
{
    requests_.setMaxThreadCount(1);
    transfers_.setMaxThreadCount(3);
    // 保留在界面中的旧操作必须通过原实例的线程和激活代检查。
    controls_->list = [this, owner] {
        using Output = Result<std::vector<ExtensionItem>>;
        auto active = owner.identity();
        if (!active.hasValue()) return Output::failure(active.error());
        if (inputs_.closing()) return Output::failure(unavailable(workspaceText("extensions.workspaceClosed")));
        try { return Output::success(shared_from_this()->inventory()); }
        catch (const StartupError& error) { return Output::failure(error.detail); }
    };
    controls_->preview = [this, owner](const QString& path) {
        Promise<ui::ExtensionPreview> reply;
        auto active = owner.identity();
        if (!active.hasValue()) { reply.reject(active.error()); return reply.task(); }
        if (inputs_.closing()) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return reply.task();
        }
        Package inspected;
        auto preview = reviewPackage(path, nullptr, {}, &inspected);
        if (preview.hasValue()) reviewCompanions(reply, std::move(preview).value(), std::move(inspected.companions));
        else reply.reject(preview.error());
        return reply.task();
    };
    const auto submit = [this, owner](ExtensionAction action, const QString& id, const QString& path,
                                        const QString& digest, std::optional<QString> expected,
                                        std::optional<extensions::UpdateSource> origin = std::nullopt,
                                        std::optional<QString> verifiedLegacyHash = std::nullopt,
                                        const ui::ExtensionPreview* selection = nullptr) {
        auto active = owner.identity();
        if (!active.hasValue()) return failedTask(active.error());
        const auto instance = shared_from_this();
        if (applying_ || (workspaceMutation_ && !workspaceMutation_->isReady()))
            return failedTask(unavailable(workspaceText("extensions.workspaceChangesAreInProgressRetryWhen")));
        // 在激活前向来源订阅者展示草稿，外层变更完成前拒绝嵌套写入。
        QScopedValueRollback<bool> mutation(applying_, true);
        try {
            auto task = instance->apply(action, id, path, digest, std::move(expected), std::move(origin),
                                        std::move(verifiedLegacyHash), selection);
            workspaceMutation_ = task;
            task.thenOn(inputs_.scheduler, [weak = weak_from_this(), id, owner](const Result<void>& result) {
                const auto current = weak.lock();
                if (!current || !owner.identity().hasValue() || current->inputs_.closing()) return;
                current->installStateChanged(id);
                const auto text = result.hasValue() ? plugin_runtime::workspaceText("extensions.extensionActionCompleted")
                                                    : plugin_runtime::workspaceText("extensions.extensionActionFailed");
                current->writeLog(text.arg(id).toStdString(), result.hasValue() ? ui::OutputLevel::Info : ui::OutputLevel::Error,
                                  {{}, result.hasValue() ? "EXTENSION_ACTION_COMPLETED" : "EXTENSION_ACTION_FAILED"});
                current->notifyChanged();
            });
            return task;
        } catch (const StartupError& error) {
            instance->writeLog(plugin_runtime::workspaceText("extensions.theExtensionActionDidNotComplete").toStdString(),
                               ui::OutputLevel::Error, {{}, "EXTENSION_ACTION_FAILED"});
            instance->notifyChanged();
            return failedTask(error.detail);
        }
    };
    controls_->apply = [submit](auto action, const QString& id, const QString& path, const QString& digest) {
        return submit(action, id, path, digest, std::nullopt);
    };
    controls_->installReviewed = [this, owner, submit](const ui::ExtensionPreview& review) {
        const auto active = owner.identity();
        if (!active.hasValue()) return failedTask(active.error());
        if (review.item.builtin) return installBundled(review);
        const auto source = review.download
            ? std::optional<extensions::UpdateSource>{{review.sourceRepository, review.sourceRepositoryId}}
            : std::nullopt;
        std::optional<QString> verifiedLegacyHash;
        const auto legacy = legacySourceReviews_.find(review.path);
        if (legacy != legacySourceReviews_.end() && source) {
            const auto& proof = legacy->second;
            if (proof.staging.lock() != review.download || proof.source != *source ||
                proof.installedHash != review.installedHash || proof.candidateHash != review.sha256)
                return failedTask(unavailable(workspaceText("github.updateDoesNotMatch")));
            verifiedLegacyHash = proof.installedHash;
        }
        return submit(ExtensionAction::Install, review.item.id, review.path, review.sha256, review.installedHash,
                      source, std::move(verifiedLegacyHash), &review);
    };
    controls_->outputSources = [this, owner] {
        using Output = Result<std::vector<ui::ExtensionOutputSource>>;
        auto active = owner.identity();
        if (!active.hasValue()) return Output::failure(active.error());
        if (inputs_.closing()) return Output::failure(unavailable(workspaceText("extensions.workspaceClosed")));
        std::vector<ui::ExtensionOutputSource> sources;
        const auto resident = residents();
        sources.reserve(resident.size());
        for (const auto& entry : resident) sources.push_back(entry.second.outputSource);
        return Output::success(std::move(sources));
    };
    controls_->observe = [this, owner](std::function<void()> changed) -> std::shared_ptr<void> {
        if (!changed || !owner.identity().hasValue() || inputs_.closing()) return {};
        auto token = std::make_shared<std::function<void()>>(std::move(changed));
        observers_.push_back(token);
        return token;
    };
    configureOnlineControls();
}

WorkspaceExtensions::~WorkspaceExtensions()
{
    stopping_->store(true);
    githubAccount_.reset();
    nextCheck_.stop();
    nextPlatformCheck_.stop();
    // 队列中尚未开始的请求也需要收到取消并完成答复。
    requests_.waitForDone();
    transfers_.waitForDone();
}

GitHubAccountStatus WorkspaceExtensions::gitHubAccountStatus() const
{
    return githubAccount_->status();
}

GitHubAccountProfile WorkspaceExtensions::gitHubAccountProfile() const
{
    return githubAccount_->profile();
}

Result<void> WorkspaceExtensions::beginGitHubLogin()
{
    if (inputs_.closing()) return Result<void>::failure(unavailable(workspaceText("extensions.workspaceClosed")));
    return githubAccount_->begin();
}

Result<void> WorkspaceExtensions::beginGitHubAccountSelection()
{
    if (inputs_.closing()) return Result<void>::failure(unavailable(workspaceText("extensions.workspaceClosed")));
    return githubAccount_->begin(true);
}

Result<void> WorkspaceExtensions::confirmGitHubAccount()
{
    if (inputs_.closing()) return Result<void>::failure(unavailable(workspaceText("extensions.workspaceClosed")));
    return githubAccount_->confirm();
}

void WorkspaceExtensions::cancelGitHubLogin()
{
    githubAccount_->cancel();
}

Result<void> WorkspaceExtensions::disconnectGitHub()
{
    return githubAccount_->disconnect();
}

std::shared_ptr<void> WorkspaceExtensions::observeGitHubAccount(std::function<void()> changed)
{
    return controls_->observe(std::move(changed));
}

void WorkspaceExtensions::selectGitHubIdentity()
{
    const auto credential = githubAccount_->credential();
    if (credential == githubCredential_) return;

    if (credential) {
        github_ = github_->withCredentials(credential->token, credential->id,
            [weak = weak_from_this(), scheduler = inputs_.scheduler,
             account = std::weak_ptr<const github::AccountCredential>(credential)] {
                (void)scheduler->post({[weak, account] {
                    const auto self = weak.lock();
                    const auto credential = account.lock();
                    if (self && credential) self->githubAccount_->invalidate(credential);
                }, {}});
            });
    } else {
        github_ = github_->withCredentials({}, 0);
    }
    githubCredential_ = credential;
    metadataCancelled_->store(true);
    metadataCancelled_ = std::make_shared<std::atomic_bool>(false);
    checkTask_.reset();
    platformCheckTask_.reset();
    platformUpdate_.checking = false;
    platformUpdate_.error.clear();
}

void WorkspaceExtensions::gitHubAccountChanged()
{
    const auto previous = github_;
    selectGitHubIdentity();
    if (github_ != previous && githubCredential_ && !workspace_.expired() && platformUpdate_.supported) {
        QTimer::singleShot(0, &nextPlatformCheck_, [this, client = github_] {
            if (github_ == client) (void)checkPlatformUpdates();
        });
    }
    notifyChanged();
}

ui::ExtensionCancellation WorkspaceExtensions::metadataCancellation() const
{
    return [cancelled = metadataCancelled_] { return cancelled->load(); };
}

void WorkspaceExtensions::configureOnlineControls()
{
    const auto owner = owner_;
    controls_->findGitHub = [this, owner](QString link) {
        const auto active = owner.identity();
        if (!active.hasValue() || inputs_.closing()) {
            Promise<std::vector<ui::ExtensionRelease>> failure;
            failure.reject(active.hasValue() ? unavailable(workspaceText("extensions.workspaceClosed")) : active.error());
            return failure.task();
        }
        const auto contract = inputs_.workbenchContract;
        return githubJob<std::vector<ui::ExtensionRelease>>(requests_, stopping_, metadataCancellation(),
            [client = github_, link = std::move(link), contract](const auto& cancel) {
            using Output = Result<std::vector<ui::ExtensionRelease>>;
            const auto options = client->candidates(
                {link, {}, 0, github::ReleaseKind::Plugin, {}, contract}, cancel);
            if (!options.hasValue()) return Output::failure(options.error());
            std::vector<ui::ExtensionRelease> result;
            for (const auto& option : options.value()) result.push_back(onlineRelease(option));
            return Output::success(std::move(result));
        });
    };
    controls_->previewGitHub = [this, owner](auto release, auto cancellation, auto progress) {
        const auto active = owner.identity();
        if (!active.hasValue()) {
            Promise<ui::ExtensionPreview> failure;
            failure.reject(active.error());
            return failure.task();
        }
        return previewGitHub(std::move(release), std::move(cancellation), std::move(progress));
    };
    controls_->checkUpdates = [this, owner] {
        const auto active = owner.identity();
        return active.hasValue() ? checkUpdates() : failedTask(active.error());
    };
    controls_->availableUpdate = [this, owner](const QString& id) -> std::optional<ui::ExtensionRelease> {
        if (!owner.identity().hasValue() || inputs_.closing()) return {};
        if (id.isEmpty()) return platformUpdate_.candidate;
        const auto release = releases_.find(id);
        return release == releases_.end() ? std::nullopt : std::optional<ui::ExtensionRelease>{release->second};
    };
    platformUpdate_.currentVersion = inputs_.platformVersion;
    platformUpdate_.supported = inputs_.platformReleaseSource.has_value() && bool(inputs_.installPlatformUpdate);
    QFile changelog(QDir(QCoreApplication::applicationDirPath()).filePath("system/startup/CHANGELOG.md"));
    constexpr qint64 maxChangelog = 256 * 1024;
    if (changelog.open(QIODevice::ReadOnly) && changelog.size() <= maxChangelog) {
        const auto bytes = changelog.read(maxChangelog + 1);
        const auto markdown = QString::fromUtf8(bytes);
        if (bytes.size() <= maxChangelog && markdown.toUtf8() == bytes) platformUpdate_.currentMarkdown = markdown;
    }
    if (platformUpdate_.supported) {
        controls_->preparePlatformUpdate = [this, owner](auto cancellation, auto progress) {
            const auto active = owner.identity();
            if (!active.hasValue()) return failedTask(active.error());
            return preparePlatformUpdate(std::move(cancellation), std::move(progress));
        };
        controls_->installPlatformUpdate = [this, owner] {
            if (!owner.identity().hasValue() || inputs_.closing() || !readyPlatformSetup_)
                return Result<void>::failure(unavailable(workspaceText("github.noPlatformUpdate")));
            auto accepted = inputs_.installPlatformUpdate(*readyPlatformSetup_);
            if (!accepted.hasValue()) {
                readyPlatformSetup_.reset();
                readyPlatformUpdate_.reset();
            }
            return accepted;
        };
    }
    if (inputs_.platformUpdateResult) {
        controls_->platformUpdateResult = [this, owner] {
            return owner.identity().hasValue() ? inputs_.platformUpdateResult() : QString{};
        };
    }
    QObject::connect(&nextCheck_, &QTimer::timeout, &nextCheck_, [this] {
        nextCheck_.setInterval(24 * 60 * 60 * 1000);
        (void)checkUpdates();
    });
    nextPlatformCheck_.setInterval(24 * 60 * 60 * 1000);
    QObject::connect(&nextPlatformCheck_, &QTimer::timeout, &nextPlatformCheck_, [this] { (void)checkPlatformUpdates(); });
}

Task<qint64> WorkspaceExtensions::repositoryStars(QString extensionId)
{
    const auto reject = [](ErrorInfo error) {
        Promise<qint64> reply;
        reply.reject(std::move(error));
        return reply.task();
    };
    const auto active = owner_.identity();
    if (!active.hasValue()) return reject(active.error());
    if (inputs_.closing()) return reject(unavailable(workspaceText("extensions.workspaceClosed")));
    const auto matches = [&extensionId](const Package& package) { return package.moduleId == extensionId; };
    const auto declaredSource = [](const Package& package) {
        return package.updateSource.value_or(extensions::UpdateSource{package.repository, 0});
    };
    const auto bundled = std::find_if(inputs_.bundled.cbegin(), inputs_.bundled.cend(), matches);
    extensions::UpdateSource source;
    if (bundled != inputs_.bundled.cend()) {
        source = declaredSource(*bundled);
    } else {
        const auto installed = catalog_->installed();
        if (!installed.hasValue()) return reject(installed.error());
        const auto package = std::find_if(installed.value().cbegin(), installed.value().cend(), matches);
        if (package == installed.value().cend() || installationIdentity(inputs_.bundled, package->moduleId, package->pluginId))
            return reject(unavailable(workspaceText("extensions.extensionIsNoLongerInstalled")));
        source = declaredSource(*package);
    }
    if (source.repository.isEmpty()) return reject(unavailable(workspaceText("github.invalidLink")));
    return githubJob<qint64>(requests_, stopping_, metadataCancellation(), [client = github_, source = std::move(source)](const auto& cancel) {
        return client->repositoryStars(source.repository, source.repositoryId, cancel);
    });
}

Task<void> WorkspaceExtensions::checkUpdates()
{
    const auto active = owner_.identity();
    if (!active.hasValue()) return failedTask(active.error());
    if (inputs_.closing()) return failedTask(unavailable(workspaceText("extensions.workspaceClosed")));
    if (checkTask_ && !checkTask_->isReady()) return *checkTask_;
    const auto packages = catalog_->installed();
    if (!packages.hasValue()) return failedTask(packages.error());
    using Queries = std::map<QString, github::ReleaseQuery>;
    /** @brief 合并成功的更新候选和首个请求错误。 */
    struct Candidates {
        std::map<QString, std::optional<ui::ExtensionRelease>> releases;
        std::optional<ErrorInfo> error;
    };
    Queries queries;
    for (const auto& package : packages.value()) {
        const auto* source = updateAuthority(package);
        if (!source || installationIdentity(inputs_.bundled, package.moduleId, package.pluginId)) continue;
        queries.emplace(package.moduleId, github::ReleaseQuery{source->repository, package.version, source->repositoryId,
            github::ReleaseKind::Plugin, package.moduleId, inputs_.workbenchContract});
    }
    if (inputs_.stageBundledUpdate) {
        for (const auto& package : inputs_.bundled) {
            if (!package.updateSource || bundledPending_.count(package.moduleId)) continue;
            const auto& source = *package.updateSource;
            queries.emplace(package.moduleId, github::ReleaseQuery{source.repository, package.version, source.repositoryId,
                github::ReleaseKind::Plugin, package.moduleId, inputs_.workbenchContract, true, true, true});
        }
    }
    const auto work = githubJob<Candidates>(requests_, stopping_, metadataCancellation(), [client = github_, queries = std::move(queries)](const auto& cancel) {
        using Output = Result<Candidates>;
        Candidates results;
        for (const auto& [id, query] : queries) {
            auto release = client->resolve(query, cancel);
            if (!release.hasValue()) {
                if (!results.error) results.error = release.error();
                if (cancel()) break;
            } else if (release.value()) {
                results.releases.emplace(id, onlineRelease(*release.value(), id));
            } else {
                results.releases.emplace(id, std::nullopt);
            }
        }
        return Output::success(std::move(results));
    });
    Promise<void> reply;
    checkTask_ = reply.task();
    work.thenOn(inputs_.scheduler, [weak = weak_from_this(), client = github_, reply](const Result<Candidates>& result) {
        const auto self = weak.lock();
        if (!self || self->inputs_.closing()) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return;
        }
        if (client != self->github_) {
            reply.reject(unavailable(workspaceText("github.cancelled")));
            return;
        }
        if (!result.hasValue()) {
            reply.reject(result.error());
            return;
        }
        for (const auto& [id, release] : result.value().releases) {
            if (release) self->releases_.insert_or_assign(id, *release);
            else self->releases_.erase(id);
            self->installStateChanged(id);
        }
        self->notifyChanged();
        if (result.value().error) reply.reject(*result.value().error);
        else reply.resolve();
    });
    return *checkTask_;
}

Task<void> WorkspaceExtensions::checkPlatformUpdates()
{
    const auto active = owner_.identity();
    if (!active.hasValue()) return failedTask(active.error());
    if (inputs_.closing() || !platformUpdate_.supported)
        return failedTask(unavailable(workspaceText("github.noPlatformUpdate")));
    if (platformCheckTask_ && !platformCheckTask_->isReady()) return *platformCheckTask_;

    const auto& source = *inputs_.platformReleaseSource;
    const auto version = platformUpdate_.currentVersion;
    const bool needsCurrentNotes = platformUpdate_.currentMarkdown.isEmpty() && !version.isEmpty();
    github::ReleaseQuery query{source.source.repository, version, source.source.repositoryId, github::ReleaseKind::Platform};
    query.productId = source.productId;
    /** @brief 保留平台候选、当前版本说明和查询错误。 */
    struct Found {
        std::optional<github::ReleaseAsset> candidate;
        QString currentMarkdown;
        std::optional<ErrorInfo> error;
    };
    Promise<void> reply;
    platformCheckTask_ = reply.task();
    platformUpdate_.checking = true;
    platformUpdate_.error.clear();
    const auto weak = weak_from_this();
    const auto work = githubJob<Found>(requests_, stopping_, metadataCancellation(),
        [client = github_, query, needsCurrentNotes](const auto& cancel) {
            auto result = client->resolve(query, cancel);
            Found found;
            if (result.hasValue()) found.candidate = std::move(result).value();
            else found.error = result.error();
            if (needsCurrentNotes && !cancel()) {
                auto exact = query;
                exact.link += QStringLiteral("/releases/tag/v") + query.currentVersion;
                exact.currentVersion.clear();
                const auto current = client->resolve(exact, cancel);
                if (current.hasValue() && current.value()) found.currentMarkdown = current.value()->markdown;
            }
            return Result<Found>::success(std::move(found));
        });
    work.thenOn(inputs_.scheduler, [weak, client = github_, reply](const Result<Found>& result) {
        const auto self = weak.lock();
        if (!self || self->inputs_.closing()) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return;
        }
        if (client != self->github_) {
            reply.reject(unavailable(workspaceText("github.cancelled")));
            return;
        }
        auto& status = self->platformUpdate_;
        status.checking = false;
        status.checked = true;
        std::optional<ErrorInfo> error;
        if (result.hasValue()) {
            const auto& found = result.value();
            if (!found.currentMarkdown.isEmpty()) status.currentMarkdown = found.currentMarkdown;
            error = found.error;
            if (!error) {
                status.candidate = found.candidate ? std::optional{onlineRelease(*found.candidate, {})} : std::nullopt;
                status.candidateMarkdown = found.candidate ? found.candidate->markdown : QString{};
            }
        } else {
            error = result.error();
        }
        if (error) status.error = QString::fromStdString(error->message);
        self->notifyChanged();
        if (error) reply.reject(*error);
        else reply.resolve();
    });
    notifyChanged();
    return reply.task();
}

void WorkspaceExtensions::installStateChanged(const QString& id)
{
    const auto release = releases_.find(id);
    if (release == releases_.end() || id.isEmpty()) return;
    if (installationIdentity(inputs_.bundled, id)) {
        if (bundledPending_.count(id)) releases_.erase(release);
        return;
    }
    const auto installed = catalog_->installed();
    if (!installed.hasValue()) return;
    const auto current = std::find_if(installed.value().cbegin(), installed.value().cend(),
        [&id](const auto& package) { return package.moduleId == id; });
    const auto& candidate = release->second;
    const extensions::UpdateSource expected{candidate.repository, candidate.repositoryId};
    const auto* source = current == installed.value().cend() ? nullptr : updateAuthority(*current);
    if (!source || *source != expected ||
        QVersionNumber::fromString(current->version) >= QVersionNumber::fromString(candidate.version))
        releases_.erase(release);
}

Task<QString> WorkspaceExtensions::download(ui::ExtensionRelease release, std::shared_ptr<QTemporaryDir> staging,
                                            const QString& stagedName, qint64 sizeLimit, ui::ExtensionCancellation cancellation,
                                            ui::ExtensionProgress progress, std::optional<LegacyPackage> legacy)
{
    const auto path = staging->filePath(stagedName);
    const auto id = release.moduleId;
    auto deliverProgress = [weak = weak_from_this(), scheduler = inputs_.scheduler, id, progress = std::move(progress),
                            previous = qint64{-1}](qint64 received, qint64 total) mutable {
        const auto percentage = total > 0 ? received * 100 / total : qint64{0};
        if (previous == percentage) return;
        previous = percentage;
        (void)scheduler->post({[weak, id, progress, received, total] {
            const auto self = weak.lock();
            if (!self || self->inputs_.closing()) return;
            const auto state = self->downloads_.find(id);
            if (state != self->downloads_.end()) {
                state->second.received = received;
                state->second.total = total;
                self->notifyChanged();
            }
            if (progress) progress(received, total);
        }, {}});
    };
    return githubJob<QString>(transfers_, stopping_, std::move(cancellation),
        [client = github_, release = std::move(release), staging = std::move(staging), path, sizeLimit, legacy = std::move(legacy),
         progress = std::move(deliverProgress)]
        (const auto& cancel) {
            if (!staging->isValid()) return Result<QString>::failure(unavailable(workspaceText("github.cannotStageDownload")));
            if (legacy) {
                bool found = false;
                for (const auto& tag : {QLatin1Char('v') + legacy->version, legacy->version}) {
                    const github::ReleaseQuery query{release.repository + QStringLiteral("/releases/tag/") + tag,
                        {}, release.repositoryId, github::ReleaseKind::Plugin, release.moduleId};
                    const auto previous = client->candidates(query, cancel);
                    if (!previous.hasValue()) return Result<QString>::failure(previous.error());
                    const auto& assets = previous.value();
                    found = std::any_of(assets.cbegin(), assets.cend(), [&legacy](const auto& asset) {
                        return asset.version == legacy->version && asset.sha256 == legacy->hash;
                    });
                    if (found) break;
                }
                if (!found) return Result<QString>::failure(unavailable(workspaceText("github.updateDoesNotMatch")));
            }
            const github::ReleaseAsset asset{release.repository, release.version, release.name, release.sha256,
                release.repositoryId, release.bytes, QUrl::fromEncoded(release.url.toLatin1()),
                release.moduleId, release.workbenchVersion, release.workbenchContract, release.platform, {}};
            const auto result = client->download(asset, path, sizeLimit, cancel, progress);
            return result.hasValue() ? Result<QString>::success(path) : Result<QString>::failure(result.error());
        });
}

Task<ui::ExtensionPreview> WorkspaceExtensions::previewGitHub(ui::ExtensionRelease release,
    ui::ExtensionCancellation cancellation, ui::ExtensionProgress progress)
{
    Promise<ui::ExtensionPreview> reply;
    const auto active = owner_.identity();
    if (!active.hasValue() || inputs_.closing()) {
        reply.reject(active.hasValue() ? unavailable(workspaceText("extensions.workspaceClosed")) : active.error());
        return reply.task();
    }
    const auto id = release.moduleId;
    if (!release.name.endsWith(".pluginpkg", Qt::CaseInsensitive) || downloads_.count(id)) {
        reply.reject(unavailable(workspaceText("github.packageUnavailable")));
        return reply.task();
    }
    std::optional<LegacyPackage> legacy;
    if (!id.isEmpty() && !installationIdentity(inputs_.bundled, id)) {
        const auto installed = catalog_->installed();
        if (!installed.hasValue()) {
            reply.reject(installed.error());
            return reply.task();
        }
        const auto& packages = installed.value();
        const auto previous = std::find_if(packages.cbegin(), packages.cend(), [&id](const auto& item) { return item.moduleId == id; });
        if (previous != packages.cend() && previous->kind == "business" && !updateAuthority(*previous))
            legacy = LegacyPackage{previous->version, previous->packageHash};
    }
    if (!id.isEmpty()) {
        downloads_.emplace(id, ui::ExtensionUpdate{release.version, 0, release.bytes, true});
        notifyChanged();
    }
    auto stage = std::make_shared<QTemporaryDir>();
    constexpr qint64 maxPackage = 258 * 1024 * 1024;
    const auto downloadTask = download(release, stage, QStringLiteral("extension.pluginpkg"), maxPackage,
                                       cancellation, std::move(progress), legacy);
    downloadTask.thenOn(inputs_.scheduler, [weak = weak_from_this(), reply, release = std::move(release),
                                            stage = std::move(stage), cancellation = std::move(cancellation),
                                            verifiedLegacyHash = legacy ? legacy->hash : QString{}]
        (const Result<QString>& result) {
            const auto self = weak.lock();
            const bool tracked = self && self->downloads_.erase(release.moduleId) > 0;
            if (!self || self->inputs_.closing()) {
                reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
                return;
            }
            if (tracked) self->notifyChanged();
            if (!result.hasValue()) reply.reject(result.error());
            else if (cancellation && cancellation()) reply.reject(unavailable(workspaceText("github.cancelled")));
            else {
                Package inspected;
                auto review = self->reviewPackage(result.value(), &release, verifiedLegacyHash, &inspected);
                if (!review.hasValue()) reply.reject(review.error());
                else {
                    if (!verifiedLegacyHash.isEmpty()) {
                        auto& reviews = self->legacySourceReviews_;
                        for (auto entry = reviews.begin(); entry != reviews.end();) {
                            if (entry->second.staging.expired()) entry = reviews.erase(entry);
                            else ++entry;
                        }
                        reviews.insert_or_assign(result.value(), LegacySourceReview{stage,
                            {release.repository, release.repositoryId}, verifiedLegacyHash, review.value().sha256});
                    }
                    review.value().download = stage;
                    self->reviewCompanions(reply, std::move(review).value(), std::move(inspected.companions), cancellation);
                }
            }
        });
    return reply.task();
}

Task<void> WorkspaceExtensions::preparePlatformUpdate(ui::ExtensionCancellation cancellation, ui::ExtensionProgress progress)
{
    const auto active = owner_.identity();
    if (!active.hasValue()) return failedTask(active.error());
    if (inputs_.closing() || !platformUpdate_.supported || !platformUpdate_.candidate)
        return failedTask(unavailable(workspaceText("github.noPlatformUpdate")));
    const auto release = *platformUpdate_.candidate;
    if (readyPlatformSetup_ && readyPlatformSetup_->version == release.version && readyPlatformSetup_->sha256 == release.sha256)
        return completedTask();
    if (platformDownloading_) return failedTask(unavailable(workspaceText("github.packageUnavailable")));
    platformDownloading_ = true;
    auto stage = std::make_shared<QTemporaryDir>();
    constexpr qint64 maxInstaller = 512 * 1024 * 1024;
    Promise<void> reply;
    const auto work = download(release, stage, QStringLiteral("installer.exe"), maxInstaller,
                               cancellation, std::move(progress));
    work.thenOn(inputs_.scheduler, [weak = weak_from_this(), reply, release, stage = std::move(stage),
                                    cancellation = std::move(cancellation)](const Result<QString>& result) {
        const auto self = weak.lock();
        if (self) self->platformDownloading_ = false;
        if (!self || self->inputs_.closing()) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return;
        }
        if (!result.hasValue()) reply.reject(result.error());
        else if (cancellation && cancellation()) reply.reject(unavailable(workspaceText("github.cancelled")));
        else {
            self->readyPlatformSetup_ = PlatformUpdateSetup{result.value(), release.sha256, release.version};
            self->readyPlatformUpdate_ = stage;
            reply.resolve();
        }
    });
    return reply.task();
}

/** @brief 把单包换代的影响范围绑定到用户确认的归档和安装版本。 */
Result<ui::ExtensionPreview> WorkspaceExtensions::reviewPackage(const QString& path, const ui::ExtensionRelease* source,
                                                                const QString& verifiedLegacyHash, Package* inspected,
                                                                bool companion)
{
    using Output = Result<ui::ExtensionPreview>;
    const auto bundled = source && inputs_.stageBundledUpdate
        ? std::find_if(inputs_.bundled.cbegin(), inputs_.bundled.cend(), [source](const auto& item) { return item.moduleId == source->moduleId; })
        : inputs_.bundled.cend();
    const bool official = bundled != inputs_.bundled.cend();
    if (official) {
        const auto checkedRelease = releases_.find(bundled->moduleId);
        if (checkedRelease == releases_.end() || checkedRelease->second.sha256 != source->sha256)
            return Output::failure(unavailable(workspaceText("extensions.protectedOrMissingExtensionIdentity")));
    }
    const auto preview = [&]() -> Result<Package> {
        if (!official) return extensions::Catalog::preview(path);
        QTemporaryDir staging;
        if (!staging.isValid())
            return Result<Package>::failure(extensions::detail::packageError(
                workspaceText("extensions.cannotCreateAPrivatePackageStagingDirectory"), ErrorCode::ConfigIo));
        return extensions::detail::unpack(path, staging.path(), true);
    }();
    if (!preview.hasValue()) {
        writeLog(workspaceText("extensions.extensionPackagePreflightFailed").toStdString(), ui::OutputLevel::Error,
                 {{}, "EXTENSION_PREVIEW_FAILED"});
        return Output::failure(preview.error());
    }
    const auto& package = preview.value();
    if (!official && installationIdentity(inputs_.bundled, package.moduleId, package.pluginId))
        return Output::failure(unavailable(workspaceText("extensions.protectedOrMissingExtensionIdentity")));
    if (!supportsWorkbenchContract(package, inputs_.workbenchContract))
        return Output::failure(unavailable(workspaceText("github.invalidWorkbenchCompatibility")));
    const auto installed = official ? Result<QVector<Package>>::success({*bundled}) : catalog_->installed();
    if (!installed.hasValue()) return Output::failure(installed.error());
    ui::ExtensionPreview review;
    review.item = describe(package);
    review.path = path;
    review.sha256 = package.packageHash;
    review.item.builtin = official;
    for (const auto& previous : installed.value()) {
        if (previous.moduleId != package.moduleId) continue;
        review.installedVersion = previous.version;
        review.installedHash = previous.packageHash;
        if (source) {
            const std::optional<extensions::UpdateSource> origin{{source->repository, source->repositoryId}};
            const auto pinned = previous.updateSource ? previous.updateSource : previous.downloadedFrom;
            const bool attachLegacyBusiness = previous.kind == "business" && previous.publisher == package.publisher &&
                !package.publisher.isEmpty() && (pinned || previous.packageHash == verifiedLegacyHash);
            const bool attachFirstSource = (package.kind == "language" || attachLegacyBusiness) &&
                package.updateSource == origin;
            if ((pinned && pinned != origin) ||
                (!previous.updateSource && !attachFirstSource) ||
                previous.kind != package.kind || previous.pluginId != package.pluginId ||
                QVersionNumber::fromString(package.version) <= QVersionNumber::fromString(previous.version))
                return Output::failure(unavailable(workspaceText("github.updateDoesNotMatch")));
        }
        break;
    }
    if (source) {
        const extensions::UpdateSource origin{source->repository, source->repositoryId};
        if ((package.updateSource && *package.updateSource != origin) || package.packageHash != source->sha256 ||
            package.version != source->version || (!source->moduleId.isEmpty() && package.moduleId != source->moduleId))
            return Output::failure(unavailable(workspaceText("github.updateDoesNotMatch")));
        const bool wrongDescriptor = source->platform == QStringLiteral("any") ? package.kind != "language" :
            !source->platform.isEmpty() && (package.kind == "language" || package.workbenchVersion != source->workbenchVersion ||
                                            package.workbenchContract != source->workbenchContract);
        if (wrongDescriptor || (official && (source->platform != QStringLiteral("windows-x64") ||
            !package.updateSource || *package.updateSource != origin || package.pluginId != bundled->pluginId ||
            package.kind != bundled->kind)))
            return Output::failure(unavailable(workspaceText("github.invalidWorkbenchCompatibility")));
        review.sourceRepository = origin.repository;
        review.sourceRepositoryId = origin.repositoryId;
        review.workbenchVersion = source->workbenchVersion;
        review.workbenchContract = source->workbenchContract;
    } else if (package.updateSource) {
        review.sourceRepository = package.updateSource->repository;
        review.sourceRepositoryId = package.updateSource->repositoryId;
    }
    if (!package.companions.empty() && (official || !workspacePackage(package)))
        return Output::failure(unavailable(workspaceText("extensions.protectedOrMissingExtensionIdentity")));
    if (!official && !companion) {
        const auto current = residents();
        const auto live = current.find(package.moduleId);
        const auto mode = live == current.end() ? InstalledUpdateMode::OnRestart :
            installedUpdateMode(live->second.package, package, inputs_.workbenchContract);
        if (mode == InstalledUpdateMode::Conflict)
            return Output::failure(unavailable(workspaceText("github.updateDoesNotMatch")));
        if (mode == InstalledUpdateMode::WhenIdle) {
            if (review.installedHash != live->second.package.packageHash)
                return Output::failure(unavailable(workspaceText("extensions.theInstalledVersionChangedAfterPreviewReview")));
            if (!inputs_.previewInstalled || !inputs_.replaceInstalled)
                return Output::failure(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
            auto previewImpact = inputs_.previewInstalled(package.moduleId, package.packageHash);
            if (!previewImpact.hasValue()) return Output::failure(previewImpact.error());
            auto impact = std::move(previewImpact).value();
            if (impact.fingerprint.isEmpty())
                return Output::failure(unavailable(workspaceText("extensions.packageChangedSincePreview")));
            review.impactFingerprint = std::move(impact.fingerprint);
            review.affectedInstances = std::move(impact.instances);
            review.waitingForIdle = impact.waitingForIdle;
        }
    }
    if (inspected) *inspected = package;
    return Output::success(std::move(review));
}

void WorkspaceExtensions::reviewCompanions(Promise<ui::ExtensionPreview> reply, ui::ExtensionPreview root,
                                           std::vector<extensions::PackageCompanion> links, ui::ExtensionCancellation cancellation)
{
    if (links.empty()) { reply.resolve(std::move(root)); return; }
    const auto installed = catalog_->installed();
    if (!installed.hasValue()) { reply.reject(installed.error()); return; }
    std::vector<extensions::PackageCompanion> missing;
    for (const auto& link : links) {
        ui::ExtensionPreview review;
        review.item.id = review.item.name = link.moduleId;
        review.sourceRepository = link.repository;
        review.sourceRepositoryId = link.repositoryId;
        review.optional = link.optional;
        review.selected = false;
        const auto& packages = installed.value();
        const auto existing = std::find_if(packages.cbegin(), packages.cend(), [&](const auto& package) {
            return package.moduleId == link.moduleId;
        });
        const bool blocked = installationIdentity(inputs_.bundled, link.moduleId) ||
            (existing != packages.cend() && (existing->updateSource != extensions::UpdateSource{link.repository, link.repositoryId} ||
             QVersionNumber::fromString(existing->version) >= QVersionNumber::fromString(link.maxVersion)));
        if (!blocked && existing != packages.cend() && extensions::matchesCompanion(link, *existing) &&
            supportsWorkbenchContract(*existing, inputs_.workbenchContract)) {
            review.item = describe(*existing);
            review.sha256 = review.installedHash = existing->packageHash;
            review.installedVersion = existing->version;
            review.reuse = review.selected = true;
        } else if (!blocked) {
            missing.push_back(link);
        }
        root.companions.push_back(std::move(review));
    }
    const auto finish = [reply](ui::ExtensionPreview result) {
        for (const auto& item : result.companions) {
            if (!item.selected && !item.optional) {
                reply.reject(unavailable(workspaceText("extensions.companionMissing").arg(item.item.id, item.sourceRepository)));
                return;
            }
        }
        reply.resolve(std::move(result));
    };
    if (missing.empty()) { finish(std::move(root)); return; }
    const auto accept = [](ui::ExtensionPreview& parent, const extensions::PackageCompanion& link,
                           const Package& package, ui::ExtensionPreview candidate) {
        if (!extensions::matchesCompanion(link, package)) return;
        auto& rows = parent.companions;
        const auto slot = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.item.id == link.moduleId; });
        if (slot == rows.end() || slot->reuse ||
            (slot->selected && QVersionNumber::fromString(slot->item.version) >= QVersionNumber::fromString(candidate.item.version))) return;
        candidate.optional = link.optional;
        *slot = std::move(candidate);
    };
    if (!root.download) {
        const auto directory = QFileInfo(root.path).absoluteDir();
        const auto files = directory.entryInfoList({"*.pluginpkg"}, QDir::Files | QDir::NoSymLinks, QDir::Name);
        for (const auto& file : files) {
            if (file == QFileInfo(root.path)) continue;
            Package package;
            auto candidate = reviewPackage(file.absoluteFilePath(), nullptr, {}, &package, true);
            if (!candidate.hasValue()) continue;
            for (const auto& link : missing) {
                if (link.moduleId == package.moduleId) accept(root, link, package, std::move(candidate).value());
            }
        }
        finish(std::move(root));
        return;
    }

    // 工作线程只解析固定版本并核验字节，Qt 元数据留给宿主线程检查。
    /** @brief 固定下载来源及其暂存寿命，元数据在宿主线程核验。 */
    struct Downloaded {
        extensions::PackageCompanion link;
        ui::ExtensionRelease release;
        std::shared_ptr<QTemporaryDir> stage;
        QString path;
    };
    using Downloads = std::vector<Downloaded>;
    const auto contract = inputs_.workbenchContract;
    const auto work = githubJob<Downloads>(transfers_, stopping_, cancellation,
        [client = github_, missing = std::move(missing), contract](const auto& cancelled) {
        using Output = Result<Downloads>;
        Downloads downloads;
        for (const auto& link : missing) {
            if (cancelled()) return Output::failure(unavailable(workspaceText("github.cancelled")));
            const auto releases = client->candidates({link.repository, {}, link.repositoryId, github::ReleaseKind::Plugin,
                link.moduleId, contract, true, true, true}, cancelled);
            if (!releases.hasValue()) {
                if (!link.optional) return Output::failure(releases.error());
                continue;
            }
            const auto& assets = releases.value();
            const auto found = std::find_if(assets.begin(), assets.end(), [&](const auto& asset) {
                const auto version = QVersionNumber::fromString(asset.version);
                return version >= QVersionNumber::fromString(link.minVersion) &&
                    version < QVersionNumber::fromString(link.maxVersion) && asset.moduleId == link.moduleId &&
                    extensions::UpdateSource{asset.repository, asset.repositoryId} == extensions::UpdateSource{link.repository, link.repositoryId};
            });
            if (found == assets.end()) continue;
            auto stage = std::make_shared<QTemporaryDir>();
            if (!stage->isValid()) return Output::failure(unavailable(workspaceText("github.cannotStageDownload")));
            const auto path = stage->filePath("extension.pluginpkg");
            const auto downloaded = client->download(*found, path, 258 * 1024 * 1024, cancelled);
            if (!downloaded.hasValue()) {
                if (!link.optional) return Output::failure(downloaded.error());
                continue;
            }
            downloads.push_back({link, onlineRelease(*found), stage, path});
        }
        return Output::success(std::move(downloads));
    });
    work.thenOn(inputs_.scheduler, [weak = weak_from_this(), reply, root = std::move(root),
                                   accept, finish, cancellation](const Result<Downloads>& result) mutable {
        const auto self = weak.lock();
        if (!self || !self->owner_.identity().hasValue() || self->inputs_.closing()) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return;
        }
        if (cancellation && cancellation()) { reply.reject(unavailable(workspaceText("github.cancelled"))); return; }
        if (!result.hasValue()) { reply.reject(result.error()); return; }
        for (const auto& file : result.value()) {
            Package package;
            auto candidate = self->reviewPackage(file.path, &file.release, {}, &package, true);
            if (!candidate.hasValue()) {
                if (!file.link.optional) { reply.reject(candidate.error()); return; }
                continue;
            }
            candidate.value().download = file.stage;
            accept(root, file.link, package, std::move(candidate).value());
        }
        finish(std::move(root));
    });
}

Task<void> WorkspaceExtensions::installBundled(const ui::ExtensionPreview& review)
{
    const auto& id = review.item.id;
    const auto release = releases_.find(id);
    if (inputs_.closing() || !inputs_.stageBundledUpdate || applying_ || !review.download ||
        bundledPending_.count(id) || release == releases_.end() || release->second.sha256 != review.sha256)
        return failedTask(unavailable(workspaceText("github.packageUnavailable")));
    QScopedValueRollback<bool> mutation(applying_, true);
    const auto staged = inputs_.stageBundledUpdate({id, review.path, review.sha256, review.installedHash,
        {review.sourceRepository, review.sourceRepositoryId}, review.workbenchVersion, review.workbenchContract});
    if (!staged.hasValue()) return failedTask(staged.error());
    bundledPending_.emplace(id, review.item.version);
    installStateChanged(id);
    notifyChanged();
    return completedTask();
}

void WorkspaceExtensions::describeUpdate(ExtensionItem& item) const
{
    if (const auto pending = bundledPending_.find(item.id); pending != bundledPending_.end()) {
        item.pending = true;
        item.state = workspaceText("github.bundledUpdateReady").arg(pending->second);
        if (std::find(item.actions.begin(), item.actions.end(), ExtensionAction::Restart) == item.actions.end())
            item.actions.push_back(ExtensionAction::Restart);
        return;
    }
    const auto downloading = downloads_.find(item.id);
    const auto release = releases_.find(item.id);
    if (downloading != downloads_.end()) item.update = downloading->second;
    else if (release != releases_.end()) item.update = ui::ExtensionUpdate{release->second.version};
    if (item.update) item.actions.push_back(ExtensionAction::Update);
}

void WorkspaceExtensions::bindWorkspace(std::weak_ptr<WorkspaceAccess> access)
{
    workspace_ = std::move(access);
    selectGitHubIdentity();
    if (!workspace_.expired() && !nextCheck_.isActive()) nextCheck_.start(30000);
    if (!workspace_.expired() && platformUpdate_.supported && !nextPlatformCheck_.isActive()) {
        nextPlatformCheck_.start();
        QTimer::singleShot(0, &nextPlatformCheck_, [this] { if (!workspace_.expired()) (void)checkPlatformUpdates(); });
    }
    notifyChanged();
}

bool WorkspaceExtensions::canDetach() const
{
    return !applying_ && (!workspaceMutation_ || workspaceMutation_->isReady());
}

std::shared_ptr<WorkspaceAccess> WorkspaceExtensions::workspace() const
{
    auto access = workspace_.lock();
    if (!access || !owner_.identity().hasValue())
        throw StartupError(unavailable(workspaceText("extensions.workspaceClosed")));
    return access;
}

std::map<QString, WorkspaceResident> WorkspaceExtensions::residents() const
{
    if (const auto access = workspace_.lock()) return access->residents();
    return {};
}

ui::Localization WorkspaceExtensions::resolveLocalization(const Package& package) const
{
    return packageLocalization(package, activeLanguage_, *catalog_);
}

void WorkspaceExtensions::setActiveDesktop(const Package& package)
{
    activeDesktop_ = ActiveDesktop{package.moduleId, package.sha256, package.localizationHash};
    notifyChanged();
}

void WorkspaceExtensions::notifyChanged()
{
    observers_.erase(std::remove_if(observers_.begin(), observers_.end(), [](const auto& subscription) {
        return subscription.expired();
    }), observers_.end());
    const auto subscriptions = observers_;
    for (const auto& subscription : subscriptions) {
        if (auto callback = subscription.lock()) {
            try { (*callback)(); }
            catch (...) { /* 展示回调失败不影响其他订阅者。 */ }
        }
    }
}

void WorkspaceExtensions::writeLog(std::string text, ui::OutputLevel level, ui::OutputDiagnostic diagnostic) const
{
    if (inputs_.writeLog) (void)inputs_.writeLog(std::move(text), level, std::move(diagnostic));
}

std::vector<ExtensionItem> WorkspaceExtensions::inventory() const
{
    using A = ExtensionAction;
    const auto* bundledDesktop = defaultDesktop(inputs_.bundled);
    const auto current = inputs_.selected();
    const auto preference = inputs_.requested();
    auto next = preference.hasValue() ? preference.value() : QString{};
    if (!preference.hasValue() && bundledDesktop) next = bundledDesktop->moduleId;
    const auto desktopStatus = [&](ExtensionItem& item) {
        item.current = item.id == current;
        item.defaultOnNextLaunch = item.id == next;
        item.pending = (item.defaultOnNextLaunch && current != next) || (item.current && !item.builtin &&
                       activeDesktop_ && item.pending);
        item.state = item.pending ? plugin_runtime::workspaceText("extensions.takesEffectAfterRestart")
                                  : item.current ? plugin_runtime::workspaceText("extensions.currentDesktop") : plugin_runtime::workspaceText("extensions.available");
        if (item.pending) item.actions.push_back(A::Restart);
        if (!item.defaultOnNextLaunch) item.actions.push_back(A::UseDesktop);
    };
    std::vector<ExtensionItem> items;
    if (bundledDesktop) {
        auto item = describe(*bundledDesktop);
        item.builtin = true;
        desktopStatus(item);
        describeUpdate(item);
        items.push_back(std::move(item));
    }
    for (const auto& package : inputs_.bundled) {
        if (&package == bundledDesktop) continue;
        auto item = describe(package);
        item.builtin = true;
        if (item.kind == ui::ExtensionKind::Service) item.enablement = ui::ExtensionEnablement::Enabled;
        item.state = plugin_runtime::workspaceText("extensions.managedByInstallation");
        describeUpdate(item);
        items.push_back(std::move(item));
    }
    const auto resident = residents();
    const auto desired = !workspace_.expired() ? checked(workspace()->snapshot()).coordinator.desired : nullptr;
    extensions::LanguageSelection requestedLanguage;
    const auto packages = checked(catalog_->installed(&requestedLanguage));
    std::set<std::string> described;
    for (const auto& package : packages) {
        if (installationIdentity(inputs_.bundled, package.moduleId, package.pluginId)) continue;
        auto item = describe(package);
        const auto plugin = package.pluginId.toStdString();
        const auto live = resident.find(package.moduleId);
        if (item.kind == ui::ExtensionKind::Desktop) {
            item.pending = !activeDesktop_ || activeDesktop_->moduleId != package.moduleId ||
                           activeDesktop_->hash != package.sha256 ||
                           activeDesktop_->localizationHash != package.localizationHash;
            desktopStatus(item);
        } else if (item.kind == ui::ExtensionKind::Language) {
            item.current = package.moduleId == activeLanguage_.moduleId;
            item.defaultOnNextLaunch = package.moduleId == requestedLanguage.moduleId;
            item.enablement = item.defaultOnNextLaunch ? ui::ExtensionEnablement::Enabled : ui::ExtensionEnablement::Disabled;
            item.pending = item.current != item.defaultOnNextLaunch ||
                           (item.current && package.sha256 != activeLanguage_.sha256);
            item.missing = item.defaultOnNextLaunch ? !requestedLanguage.resourceValid : !QFileInfo::exists(package.resourcePath);
            item.state = item.missing ? plugin_runtime::workspaceText("extensions.repairRequired")
                       : item.pending ? plugin_runtime::workspaceText("extensions.takesEffectAfterRestart")
                       : item.current ? plugin_runtime::workspaceText("language.currentDisplayLanguage")
                                      : plugin_runtime::workspaceText("extensions.installed");
            if (item.defaultOnNextLaunch) item.actions.push_back(A::Disable);
            else if (!item.missing) item.actions.push_back(A::Enable);
            if (item.pending && !item.missing) item.actions.push_back(A::Restart);
        } else {
            described.insert(plugin);
            bool enabled = false, disabled = false;
            if (desired) {
                for (const auto& row : desired->source().structure().entries()) {
                    if (row.second.plugin != plugin) continue;
                    ++item.instances;
                    if (row.second.disabled) disabled = true;
                    else enabled = true;
                }
            }
            item.enablement = enabled ? (disabled ? ui::ExtensionEnablement::Mixed : ui::ExtensionEnablement::Enabled)
                                      : ui::ExtensionEnablement::Disabled;
            item.missing = !QFileInfo::exists(package.manifestPath) ||
                           (desired && desired->pluginUnavailable(plugin));
            item.pending = live != resident.end() && !matchesRunningPackage(live->second.package, package);
            if (item.pending) {
                item.state = plugin_runtime::workspaceText("extensions.installedRestartToReplace").arg(package.version, live->second.package.version);
                item.actions.push_back(A::Restart);
            } else if (item.missing) {
                item.state = plugin_runtime::workspaceText("extensions.repairRequired");
            } else {
                if (enabled && disabled) item.state = plugin_runtime::workspaceText("extensions.someInstancesEnabled");
                else if (enabled) item.state = plugin_runtime::workspaceText("extensions.enabledInThisWorkspace");
                else item.state = item.instances ? plugin_runtime::workspaceText("extensions.disabledInThisWorkspace") : plugin_runtime::workspaceText("extensions.installed");
                if (!workspace_.expired() && (!item.instances || disabled)) item.actions.push_back(A::Enable);
                if (live != resident.end()) item.actions.push_back(A::AddInstance);
                if (item.instances) item.actions.push_back(A::Configure);
                if (enabled) item.actions.push_back(A::Disable);
            }
            if (item.instances) item.actions.push_back(A::ShowLogs);
        }
        item.actions.push_back(A::Install);
        describeUpdate(item);
        if (item.kind != ui::ExtensionKind::Desktop || !item.current) item.actions.push_back(A::Uninstall);
        if (item.instances && workspacePackage(package) &&
            (live == resident.end() || !live->second.package.packageHash.isEmpty()))
            item.actions.push_back(A::UninstallAndRemoveWorkspaceConfig);
        if (!item.pending && !item.missing && workspacePackage(package) && canDeleteData(package))
            item.actions.push_back(A::UninstallAndDeleteData);
        items.push_back(std::move(item));
    }
    // 开发清单不在安装目录中，实例卡片仍使用真实模块身份并提供运行操作。
    for (const auto& record : resident) {
        const auto& package = record.second.package;
        const auto plugin = package.pluginId.toStdString();
        if (!package.packageHash.isEmpty() || described.count(plugin)) continue;
        auto item = describe(package);
        item.state = plugin_runtime::workspaceText("extensions.developmentMode");
        item.description = plugin_runtime::workspaceText("extensions.localDevelopmentModuleLoadedFromALaunch");
        if (desired) {
            const auto& entries = desired->source().structure().entries();
            item.instances = static_cast<int>(std::count_if(entries.begin(), entries.end(), [&](const auto& row) {
                return row.second.plugin == plugin;
            }));
        }
        item.actions = {A::AddInstance};
        if (item.instances) {
            item.actions.push_back(A::Configure);
            item.actions.push_back(A::ShowLogs);
        }
        described.insert(plugin);
        items.push_back(std::move(item));
    }
    if (desired) {
        std::map<std::string, ExtensionItem> missing;
        for (const auto& row : desired->source().structure().entries()) {
            const auto& entry = row.second;
            if (described.count(entry.plugin)) continue;
            const auto live = std::find_if(resident.begin(), resident.end(), [&](const auto& pair) {
                return pair.second.package.pluginId.toStdString() == entry.plugin && !pair.second.package.packageHash.isEmpty();
            });
            if (!desired->pluginUnavailable(entry.plugin) && live == resident.end()) continue;
            auto& item = missing[entry.plugin];
            item.id = item.name = live != resident.end() ? live->first : QString::fromStdString(entry.module);
            item.pluginId = QString::fromStdString(entry.plugin);
            item.legacyReference = entry.module == "extension" && live == resident.end();
            if (item.legacyReference) {
                item.id = "extension/" + item.pluginId;
                item.name = item.pluginId;
            }
            item.state = plugin_runtime::workspaceText("extensions.workspaceReferenceIsMissingReinstallToRestore");
            item.missing = true;
            item.actions = {A::Install, A::ShowLogs};
            if (!desired->pluginUnavailable(entry.plugin)) {
                item.pending = true;
                item.state = plugin_runtime::workspaceText("extensions.removedFromTheUserCatalogTakesEffect");
                item.actions.insert(item.actions.begin(), A::Restart);
            }
            ++item.instances;
        }
        for (auto& row : missing) {
            auto& item = row.second;
            const auto repeated = std::count_if(missing.begin(), missing.end(), [&](const auto& other) {
                return other.second.id == item.id;
            });
            const bool installedIdentity = std::any_of(items.begin(), items.end(), [&](const auto& other) {
                return other.id == item.id || other.pluginId == item.pluginId;
            });
            if (repeated == 1 && !installedIdentity && !installationIdentity(inputs_.bundled, item.id, item.pluginId))
                item.actions.push_back(A::Uninstall);
        }
        for (auto& row : missing) items.push_back(std::move(row.second));
    }
    return items;
}

Task<void> WorkspaceExtensions::reconcile(const loader::ParsedConfiguration& desired)
{
    return saveAfterReconcile(checked(workspace()->apply(desired)));
}

Task<void> WorkspaceExtensions::saveAfterReconcile(const loader::AcceptedTarget& accepted,
                                                   bool requireApplied)
{
    Promise<void> reply;
    accepted.settled.thenOn(inputs_.scheduler, [owner = owner_, session = workspace(), scheduler = inputs_.scheduler,
                                               reply, requireApplied,
                                               revision = accepted.revision](const Result<loader::PlanReport>& plan) {
        auto active = owner.identity();
        if (!active.hasValue()) { reply.reject(active.error()); return; }
        if (!plan.hasValue()) { reply.reject(plan.error()); return; }
        if (plan.value().outcome != loader::PlanOutcome::Applied &&
            (requireApplied || plan.value().outcome != loader::PlanOutcome::Pending)) {
            reply.reject(plan.value().errors.empty() ? unavailable(workspaceText("extensions.workspaceChangeDidNotFinish")) : plan.value().errors.front());
            return;
        }
        auto save = session->save(revision);
        if (!save.hasValue()) { reply.reject(save.error()); return; }
        save.value().thenOn(scheduler, [reply](const Result<loader::SaveReport>& result) {
            if (!result.hasValue()) reply.reject(result.error());
            else if (result.value().outcome == loader::SaveOutcome::Written || result.value().outcome == loader::SaveOutcome::Unchanged)
                reply.resolve();
            else reply.reject(result.value().error.value_or(unavailable(workspaceText("extensions.workspaceChangesCouldNotBeSaved"))));
        });
    });
    return reply.task();
}

Task<void> WorkspaceExtensions::removeWorkspaceReferences(std::shared_ptr<const loader::ValidatedCandidate> original,
    const std::string& plugin, const std::string& alias, std::function<Result<void>(WorkspaceExtensions&)> commit,
    bool requireApplied)
{
    const auto& source = original->source();
    const auto& entries = source.structure().entries();
    if (std::none_of(entries.begin(), entries.end(), [&](const auto& row) {
            return row.second.plugin == plugin && row.second.module == alias;
        })) {
        if (commit) checked(commit(*this));
        return completedTask();
    }
    const auto target = checked(loader::removeConfigurationEntries(source, plugin, alias));
    return applyAndCommit(std::move(original), target, std::move(commit), requireApplied);
}

Task<void> WorkspaceExtensions::applyAndCommit(std::shared_ptr<const loader::ValidatedCandidate> original,
                                              const loader::ParsedConfiguration& target,
                                              std::function<Result<void>(WorkspaceExtensions&)> commit, bool requireApplied,
                                              std::function<Result<void>(WorkspaceExtensions&)> beforeRollback,
                                              std::function<Result<void>()> discard)
{
    const auto workspace = this->workspace();
    const auto accepted = checked(workspace->apply(target));
    Promise<void> reply;
    const auto task = reply.task();
    saveAfterReconcile(accepted, requireApplied).thenOn(inputs_.scheduler, [weak = weak_from_this(), workspace, original = std::move(original),
                                                          revision = accepted.revision, commit = std::move(commit), reply,
                                                          beforeRollback = std::move(beforeRollback), discard = std::move(discard)]
                                                         (const Result<void>& saved) {
        const auto self = weak.lock();
        if (!self || !self->owner_.identity().hasValue() || self->inputs_.closing() || self->workspace_.lock() != workspace) {
            reply.reject(unavailable(workspaceText("extensions.workspaceClosed")));
            return;
        }
        const auto snapshot = workspace->snapshot();
        if (!snapshot.hasValue()) { reply.reject(snapshot.error()); return; }
        if (snapshot.value().coordinator.desiredRevision != revision) {
            reply.reject(unavailable(workspaceText("extensions.workspaceChangeDidNotFinish")));
            return;
        }
        const auto result = saved.hasValue() && commit ? commit(*self) : saved;
        if (result.hasValue()) { reply.resolve(); return; }

        // 仅在修订未变化时恢复目标。写盘失败保留外部编辑，目录提交失败则回写原目标。
        const auto rollback = [&]() -> Task<void> {
            if (beforeRollback) checked(beforeRollback(*self));
            const auto prior = checked(workspace->apply(original->source()));
            if (saved.hasValue()) return self->saveAfterReconcile(prior);
            return prior.settled.thenOn(self->inputs_.scheduler, [](const Result<loader::PlanReport>& result) {
                checked(result);
            });
        };
        try {
            // 持有撤销入口直到回滚结算，避免工作区仍为新版本时提前释放目录写锁。
            rollback().thenOn(self->inputs_.scheduler,
                [reply, failure = result.error(), discard](const Result<void>& restored) {
                    if (!restored.hasValue()) {
                        reply.reject(restored.error());
                        return;
                    }
                    auto error = failure;
                    if (discard) {
                        const auto aborted = discard();
                        if (!aborted.hasValue()) error.causes.push_back(aborted.error());
                    }
                    reply.reject(std::move(error));
                });
        } catch (const StartupError& error) {
            reply.reject(error.detail);
        }
    });
    return task;
}

Result<void> WorkspaceExtensions::unregisterWorkspacePackage(const Package& package, const QString& digest,
                                                               const std::string& alias,
                                                               const std::function<Result<void>()>& remove)
{
    const auto commit = [&] { return remove ? remove() : catalog_->remove(package.moduleId, digest); };
    const auto plugin = package.pluginId.toStdString();
    const auto access = workspace();
    const auto module = access->module(plugin);
    if (!module.hasValue()) return commit();
    if (module.value().alias != alias || module.value().manifest != "module.json")
        return Result<void>::failure(unavailable(workspaceText("extensions.workspaceReferenceBelongsToADifferentModule")));
    const auto resident = residents();
    if (!resident.count(package.moduleId))
        return Result<void>::failure(unavailable(workspaceText("extensions.workspaceChangeDidNotFinish")));
    const auto detached = access->setAvailable(plugin, module.value(), false);
    if (!detached.hasValue()) return detached;
    const auto removed = commit();
    if (!removed.hasValue()) {
        const auto restored = access->setAvailable(plugin, module.value(), true);
        if (!restored.hasValue()) return restored;
    }
    return removed;
}

bool WorkspaceExtensions::canDeleteData(const Package& package) const
{
    const auto access = workspace_.lock();
    if (!dataUninstall_ || !access || !access->tracksDataRemoval()) return false;
    bool supported = false;
    const auto available = dataUninstall_->withService([&](const WorkspacePluginDataUninstall& service) {
        const auto result = service.canDeleteLocalData(package);
        supported = result.hasValue() && result.value();
    });
    return available.hasValue() && supported;
}

Task<void> WorkspaceExtensions::uninstallAndDeleteData(const Package& package, const QString& digest,
    std::shared_ptr<const loader::ValidatedCandidate> desired)
{
    const auto resident = residents();
    const auto live = resident.find(package.moduleId);
    if (!desired || !workspacePackage(package) || !canDeleteData(package) ||
        (live != resident.end() && !matchesRunningPackage(live->second.package, package)))
        return failedTask(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
    if (package.packageHash != digest)
        return failedTask(unavailable(workspaceText("extensions.theInstalledVersionChangedReviewItBefore")));
    const auto plan = checked(workspace()->planDataRemoval(package));
    const auto commit = [package, digest, plan](WorkspaceExtensions& self) {
        const auto remove = [&] {
            return self.catalog_->removeInstallation(package.moduleId, digest, [&] {
                const auto changed = plan->applyOffline();
                if (!changed.hasValue()) return changed;
                std::optional<Result<void>> deleted;
                const auto called = self.dataUninstall_->withService([&](const WorkspacePluginDataUninstall& service) {
                    deleted.emplace(service.deleteLocalData(package, plan->configurations));
                });
                return called.hasValue() ? *deleted : called;
            });
        };
        auto removed = plan->currentAlias.empty() ? remove() :
            self.unregisterWorkspacePackage(package, digest, plan->currentAlias, remove);
        if (!removed.hasValue()) {
            const auto restored = plan->restoreOffline();
            if (!restored.hasValue()) {
                auto error = removed.error();
                error.causes.push_back(restored.error());
                return Result<void>::failure(std::move(error));
            }
        }
        return removed;
    };
    if (plan->currentAlias.empty()) {
        checked(commit(*this));
        return completedTask();
    }
    return removeWorkspaceReferences(std::move(desired), package.pluginId.toStdString(), plan->currentAlias, commit, true);
}

Task<void> WorkspaceExtensions::updateInstances(const Package& package, Activation action)
{
    const auto snapshot = checked(workspace()->snapshot());
    const auto target = snapshot.coordinator.desired;
    const auto resident = residents();
    const auto live = resident.find(package.moduleId);
    if (live != resident.end() && !matchesRunningPackage(live->second.package, package))
        return completedTask(); // 用户目录已为下一次进程启动选定新映像。
    return reconcile(configureInstalled(package, target->source(), *target, action));
}

loader::ParsedConfiguration WorkspaceExtensions::configureInstalled(const Package& package,
    const loader::ParsedConfiguration& source, const loader::ValidatedCandidate& target, Activation action)
{
    const auto plugin = package.pluginId.toStdString();
    const auto access = workspace();
    const auto existing = access->module(plugin);
    loader::PluginModule location;
    if (target.pluginUnavailable(plugin) || !existing.hasValue()) {
        const auto alias = moduleAlias(source, package);
        if (alias != package.moduleId.toStdString() && alias != "extension")
            throw StartupError(unavailable(workspaceText("extensions.workspaceReferenceBelongsToADifferentModule")));
        location = checked(access->attach(package, alias));
        // 在新实例能写入之前向观察者发布其来源。
        notifyChanged();
    } else location = existing.value();
    std::optional<loader::ParsedConfiguration> changed(source);
    bool referenced = false;
    for (const auto& row : source.structure().entries()) {
        if (row.second.plugin != plugin) continue;
        referenced = true;
        // 重新安装保留原工作区的启停意图，只有显式启停操作才改写。
        if (action != Activation::AfterInstall && row.second.disabled == (action == Activation::Enable))
            changed.emplace(checked(loader::setEntryEnabled(*changed, row.first, action == Activation::Enable)));
    }
    if (!referenced && action != Activation::Disable) {
        auto id = plugin;
        for (int ordinal = 2; source.structure().entries().count(id); ++ordinal)
            id = plugin + "-" + std::to_string(ordinal);
        changed.emplace(checked(loader::addConfigurationEntry(*changed, id, plugin,
            package.defaultConfig.isEmpty() ? "{}" : package.defaultConfig.toStdString(), {},
            location)));
    }
    return std::move(*changed);
}

Task<void> WorkspaceExtensions::installLinked(const ui::ExtensionPreview& review, const Package& root,
    std::shared_ptr<const loader::ValidatedCandidate> desired, std::optional<QString> verifiedLegacyHash)
{
    const auto rejected = [] { return failedTask(unavailable(workspaceText("extensions.packageChangedSincePreview"))); };
    if (review.companions.size() != root.companions.size() || review.reuse || !review.selected) return rejected();
    std::vector<extensions::ReviewedPackage> selected;
    const auto append = [&selected](const ui::ExtensionPreview& entry, std::optional<QString> legacy = {}) {
        std::optional<extensions::UpdateSource> source;
        if (entry.download) source = extensions::UpdateSource{entry.sourceRepository, entry.sourceRepositoryId};
        selected.push_back({entry.path, entry.sha256, entry.item.id, entry.installedHash, source, legacy, entry.reuse});
    };
    append(review, std::move(verifiedLegacyHash));
    for (std::size_t i = 0; i < root.companions.size(); ++i) {
        const auto& link = root.companions[i];
        const auto& entry = review.companions[i];
        if (entry.item.id != link.moduleId || entry.optional != link.optional || !entry.companions.empty() ||
            extensions::UpdateSource{entry.sourceRepository, entry.sourceRepositoryId} !=
                extensions::UpdateSource{link.repository, link.repositoryId}) return rejected();
        if (!entry.selected && link.optional) continue;
        if (!entry.selected || entry.sha256.isEmpty() || (!entry.reuse && bool(entry.download) != bool(review.download))) return rejected();
        if (!entry.reuse && !review.download &&
            QFileInfo(entry.path).canonicalPath() != QFileInfo(review.path).canonicalPath()) return rejected();
        append(entry);
    }
    auto prepared = checked(catalog_->prepareLinkedInstall(selected));
    for (const auto& package : prepared.packages) {
        if (!workspacePackage(package) || installationIdentity(inputs_.bundled, package.moduleId, package.pluginId) ||
            !supportsWorkbenchContract(package, inputs_.workbenchContract)) return rejected();
    }
    const auto publish = [commit = std::move(prepared.commit)](WorkspaceExtensions&) { return commit(); };
    if (!desired) {
        checked(publish(*this));
        return completedTask();
    }
    std::optional<loader::ParsedConfiguration> target(desired->source());
    std::vector<std::string> newlyAvailable;
    for (const auto& package : prepared.packages) {
        const auto plugin = package.pluginId.toStdString();
        if (!workspace()->module(plugin).hasValue()) newlyAvailable.push_back(plugin);
    }
    // 恢复原工作区前先撤销新增定义，防止失败的联装激活原本未解析的引用。
    const auto restore = [newlyAvailable](WorkspaceExtensions& manager) {
        const auto access = manager.workspace();
        for (const auto& plugin : newlyAvailable) {
            const auto module = access->module(plugin);
            if (!module.hasValue()) continue;
            auto detached = access->setAvailable(plugin, module.value(), false);
            if (!detached.hasValue()) return detached;
        }
        return Result<void>::success();
    };
    try {
        const auto resident = residents();
        // 先配置提供者，保留已停用实例的原有意图。
        for (auto it = prepared.packages.crbegin(); it != prepared.packages.crend(); ++it) {
            const auto live = resident.find(it->moduleId);
            if (live != resident.end() && !matchesRunningPackage(live->second.package, *it)) continue;
            target.emplace(configureInstalled(*it, *target, *desired, Activation::AfterInstall));
        }
        checked(prepared.bindWorkspace(target->normalizedYaml(), desired->source().normalizedYaml()));
        return applyAndCommit(std::move(desired), *target, publish, false, restore, std::move(prepared.abort));
    } catch (const StartupError&) {
        checked(restore(*this));
        throw;
    }
}

Task<void> WorkspaceExtensions::apply(ExtensionAction action, const QString& id, const QString& path, const QString& digest,
                                      std::optional<QString> expectedInstalledHash,
                                      std::optional<extensions::UpdateSource> downloadedFrom,
                                      std::optional<QString> verifiedLegacyHash, const ui::ExtensionPreview* selection)
{
    using A = ExtensionAction;
    if (inputs_.closing()) return failedTask(unavailable(workspaceText("extensions.workspaceIsUnavailable")));
    std::shared_ptr<const loader::ValidatedCandidate> desired;
    if (!workspace_.expired()) {
        const auto state = checked(workspace()->snapshot());
        if (!state.coordinator.desired || state.coordinator.activeRevision)
            return failedTask(unavailable(workspaceText("extensions.workspaceChangesAreInProgressRetryWhen")));
        desired = state.coordinator.desired;
    }
    if (action == A::Restart) {
        auto result = inputs_.restart();
        return result.hasValue() ? completedTask() : failedTask(result.error());
    }
    const auto* bundledDesktop = defaultDesktop(inputs_.bundled);
    if (action == A::UseDesktop && bundledDesktop && id == bundledDesktop->moduleId) {
        checked(inputs_.select(id));
        return completedTask();
    }
    if (id.isEmpty() || installationIdentity(inputs_.bundled, id))
        return failedTask(unavailable(workspaceText("extensions.protectedOrMissingExtensionIdentity")));
    if (action == A::Install) {
        Package root;
        const auto reviewed = checked(reviewPackage(path, nullptr, {}, &root));
        // 确认范围必须一致，预览后的忙闲变化由宿主等待机制处理。
        if (reviewed.item.id != id || reviewed.sha256 != digest ||
            reviewed.impactFingerprint != (selection ? selection->impactFingerprint : QString{}) ||
            reviewed.affectedInstances != (selection ? selection->affectedInstances : QStringList{}))
            return failedTask(unavailable(workspaceText("extensions.packageChangedSincePreview")));
        if (!root.companions.empty() || (selection && !selection->companions.empty())) {
            if (!selection || selection->installedHash != reviewed.installedHash)
                return failedTask(unavailable(workspaceText("extensions.theInstalledVersionChangedAfterPreviewReview")));
            return installLinked(*selection, root, std::move(desired), std::move(verifiedLegacyHash));
        }
        if (!reviewed.impactFingerprint.isEmpty()) {
            if (!desired || !selection || selection->installedHash != reviewed.installedHash)
                return failedTask(unavailable(workspaceText("extensions.theInstalledVersionChangedAfterPreviewReview")));
            return inputs_.replaceInstalled({path, digest, id, std::move(expectedInstalledHash),
                                             std::move(downloadedFrom), std::move(verifiedLegacyHash), false},
                                            selection->impactFingerprint);
        }
        const auto installed = checked(catalog_->install(path, digest, id, std::move(expectedInstalledHash),
                                                       std::move(downloadedFrom), std::move(verifiedLegacyHash)));
        return desired && workspacePackage(installed) ? updateInstances(installed, Activation::AfterInstall) : completedTask();
    }
    const auto inventory = checked(catalog_->installed());
    const auto it = std::find_if(inventory.begin(), inventory.end(), [&](const auto& item) { return item.moduleId == id; });
    if (it == inventory.end()) {
        if (action == A::Uninstall && desired && digest.isEmpty()) {
            const auto items = this->inventory();
            const auto item = std::find_if(items.begin(), items.end(), [&](const auto& current) {
                return current.id == id && current.missing && current.packageHash.isEmpty() &&
                    std::find(current.actions.begin(), current.actions.end(), A::Uninstall) != current.actions.end();
            });
            if (item != items.end()) {
                const auto plugin = item->pluginId.toStdString();
                const auto& entries = desired->source().structure().entries();
                const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& row) {
                    return row.second.plugin == plugin && row.second.module != "builtin";
                });
                if (entry != entries.end())
                    return removeWorkspaceReferences(desired, plugin, entry->second.module);
            }
        }
        return failedTask(unavailable(workspaceText("extensions.extensionIsNoLongerInstalled")));
    }
    if (installationIdentity(inputs_.bundled, it->moduleId, it->pluginId))
        return failedTask(unavailable(workspaceText("extensions.protectedOrMissingExtensionIdentity")));
    if (action == A::UninstallAndDeleteData)
        return uninstallAndDeleteData(*it, digest, std::move(desired));
    const auto remove = [&] {
        const bool resetDesktop = it->kind == "desktop" && checked(inputs_.requested()) == id;
        if (resetDesktop) {
            if (!bundledDesktop)
                throw StartupError(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
            if (it->packageHash != digest)
                throw StartupError(unavailable(workspaceText("extensions.theInstalledVersionChangedReviewItBefore")));
            // 回退偏好保存失败时保留原请求的桌面。
            checked(inputs_.select(bundledDesktop->moduleId));
        }
        checked(catalog_->remove(id, digest));
    };
    if (action == A::UseDesktop && it->kind == "desktop") {
        if (!supportsWorkbenchContract(*it, inputs_.workbenchContract))
            return failedTask(unavailable(workspaceText("github.invalidWorkbenchCompatibility")));
        checked(inputs_.select(id));
        return completedTask();
    }
    if (it->kind == "language") {
        if (action == A::Enable || action == A::Disable)
            checked(catalog_->selectLanguage(id, digest, action == A::Enable));
        else if (action == A::Uninstall)
            checked(catalog_->remove(id, digest));
        else
            return failedTask(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
        return completedTask();
    }
    if (action == A::Uninstall || action == A::UninstallAndRemoveWorkspaceConfig) {
        if (id == inputs_.selected()) return failedTask(unavailable(workspaceText("extensions.switchAwayFromTheActiveDesktopBefore")));
        const auto resident = residents();
        const auto live = resident.find(id);
        const bool configuredPackage = workspacePackage(*it) && desired &&
            (live == resident.end() || !live->second.package.packageHash.isEmpty());
        if (it->packageHash != digest)
            return failedTask(unavailable(workspaceText("extensions.theInstalledVersionChangedReviewItBefore")));
        if (action == A::Uninstall) {
            remove();
            if (!configuredPackage) return completedTask();
            const auto& source = desired->source();
            checked(workspace()->setAvailable(it->pluginId.toStdString(), {moduleAlias(source, *it), "module.json"}, false));
            return reconcile(source);
        }
        if (!configuredPackage) return failedTask(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
        const auto plugin = it->pluginId.toStdString();
        const auto module = workspace()->module(plugin);
        const auto alias = module.hasValue() ? module.value().alias : moduleAlias(desired->source(), *it);
        if (alias != "extension" && alias != it->moduleId.toStdString())
            return failedTask(unavailable(workspaceText("extensions.workspaceReferenceBelongsToADifferentModule")));
        const auto& entries = desired->source().structure().entries();
        if (std::none_of(entries.begin(), entries.end(), [&](const auto& row) {
                return row.second.plugin == plugin && row.second.module == alias;
            })) return failedTask(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
        return removeWorkspaceReferences(desired, plugin, alias, [package = *it, digest, alias](WorkspaceExtensions& self) {
            return self.unregisterWorkspacePackage(package, digest, alias);
        });
    }
    if (desired && workspacePackage(*it) && (action == A::Enable || action == A::Disable))
        return updateInstances(*it, action == A::Enable ? Activation::Enable : Activation::Disable);
    return failedTask(unavailable(workspaceText("extensions.thisActionIsUnavailableForTheSelected")));
}
}
