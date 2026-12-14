#pragma once

#include <plugin_runtime/extensions/catalog.hpp>
#include <functional>

namespace plugin_runtime::extensions {
struct ReviewedPackage {
    QString file, archiveHash, moduleId;
    std::optional<QString> installedHash;
    std::optional<UpdateSource> downloadedFrom;
    std::optional<QString> verifiedLegacyHash;
    bool reuse = false;
};

// Keeps one catalog writer lock and an unpublished index until the workspace accepts the whole set.
struct PreparedInstall {
    QVector<Package> packages;
    std::function<Result<void>()> commit;
};

bool matchesCompanion(const PackageCompanion& companion, const Package& package);
Result<PreparedInstall> prepareLinkedInstall(const QString& directory,
                                            const std::vector<ReviewedPackage>& selected);
}
