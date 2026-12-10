/** @file workspace_purge.hpp
 * @brief Keeps track of managed configuration files and fences destructive removal across processes.
 */
#pragma once
#include <plugin_runtime/extensions/catalog.hpp>
#include <plugin_runtime/loader/qt_file.hpp>
#include <QDir>
#include <QLockFile>
#include <memory>

namespace plugin_runtime::workbench {
class WorkspacePurgeRegistry {
public:
    explicit WorkspacePurgeRegistry(QString root);
    Result<void> enter();
    Result<void> remember(const QString& path);

    struct OfflineEdit {
        QString path;
        loader::ConfigurationFileSnapshot before;
        loader::ParsedConfiguration after;
        std::optional<loader::ConfigurationFileVersion> written;
    };

    struct Purge {
        std::unique_ptr<QLockFile> gate;
        std::vector<OfflineEdit> offline;
        QStringList configurations;
        std::string currentAlias;
        Result<void> applyOffline();
        Result<void> restoreOffline();
    };

    Result<Purge> plan(const extensions::Package& package, const loader::ParsedConfiguration& current,
                       const loader::ConfigurationFileVersion& currentBaseline) const;
private:
    Result<std::unique_ptr<QLockFile>> lock() const;
    Result<QStringList> paths() const;
    QDir root_;
    QString leasePath_;
    std::unique_ptr<QLockFile> lease_;
};
}
