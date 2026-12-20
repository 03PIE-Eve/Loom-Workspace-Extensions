# AI-15 · 扩展配套安装

桌面只负责展示与确认。工作区扩展从已核验的原生包描述读取一层 `companions`，不依赖任何 AI 模块名。配套关系只控制本次安装。各包继续独立发布、启停、升级及卸载。

## 预览

1. 先检查已安装目录。模块标识、更新仓库及其数字 ID、当前工作台契约和版本区间均符合时复用。版本区间含下限、不含上限。
2. 本地导入在同目录查找匹配的 `.pluginpkg`，不会联网。在线导入通过现有 GitHub 客户端核验来源和发布描述，下载后在工作台线程检查包。配套包不能再声明配套关系。
3. 展示所有包、版本、来源、必需或可选状态。可选包默认选中，缺失时显示不可用。必需包缺失、来源漂移或版本冲突会阻止安装。未选可选包不卸载也不改变已装版本。

## 提交与回滚

- 提交时重新检查主包声明、所有选择、内容摘要、已安装版本摘要、来源与受保护身份。单包入口不得绕过配套检查。
- 单包与配套安装都由宿主在同一目录写锁下编制候选索引，先写临时文件。一次更新工作区目标并保存后再原子发布索引。保留已有禁用意图和实例配置。
- 开始前同时将新目标与先前已接受的回滚目标绑定到事务。索引发布失败时，待会话保存回滚目标后再撤销事务并释放目录锁，避免把规范化后的旧配置误判为外部编辑。
- 失败时放弃候选索引并清理本次创建的未发布内容。若工作区仍位于本次修订，恢复先前目标。已经被其他编辑替换的工作区文件不能覆盖。原生旧映像仍在进程中时沿用平台的重启生效规则。
- 验收覆盖本地与模拟 GitHub 解析、复用、可选项、缺包、过期预览、篡改、整组提交与回滚、桌面确认。真实发布由各插件仓库分别完成。

## 插件管理专项 · 生效方式

- 预览独立工作区包时向宿主请求安装或更新计划。已卸载的包也可能仍驻留在进程中，不能以安装摘要为空推断立即生效。未发生镜像或本地化资源变化时按实际计划处理。
- 契约 9 继续使用现有预览字段。需要重启工作台时，预览项目的 `pending` 为真并附上本地化说明。只有宿主允许在线换版时才有 `impactFingerprint`、受影响实例和空闲状态。指纹为空不证明需要重启。
- 对预装角色、桌面和语言包分别核对预装更新、当前桌面及显示语言的选择和内容。独立安装与配套安装的审阅不能相互替代。
- 提交前再次读取实际计划和已安装摘要。预告的重启要求变化、受影响实例变化、摘要变化都必须重新审阅。安装后以当前目录和驻留版本为准。菜单中保留的引用也必须经原有移除流程处理。

### 跨版本恢复后区分缺包和待重启

在同一进程中保留配置卸载，旧代工厂仍在，但已撤销可用性。若再安装不同镜像，目录已指向新包，旧代不可用的状态要保留到重新启动。此时按配置的不可用标记直接显示缺包会诱发重复安装。不能重新启用旧工厂或改写工作区配置来清除标记。管理器使用宿主已报告的清单文件、重启计划和可用性，按文件实际缺失、版本待切换、普通不可用的顺序展示。文件缺失时仍提供修复，避免只提示重启。

### 移除入口时保留独立成员

在联装夹具中先让管理器退役并重新挂载。单独停用、启用和移除主包后，必需与可选成员的安装摘要、配置实例与开关应保持不变。再把必需成员单独装入并停用，重装主包时取消勾选已有的可选项。两者都应复用原包，保留各自的启用意图。再次移除主包和本工作区配置后，单独停用剩余可选项，应能读回两个已装成员、零个运行实例。

上述操作逐项经过管理器授权。单次预览中的 `reuse` 只证明当时可以复用。重挂后仍能复用不能证明套件拥有该成员，也不能用来授权组合卸载。

[专项跟踪](https://github.com/03PIE-Eve/Loom/issues/146) · [修复前重现](https://github.com/03PIE-Eve/Loom-Workspace-Extensions/actions/runs/50601110020) · [修复后 Windows 8 项回归](https://github.com/03PIE-Eve/Loom-Workspace-Extensions/actions/runs/50601536086)

## Suite review in Loom 2.2.7

A new linked installation records its root and newly installed companions in the host catalog transaction. Reusing a package, adding it to a folder or restoring a retained reference grants no ownership. An explicit single-item enable takes that item out of suite management. Existing installations without a receipt remain individually manageable.

The manager forwards checked members to the host and holds the same mutation barrier as individual changes. The host verifies service consumers, the current configuration and registered workspaces, and returns the effective action for each member. It enables providers first and disables consumers first. A shared installation may be disabled locally. Suite removal never calls plugin data deletion. When a step fails, the completed steps remain visible, and pending changes require review.
