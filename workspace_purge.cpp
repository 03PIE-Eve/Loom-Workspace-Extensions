#include "desktop_text.hpp"
#include "workspace_purge.hpp"
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

namespace plugin_runtime::workbench {
namespace {
constexpr auto pathRegistry = "workspaces.json";
constexpr qint64 maxRegistryBytes = 1024 * 1024;

ErrorInfo registryError(const char* message)
{
    return makeError(ErrorCode::ConfigIo, workspaceText(message).toStdString());
}

bool samePath(const QString& first, const QString& second)
{
#ifdef Q_OS_WIN
    return first.compare(second, Qt::CaseInsensitive) == 0;
#else
    return first == second;
#endif
}

Result<std::string> collectReferences(const loader::ParsedConfiguration& source, const extensions::Package& package,
                                      QStringList& configs)
{
    std::string alias;
    for (const auto& entry : source.structure().entries()) {
        const auto& row = entry.second;
        if (row.plugin != package.pluginId.toStdString() || row.module == "builtin") continue;
        const auto module = source.structure().modules().find(row.module);
        if (module == source.structure().modules().end() || module->second != "module.json") continue;
        if ((row.module != "extension" && row.module != package.moduleId.toStdString()) ||
            (!alias.empty() && alias != row.module))
            return Result<std::string>::failure(registryError("extensions.workspaceReferenceBelongsToADifferentModule"));
        alias = row.module;
        configs.push_back(QString::fromStdString(row.config));
    }
    return Result<std::string>::success(std::move(alias));
}

Result<loader::ConfigurationFileVersion> write(const QString& path, const loader::ParsedConfiguration& source,
                                              const loader::ConfigurationFileVersion& baseline)
{
    using Output = Result<loader::ConfigurationFileVersion>;
    const auto result = loader::commitParsedConfigurationFile(path, source, baseline);
    if (!result.hasValue()) return Output::failure(result.error());
    if (result.value().outcome == loader::FileCommitOutcome::Conflict)
        return Output::failure(result.value().error.value_or(registryError("extensions.workspaceChangesCouldNotBeSaved")));
    return Output::success(result.value().disk.version);
}
}

WorkspacePurgeRegistry::WorkspacePurgeRegistry(QString root) : root_(std::move(root)) {}

Result<std::unique_ptr<QLockFile>> WorkspacePurgeRegistry::lock() const
{
    using Output = Result<std::unique_ptr<QLockFile>>;
    if (!root_.isAbsolute() || !root_.mkpath("leases"))
        return Output::failure(registryError("extensions.cannotTrackWorkspaceData"));
    auto gate = std::make_unique<QLockFile>(root_.filePath("registry.lock"));
    gate->setStaleLockTime(0);
    if (!gate->tryLock(1000)) return Output::failure(registryError("extensions.pluginDataRemovalInProgress"));
    return Output::success(std::move(gate));
}

Result<void> WorkspacePurgeRegistry::enter()
{
    const auto gate = lock();
    if (!gate.hasValue()) return Result<void>::failure(gate.error());
    leasePath_ = root_.filePath("leases/" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".lock");
    auto lease = std::make_unique<QLockFile>(leasePath_);
    lease->setStaleLockTime(0);
    if (!lease->tryLock(0)) return Result<void>::failure(registryError("extensions.cannotTrackWorkspaceData"));
    lease_ = std::move(lease);
    return Result<void>::success();
}

Result<QStringList> WorkspacePurgeRegistry::paths() const
{
    using Output = Result<QStringList>;
    QFile input(root_.filePath(pathRegistry));
    if (!QFileInfo::exists(input.fileName())) return Output::success({});
    if (!input.open(QIODevice::ReadOnly) || input.size() > maxRegistryBytes)
        return Output::failure(registryError("extensions.cannotTrackWorkspaceData"));
    const auto document = QJsonDocument::fromJson(input.read(maxRegistryBytes + 1));
    if (!document.isArray()) return Output::failure(registryError("extensions.cannotTrackWorkspaceData"));
    QStringList result;
    for (const auto row : document.array()) {
        const auto path = row.toString();
        if (!QDir::isAbsolutePath(path) || path.contains(QChar(0)))
            return Output::failure(registryError("extensions.cannotTrackWorkspaceData"));
        result.append(path);
    }
    return Output::success(std::move(result));
}

Result<void> WorkspacePurgeRegistry::remember(const QString& path)
{
    if (!lease_ || !QDir::isAbsolutePath(path))
        return Result<void>::failure(registryError("extensions.cannotTrackWorkspaceData"));
    const auto gate = lock();
    if (!gate.hasValue()) return Result<void>::failure(gate.error());
    auto known = paths();
    if (!known.hasValue()) return Result<void>::failure(known.error());
    for (const auto& existing : known.value())
        if (samePath(existing, path)) return Result<void>::success();
    known.value().append(path);
    const auto bytes = QJsonDocument(QJsonArray::fromStringList(known.value())).toJson(QJsonDocument::Compact);
    QSaveFile output(root_.filePath(pathRegistry));
    if (bytes.size() > maxRegistryBytes || !output.open(QIODevice::WriteOnly) ||
        output.write(bytes) != bytes.size() || !output.commit())
        return Result<void>::failure(registryError("extensions.cannotTrackWorkspaceData"));
    return Result<void>::success();
}

Result<WorkspacePurgeRegistry::Purge> WorkspacePurgeRegistry::plan(const extensions::Package& package,
    const loader::ParsedConfiguration& current, const loader::ConfigurationFileVersion& currentBaseline) const
{
    using Output = Result<Purge>;
    if (!lease_) return Output::failure(registryError("extensions.cannotTrackWorkspaceData"));
    auto gate = lock();
    if (!gate.hasValue()) return Output::failure(gate.error());
    const QDir leases(root_.filePath("leases"));
    for (const auto& name : leases.entryList({"*.lock"}, QDir::Files | QDir::Hidden)) {
        const auto path = leases.filePath(name);
        if (samePath(path, leasePath_)) continue;
        QLockFile other(path);
        other.setStaleLockTime(0);
        if (!other.tryLock(0)) {
            // The process may have completed while checking the directory.
            if (!QFileInfo::exists(path)) continue;
            return Output::failure(registryError("extensions.closeOtherWorkbenchesToDeleteData"));
        }
    }
    auto known = paths();
    if (!known.hasValue()) return Output::failure(known.error());
    Purge result;
    result.gate = std::move(gate).value();
    auto currentAlias = collectReferences(current, package, result.configurations);
    if (!currentAlias.hasValue()) return Output::failure(currentAlias.error());
    result.currentAlias = std::move(currentAlias).value();
    loader::YamlLimits limits;
    limits.maximumInputBytes = loader::ConfigurationFileLimits{}.maximumBytes;
    for (const auto& path : known.value()) {
        const auto disk = loader::readConfigurationFile(path);
        if (!disk.hasValue()) return Output::failure(disk.error());
        if (!samePath(path, QString::fromStdString(disk.value().version.path)))
            return Output::failure(registryError("extensions.workspaceLocationChangedBeforeRemoval"));
        const bool active = samePath(path, QString::fromStdString(currentBaseline.path));
        if (active && (disk.value().version.exists != currentBaseline.exists ||
                       disk.value().version.sha256 != currentBaseline.sha256))
            return Output::failure(registryError("extensions.workspaceChangesCouldNotBeSaved"));
        if (!disk.value().version.exists) continue;
        auto source = loader::parseConfiguration(disk.value().text, limits);
        if (!source.hasValue()) return Output::failure(source.error());
        const auto alias = collectReferences(source.value(), package, result.configurations);
        if (!alias.hasValue()) return Output::failure(alias.error());
        if (active || alias.value().empty()) continue;
        auto next = loader::removeConfigurationEntries(source.value(), package.pluginId.toStdString(), alias.value(), limits);
        if (!next.hasValue()) return Output::failure(next.error());
        result.offline.push_back({path, disk.value(), std::move(next).value(), {}});
    }
    result.configurations.removeDuplicates();
    return Output::success(std::move(result));
}

Result<void> WorkspacePurgeRegistry::Purge::applyOffline()
{
    for (auto& edit : offline) {
        auto changed = write(edit.path, edit.after, edit.before.version);
        if (!changed.hasValue()) return Result<void>::failure(changed.error());
        edit.written = std::move(changed).value();
    }
    return Result<void>::success();
}

Result<void> WorkspacePurgeRegistry::Purge::restoreOffline()
{
    std::optional<ErrorInfo> error;
    for (auto& edit : offline) {
        if (!edit.written) continue;
        const auto restored = loader::restoreConfigurationFile(*edit.written, edit.before);
        if (!restored.hasValue()) error = restored.error();
        else if (restored.value().outcome == loader::FileCommitOutcome::Conflict)
            error = restored.value().error.value_or(registryError("extensions.workspaceChangesCouldNotBeSaved"));
        else edit.written.reset();
    }
    return error ? Result<void>::failure(*error) : Result<void>::success();
}
}
