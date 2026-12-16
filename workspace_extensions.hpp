/** @file workspace_extensions.hpp
 * @brief 管理器审阅安装包并通过宿主提供的工作区端口提交配置变更。
 */
#pragma once
#include "extension_repository.hpp"
#include "github_account_service.hpp"
#include "platform_update_service.hpp"
#include "workspace_extension_contract.hpp"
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
/** @brief 使用默认发行客户端发布管理器服务。 */
Task<void> activateWorkspaceExtensions(Context context);
/** @brief 使用指定的发行客户端激活，目录由宿主输入提供。 */
Task<void> activateWorkspaceExtensions(Context context, std::shared_ptr<github::Releases> github);

/** @brief 管理器仅拥有界面控制、更新策略和网络工作，运行状态保存在宿主。 */
class WorkspaceExtensions final : public WorkspaceExtensionSession,
                                  public ExtensionRepositoryService, public PlatformUpdateService,
                                  public GitHubAccountServiceV2,
                                  public std::enable_shared_from_this<WorkspaceExtensions> {
public:
    /** @brief 拷贝由宿主提供的能力，保留当前激活代的上下文用于鉴权。 */
    WorkspaceExtensions(Context owner, WorkspaceInputs inputs,
                        std::shared_ptr<github::Releases> github,
                        std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall);
    /** @brief 停止定时器，通知传输任务退出并等待工作线程结束。 */
    ~WorkspaceExtensions() override;
    /** @brief 返回仅在当前激活代可用的管理入口。 */
    std::shared_ptr<ui::ExtensionControls> controls() const override { return controls_; }
    /** @brief 恢复管理服务时重建订阅，不重新接受初始目标。 */
    void bindWorkspace(std::weak_ptr<WorkspaceAccess> workspace) override;
    /** @brief 已受理的配置和安装请求完成后才允许停用管理器。 */
    bool canDetach() const override;
    /** @brief 按宿主已确认的桌面更新选择状态。 */
    void setActiveDesktop(const extensions::Package& package) override;
    /** @brief 缓存当前进程显示语言，目录中的选择在下次启动生效。 */
    void setActiveLanguage(extensions::Language language) override { activeLanguage_ = std::move(language); }
    /** @brief 按已验证的来源查询扩展仓库收藏数。 */
    Task<qint64> repositoryStars(QString extensionId) override;
    /** @brief 返回最近一次平台检查的状态快照。 */
    PlatformUpdateStatus platformUpdateStatus() const override { return platformUpdate_; }
    /** @brief 查询宿主发行版本，合并并发检查请求。 */
    Task<void> checkPlatformUpdates() override;
    /** @brief 返回连接状态，不向桌面提供令牌。 */
    GitHubAccountStatus gitHubAccountStatus() const override;
    /** @brief 读取当前展示的 GitHub 身份。 */
    GitHubAccountProfile gitHubAccountProfile() const override;
    /** @brief 发起 GitHub 设备授权流程。 */
    Result<void> beginGitHubLogin() override;
    /** @brief 在授权过程中请求切换账户。 */
    Result<void> beginGitHubAccountSelection() override;
    /** @brief 确认使用当前待选账户。 */
    Result<void> confirmGitHubAccount() override;
    /** @brief 取消当前未完成的授权。 */
    void cancelGitHubLogin() override;
    /** @brief 移除当前连接并更新后续请求的身份。 */
    Result<void> disconnectGitHub() override;
    /** @brief 订阅账户变更，令牌释放时取消订阅。 */
    std::shared_ptr<void> observeGitHubAccount(std::function<void()> changed) override;
private:
    enum class Activation { AfterInstall, Enable, Disable };
    /** @brief 合并包元数据和当前语言资源。 */
    ui::ExtensionItem describe(const extensions::Package& package) const;
    /** @brief 以已安装版本、工作区意图与宿主驻留记录生成管理视图。 */
    std::vector<ui::ExtensionItem> inventory() const;
    /** @brief 审阅归档、来源、安装版本和单包换代范围，伴随包统一走联合安装。 */
    Result<ui::ExtensionPreview> reviewPackage(const QString& path, const ui::ExtensionRelease* source = nullptr,
                                               const QString& verifiedLegacyHash = {}, extensions::Package* inspected = nullptr,
                                               bool companion = false);
    /** @brief 优先复用现有配套包，为其余依赖查找可信候选。 */
    void reviewCompanions(Promise<ui::ExtensionPreview> reply, ui::ExtensionPreview root,
                          std::vector<extensions::PackageCompanion> links, ui::ExtensionCancellation cancellation = {});
    /** @brief 绑定在线操作入口和定时检查回调。 */
    void configureOnlineControls();
    /** @brief 为元数据请求选择当前账户凭据。 */
    void selectGitHubIdentity();
    /** @brief 使旧身份的未完成查询失效，并刷新可用状态。 */
    void gitHubAccountChanged();
    /** @brief 获取与当前账户代次绑定的取消检查。 */
    ui::ExtensionCancellation metadataCancellation() const;
    /** @brief 按已固定来源查询已安装包和预装角色的更新。 */
    Task<void> checkUpdates();
    /** @brief 下载并核验待审阅的发行归档，保留暂存目录至确认完成。 */
    Task<ui::ExtensionPreview> previewGitHub(ui::ExtensionRelease release, ui::ExtensionCancellation cancellation,
                                            ui::ExtensionProgress progress);
    /** @brief 准备已核验的平台安装器，执行权归宿主。 */
    Task<void> preparePlatformUpdate(ui::ExtensionCancellation cancellation, ui::ExtensionProgress progress);
    /** @brief 将预装角色的更新交给宿主安排下次试用。 */
    Task<void> installBundled(const ui::ExtensionPreview& review);
    /** @brief 向展示项附加当前下载进度或可用版本。 */
    void describeUpdate(ui::ExtensionItem& item) const;
    /** @brief 旧安装记录的版本和摘要，用于首次绑定更新源。 */
    struct LegacyPackage {
        QString version, hash;
    };
    /** @brief 在限定大小和暂存范围内下载并核对归档摘要。 */
    Task<QString> download(ui::ExtensionRelease release, std::shared_ptr<QTemporaryDir> staging,
                           const QString& stagedName, qint64 sizeLimit, ui::ExtensionCancellation cancellation,
                           ui::ExtensionProgress progress, std::optional<LegacyPackage> legacy = std::nullopt);
    /** @brief 变更安装状态后丢弃过期的更新候选。 */
    void installStateChanged(const QString& id);
    /** @brief 在宿主线程复核审阅结果并分派目录或工作区变更。 */
    Task<void> apply(ui::ExtensionAction action, const QString& id, const QString& path, const QString& digest,
                     std::optional<QString> expectedInstalledHash,
                     std::optional<extensions::UpdateSource> downloadedFrom = std::nullopt,
                     std::optional<QString> verifiedLegacyHash = std::nullopt,
                     const ui::ExtensionPreview* selection = nullptr);
    /** @brief 按用户确认的配套选择暂存并提交整组安装。 */
    Task<void> installLinked(const ui::ExtensionPreview& review, const extensions::Package& root,
                             std::shared_ptr<const loader::ValidatedCandidate> desired,
                             std::optional<QString> verifiedLegacyHash);
    /** @brief 提交失败且修订仍匹配时，先撤销新增定义，待工作区恢复后再丢弃安装事务。 */
    Task<void> applyAndCommit(std::shared_ptr<const loader::ValidatedCandidate> original,
                              const loader::ParsedConfiguration& target,
                              std::function<Result<void>(WorkspaceExtensions&)> commit, bool requireApplied,
                              std::function<Result<void>(WorkspaceExtensions&)> beforeRollback = {},
                              std::function<Result<void>()> discard = {});
    /** @brief 按启用意图复用或登记同代定义，并生成配置目标。 */
    loader::ParsedConfiguration configureInstalled(const extensions::Package& package,
        const loader::ParsedConfiguration& source, const loader::ValidatedCandidate& target, Activation action);
    /** @brief 检查当前管理器代次并临时取得工作区入口。 */
    std::shared_ptr<WorkspaceAccess> workspace() const;
    /** @brief 仅读取宿主运行事实，工作区装配前为空。 */
    std::map<QString, WorkspaceResident> residents() const;
    /** @brief 保留待重启换代的原实例，只调整可用定义。 */
    Task<void> updateInstances(const extensions::Package& package, Activation action);
    /** @brief 通过宿主工作区接受目标并等待协调结果。 */
    Task<void> reconcile(const loader::ParsedConfiguration& desired);
    /** @brief 仅保存指定修订，按调用方要求检查全部实例是否就绪。 */
    Task<void> saveAfterReconcile(const loader::AcceptedTarget& accepted, bool requireApplied = false);
    /** @brief 删除指定模块的引用，保存成功后执行可选目录操作。 */
    Task<void> removeWorkspaceReferences(std::shared_ptr<const loader::ValidatedCandidate> original,
                                         const std::string& plugin, const std::string& alias,
                                         std::function<Result<void>(WorkspaceExtensions&)> commit = {},
                                         bool requireApplied = false);
    /** @brief 撤销定义并尝试卸载，目录失败则恢复定义。 */
    Result<void> unregisterWorkspacePackage(const extensions::Package& package, const QString& digest, const std::string& alias,
                                            const std::function<Result<void>()>& remove = {});
    /** @brief 确认宿主支持删除该安装包的数据，且已知工作区范围可追踪。 */
    bool canDeleteData(const extensions::Package& package) const;
    /** @brief 在卸载时核验关联工作区、配置与插件清理能力。 */
    Task<void> uninstallAndDeleteData(const extensions::Package& package, const QString& digest,
                                     std::shared_ptr<const loader::ValidatedCandidate> desired);
    /** @brief 通过宿主按需查找当前日志服务。 */
    void writeLog(std::string text, ui::OutputLevel level, ui::OutputDiagnostic diagnostic) const;
    /** @brief 向仍有效的弱订阅发送刷新通知。 */
    void notifyChanged();
    /** @brief 按宿主的翻译规则解析当前展示文本。 */
    ui::Localization resolveLocalization(const extensions::Package& package) const;
    Context owner_;
    WorkspaceInputs inputs_;
    std::weak_ptr<WorkspaceAccess> workspace_;
    std::shared_ptr<extensions::ICatalog> catalog_;
    std::optional<ServiceRef<WorkspacePluginDataUninstall>> dataUninstall_;
    std::shared_ptr<ui::ExtensionControls> controls_;
    std::vector<std::weak_ptr<std::function<void()>>> observers_;
    bool applying_ = false;
    std::optional<Task<void>> workspaceMutation_;
    /** @brief 当前已确认桌面的模块与资源摘要。 */
    struct ActiveDesktop {
        QString moduleId;
        QString hash;
        QString localizationHash;
    };
    std::optional<ActiveDesktop> activeDesktop_;
    extensions::Language activeLanguage_;
    std::map<QString, ui::ExtensionRelease> releases_;
    /** @brief 首次绑定来源的临时证明，仅在原下载仍存活时有效。 */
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
