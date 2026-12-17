<!-- plugin_runtime:readme-locales -->
<!-- plugin_runtime:locale en -->
Workspace Extensions manages the workbench's extension packages and installed versions.

## Install and update extensions

Open **Extensions** with `Ctrl+Shift+X`. Install from a local `.pluginpkg` file or from a GitHub repository, release, or package link. Review the publisher and version before installing a new extension. Use the refresh action to check installed extensions for updates.

## Manage the workspace

Open an installed extension's card to inspect its version and available actions. Use the extension list to enable or disable workspace extensions, manage the desktop and display language, or uninstall a package. The workbench offers a restart when a change requires it.

For a running extension that supports recreation, **Recreate Workspace Instances** starts fresh instances from the same installed build. Save your work first. **Retry Failed Instances** retries failed activations for the selected extension.

When the workbench and the extension support complete removal, manual uninstall can also delete the extension's own application data and its references in every managed workspace. Complete removal requires any other Loom windows to be closed. Previously untracked workspace folders become managed when opened with a compatible workbench. Original documents and files you exported are kept.

<!-- plugin_runtime:locale zh-cn -->
工作区扩展管理工作台的扩展包和已安装版本。

## 安装和更新扩展

按 `Ctrl+Shift+X` 打开 **扩展**。可以从本地 `.pluginpkg` 文件安装，也可以使用 GitHub 仓库、发布或安装包链接。安装新扩展时，先核对发布者和版本。使用刷新按钮检查已安装扩展的更新。

## 管理工作区

打开已安装扩展的卡片，查看版本和可用操作。可以在列表中启用或停用工作区扩展、管理桌面和显示语言，也可以卸载扩展包。需要重启才能应用更改时，工作台会显示重启操作。

支持重建的扩展运行时，可从管理菜单选择 **重建工作区实例**。此操作沿用当前版本，请先保存未提交的工作。若激活失败，选择 **重试失败实例** 只会重试当前扩展的故障实例。

当工作台和扩展均支持彻底卸载时，手动卸载可同时删除扩展自己的应用数据，以及所有受管理工作区中的实例配置和启用状态。彻底卸载前须关闭其他 Loom 窗口。旧工作区用支持此功能的工作台打开后才会纳入管理。原始文档和手动导出的文件会保留。
