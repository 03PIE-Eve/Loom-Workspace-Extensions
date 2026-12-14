/** @file workspace_extensions.hpp
 * @brief Presents installation and user packages alongside the workspace's live configuration.
 */
#pragma once
#include "extension_repository.hpp"
#include "github_account_service.hpp"
#include "platform_update_service.hpp"
#include "workspace_extension_contract.hpp"
#include "workspace_purge.hpp"
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <map>

namespace plugin_runtime::github {
class Account;
class Releases;
struct AccountCredential;
}

namespace plugin_runtime::workbench {
Task<void> activateWorkspaceExtensions(Context context);
Task<void> activateWorkspaceExtensions(Context context, std::shared_ptr<github::Releases> github);

class WorkspaceExtensions final : public WorkspaceExtensionSession, public ui::LocalizationService,
                                  public ExtensionRepositoryService, public PlatformUpdateService,
                                  public GitHubAccountServiceV2,
                                  public std::enable_shared_from_this<WorkspaceExtensions> {
public:
    WorkspaceExtensions(Context owner, WorkspaceInputs inputs, std::optional<ServiceRef<DesktopRunLogSink>> log,
                        std::shared_ptr<github::Releases> github,
                        std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall);
    ~WorkspaceExtensions() override;
    std::shared_ptr<ui::ExtensionControls> controls() const override { return controls_; }
    Result<QVector<extensions::Package>> installed() const override;
    Result<extensions::Language> selectedLanguage() const override { return catalog_.selectedLanguage(); }
    std::vector<RuntimeId> prepare(const loader::ParsedConfiguration& target,
                                   const std::optional<extensions::Package>& developer) override;
    std::shared_ptr<loader::KernelReconcileDriver> driver() const override { return driver_; }
    void bindSession(std::shared_ptr<loader::ConfigurationSession> session) override;
    void setActiveDesktop(const extensions::Package& package) override;
    void setActiveLanguage(extensions::Language language) override { activeLanguage_ = std::move(language); }
    ui::Localization forModule(const QString& moduleId) const override;
    Task<qint64> repositoryStars(QString extensionId) override;
    PlatformUpdateStatus platformUpdateStatus() const override { return platformUpdate_; }
    Task<void> checkPlatformUpdates() override;
    GitHubAccountStatus gitHubAccountStatus() const override;
    GitHubAccountProfile gitHubAccountProfile() const override;
    Result<void> beginGitHubLogin() override;
    Result<void> beginGitHubAccountSelection() override;
    Result<void> confirmGitHubAccount() override;
    void cancelGitHubLogin() override;
    Result<void> disconnectGitHub() override;
    std::shared_ptr<void> observeGitHubAccount(std::function<void()> changed) override;
private:
    enum class Activation { AfterInstall, Enable, Disable };
    ui::ExtensionItem describe(const extensions::Package& package) const;
    std::vector<ui::ExtensionItem> inventory() const;
    Result<ui::ExtensionPreview> reviewPackage(const QString& path, const ui::ExtensionRelease* source = nullptr,
                                               const QString& verifiedLegacyHash = {}, extensions::Package* inspected = nullptr);
    void reviewCompanions(Promise<ui::ExtensionPreview> reply, ui::ExtensionPreview root,
                          std::vector<extensions::PackageCompanion> links, ui::ExtensionCancellation cancellation = {});
    void configureOnlineControls();
    void selectGitHubIdentity();
    void gitHubAccountChanged();
    ui::ExtensionCancellation metadataCancellation() const;
    Task<void> checkUpdates();
    Task<ui::ExtensionPreview> previewGitHub(ui::ExtensionRelease release, ui::ExtensionCancellation cancellation,
                                            ui::ExtensionProgress progress);
    Task<void> preparePlatformUpdate(ui::ExtensionCancellation cancellation, ui::ExtensionProgress progress);
    Task<void> installBundled(const ui::ExtensionPreview& review);
    void describeUpdate(ui::ExtensionItem& item) const;
    struct LegacyPackage {
        QString version, hash;
    };
    Task<QString> download(ui::ExtensionRelease release, std::shared_ptr<QTemporaryDir> staging,
                           const QString& stagedName, qint64 sizeLimit, ui::ExtensionCancellation cancellation,
                           ui::ExtensionProgress progress, std::optional<LegacyPackage> legacy = std::nullopt);
    void installStateChanged(const QString& id);
    Task<void> apply(ui::ExtensionAction action, const QString& id, const QString& path, const QString& digest,
                     std::optional<QString> expectedInstalledHash,
                     std::optional<extensions::UpdateSource> downloadedFrom = std::nullopt,
                     std::optional<QString> verifiedLegacyHash = std::nullopt,
                     const ui::ExtensionPreview* selection = nullptr);
    Task<void> installLinked(const ui::ExtensionPreview& review, const extensions::Package& root,
                             std::shared_ptr<const loader::ValidatedCandidate> desired,
                             std::optional<QString> verifiedLegacyHash);
    Task<void> applyAndCommit(std::shared_ptr<const loader::ValidatedCandidate> original,
                              const loader::ParsedConfiguration& target,
                              std::function<Result<void>(WorkspaceExtensions&)> commit, bool requireApplied,
                              std::function<Result<void>(WorkspaceExtensions&)> beforeRollback = {});
    loader::ParsedConfiguration configureInstalled(const extensions::Package& package,
        const loader::ParsedConfiguration& source, const loader::ValidatedCandidate& target, Activation action);
    loader::ConfiguredPlugin attach(const extensions::Package& package, const std::string& alias,
                                    extensions::ExtensionSource source = extensions::ExtensionSource::InstalledPackage);
    Task<void> updateInstances(const extensions::Package& package, Activation action);
    Task<void> reconcile(const loader::ParsedConfiguration& desired);
    Task<void> saveAfterReconcile(const loader::AcceptedTarget& accepted, bool requireApplied = false);
    Task<void> removeWorkspaceReferences(std::shared_ptr<const loader::ValidatedCandidate> original,
                                         const std::string& plugin, const std::string& alias,
                                         std::function<Result<void>(WorkspaceExtensions&)> commit = {},
                                         bool requireApplied = false);
    Result<void> unregisterWorkspacePackage(const extensions::Package& package, const QString& digest, const std::string& alias,
                                            const std::function<Result<void>()>& remove = {});
    bool canDeleteData(const extensions::Package& package) const;
    Task<void> uninstallAndDeleteData(const extensions::Package& package, const QString& digest,
                                     std::shared_ptr<const loader::ValidatedCandidate> desired);
    void writeLog(std::string text, ui::OutputLevel level, ui::OutputDiagnostic diagnostic) const;
    void notifyChanged();
    ui::Localization resolveLocalization(const extensions::Package& package) const;
    Context owner_;
    WorkspaceInputs inputs_;
    std::optional<ServiceRef<DesktopRunLogSink>> log_;
    std::shared_ptr<loader::ConfigurationSession> session_;
    extensions::Catalog catalog_;
    WorkspacePurgeRegistry purgeRegistry_;
    std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall_;
    QString workspacePath_;
    std::shared_ptr<loader::KernelReconcileDriver> driver_;
    std::shared_ptr<ui::ExtensionControls> controls_;
    struct Resident {
        extensions::Package package;
        loader::ConfiguredPlugin definition;
        ui::ExtensionOutputSource outputSource;
        ui::Localization localization;
    };
    std::map<QString, Resident> resident_;
    std::vector<std::weak_ptr<std::function<void()>>> observers_;
    bool applying_ = false;
    std::optional<Task<void>> workspaceMutation_;
    struct ActiveDesktop {
        QString moduleId;
        QString hash;
        QString localizationHash;
        ui::Localization localization;
    };
    std::optional<ActiveDesktop> activeDesktop_;
    extensions::Language activeLanguage_;
    std::map<QString, ui::ExtensionRelease> releases_;
    struct LegacySourceReview {
        std::weak_ptr<void> staging;
        extensions::UpdateSource source;
        QString installedHash, candidateHash;
    };
    std::map<QString, LegacySourceReview> legacySourceReviews_;
    std::map<QString, ui::ExtensionUpdate> downloads_;
    std::map<QString, QString> bundledPending_;
    std::optional<Task<void>> checkTask_;
    std::optional<Task<void>> platformCheckTask_;
    PlatformUpdateStatus platformUpdate_;
    bool platformDownloading_ = false;
    std::shared_ptr<QTemporaryDir> readyPlatformUpdate_;
    std::optional<PlatformUpdateSetup> readyPlatformSetup_;
    QTimer nextCheck_, nextPlatformCheck_;
    std::shared_ptr<github::Releases> github_;
    std::unique_ptr<github::Account> githubAccount_;
    std::shared_ptr<const github::AccountCredential> githubCredential_;
    std::shared_ptr<std::atomic_bool> metadataCancelled_ = std::make_shared<std::atomic_bool>(false);
    QThreadPool requests_, transfers_;
    std::shared_ptr<std::atomic_bool> stopping_ = std::make_shared<std::atomic_bool>(false);
};
}
