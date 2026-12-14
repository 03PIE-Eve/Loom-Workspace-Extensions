/** @file catalog.cpp
 * @brief Atomically publish the desired per-user extensions. Running modules are owned by their hosts.
 */
#include "package_p.hpp"
#include "removal.hpp"
#include "linked_install.hpp"
#include "desktop_text.hpp"
#include <plugin_runtime/module/install.hpp>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QVersionNumber>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>
#include <algorithm>
#include <memory>
#include <utility>

namespace plugin_runtime::extensions {
namespace {
constexpr int maxIndexBytes = 32 * 1024 * 1024;
constexpr int writerWaitMs = 1000;
const QString indexName = QStringLiteral("extensions.json");
struct Index {
    QMap<QString, Package> current;
    // A released module/version cannot acquire a different payload even after an uninstall.
    QJsonObject releases;
    QSet<QString> retired;
    QSet<QString> retiredLocalizations;
    QString selectedLanguage;
};

const QString& localizationDigest(const Package& package)
{
    return package.kind == "language" ? package.sha256 : package.localizationHash;
}

QString localizationPath(const QDir& root, const QString& sha256)
{
    return root.filePath("languages/" + sha256 + ".json");
}

bool redirected(const QFileInfo& info) { return info.isSymLink() || info.isJunction(); }

ErrorInfo indexError(const QString& message, ErrorCode code = ErrorCode::ConfigInvalid)
{
    auto result = makeError(code, message.toStdString());
    result.phase = "extensions.catalog";
    return result;
}

enum class ReleaseFields { Current, BeforeResources };

QJsonObject serialize(const UpdateSource& source)
{
    return {{"repository", source.repository}, {"repositoryId", static_cast<double>(source.repositoryId)}};
}

QJsonObject serialize(const Package& p, ReleaseFields fields = ReleaseFields::Current)
{
    QJsonObject json{{"formatVersion", p.kind == "language" ? 1 : 2}, {"kind", p.kind}, {"name", p.name}, {"publisher", p.publisher},
        {"description", p.description}, {"defaultConfig", QJsonDocument::fromJson(p.defaultConfig.toUtf8()).object()},
        {"moduleId", p.moduleId}, {"pluginId", p.pluginId}, {"version", p.version}, {"sha256", p.sha256},
        {"packageHash", p.packageHash}, {"icon", QString::fromLatin1(p.icon.toBase64())}};
    if (!p.locale.isEmpty()) json.insert("locale", p.locale);
    if (!p.localizationHash.isEmpty()) json.insert("localizationHash", p.localizationHash);
    // Omit absent metadata to retain the fingerprints of previously published releases.
    for (const auto& member : detail::markdownMembers)
        if (!(p.*member.text).isEmpty()) json.insert(member.catalogKey, p.*member.text);
    if (fields == ReleaseFields::BeforeResources) return json;
    if (!p.categories.isEmpty()) json.insert("categories", QJsonArray::fromStringList(p.categories));
    if (!p.homepage.isEmpty()) json.insert("homepage", p.homepage);
    if (!p.repository.isEmpty()) json.insert("repository", p.repository);
    if (!p.issues.isEmpty()) json.insert("bugs", p.issues);
    if (!p.license.isEmpty()) json.insert("license", p.license);
    if (p.updateSource) json.insert("updateSource", serialize(*p.updateSource));
    if (!p.companions.empty()) {
        QJsonArray companions;
        for (const auto& link : p.companions) {
            companions.append(QJsonObject{{"moduleId", link.moduleId}, {"repository", link.repository},
                {"repositoryId", static_cast<double>(link.repositoryId)}, {"minVersion", link.minVersion},
                {"maxVersion", link.maxVersion}, {"optional", link.optional}});
        }
        json.insert("companions", companions);
    }
    if (!p.workbenchVersion.isEmpty())
        json.insert("workbench", QJsonObject{{"version", p.workbenchVersion}, {"contract", p.workbenchContract}});
    return json;
}

QString fingerprint(const Package& p, ReleaseFields fields = ReleaseFields::Current)
{
    auto json = serialize(p, fields);
    json.insert("formatVersion", 1); // Keep catalog release fingerprints independent of archive schema upgrades.
    json.remove("packageHash"); // A ZIP timestamp alone must not change release identity.
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(json).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

QString releaseKey(const Package& p) { return p.moduleId + '/' + p.version; }
bool digest(const QString& value)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    return pattern.match(value).hasMatch();
}

Result<Package> deserialize(const QJsonObject& object, const QDir& root)
{
    Package p;
    // An installed record is index metadata, not an installable archive. Allow the user to remove
    // an old native selection even when its binary was built against a superseded host contract.
    auto presentation = object;
    if (presentation.value("kind") != "language" && presentation.value("formatVersion") == QJsonValue(1))
        presentation.insert("formatVersion", 2);
    const auto read = detail::readPresentation(presentation, p);
    if (!read.hasValue()) return Result<Package>::failure(read.error());
    if (object.contains("downloadedFrom")) {
        auto source = detail::readUpdateSource(object.value("downloadedFrom"));
        if (!source.hasValue()) return Result<Package>::failure(source.error());
        p.downloadedFrom = std::move(source).value();
    }
    for (const auto& member : detail::markdownMembers) {
        if (!object.contains(member.catalogKey)) continue;
        const auto text = detail::decodeMarkdown(object.value(member.catalogKey).toString().toUtf8(), member);
        if (!text.hasValue()) return Result<Package>::failure(text.error());
        p.*member.text = text.value();
    }
    p.moduleId = object.value("moduleId").toString();
    p.pluginId = object.value("pluginId").toString();
    p.version = object.value("version").toString();
    p.packageHash = object.value("packageHash").toString();
    p.sha256 = object.value("sha256").toString();
    p.locale = object.value("locale").toString();
    p.localizationHash = object.value("localizationHash").toString();
    const bool language = p.kind == "language";
    if (!digest(p.sha256) || !digest(p.packageHash) || !detail::validPackageId(p.moduleId) ||
        !detail::validPackageVersion(p.version) ||
        (object.contains("localizationHash") && (language || !digest(p.localizationHash))) ||
        isReservedIdentity(p.moduleId, p.pluginId) ||
        (language ? !p.pluginId.isEmpty() || !detail::validLanguageLocale(p.locale)
                  : !detail::validPackageId(p.pluginId) || !p.locale.isEmpty()))
        return Result<Package>::failure(indexError(workspaceText("extensions.invalidExtensionIdentityInTheCatalog")));
    const auto encoded = object.value("icon").toString().toLatin1();
    if (!encoded.isEmpty()) {
        p.icon = QByteArray::fromBase64(encoded);
        if (!detail::validIcon(p.icon) || p.icon.toBase64() != encoded)
            return Result<Package>::failure(indexError(workspaceText("extensions.invalidIconInTheExtensionCatalog")));
    }
    if (object.contains("packageBytes")) {
        p.packageBytes = object.value("packageBytes").toInt(-1);
        if (p.packageBytes <= 0)
            return Result<Package>::failure(indexError(workspaceText("extensions.invalidArchiveSizeInTheExtensionCatalog")));
    }
    if (object.contains("installedAt")) {
        p.installedAt = QDateTime::fromString(object.value("installedAt").toString(), Qt::ISODateWithMs);
        if (!p.installedAt.isValid() || p.installedAt.timeSpec() != Qt::UTC)
            return Result<Package>::failure(indexError(workspaceText("extensions.invalidUTCInstallationTimeInTheExtension")));
    }
    // Only a validated digest, never a path from mutable catalog JSON, forms the artifact location.
    if (!localizationDigest(p).isEmpty()) p.resourcePath = localizationPath(root, localizationDigest(p));
    if (!language)
        p.manifestPath = root.filePath("artifacts/" + p.sha256 + "/module.json");
    return Result<Package>::success(std::move(p));
}

Result<Index> load(const QDir& root)
{
    using Output = Result<Index>;
    if (!root.isAbsolute()) return Output::failure(indexError(workspaceText("extensions.anAbsoluteExtensionDirectoryIsRequired")));
    QFile file(root.filePath(indexName));
    if (!file.exists()) return Output::success({});
    if (!file.open(QIODevice::ReadOnly)) return Output::failure(indexError(file.errorString(), ErrorCode::ConfigIo));
    const auto bytes = file.read(maxIndexBytes + 1);
    if (bytes.size() > maxIndexBytes || file.error() != QFileDevice::NoError)
        return Output::failure(indexError(workspaceText("extensions.couldNotReadExtensionCatalogWithinIts")));
    const auto json = QJsonDocument::fromJson(bytes).object();
    if (json.value("formatVersion") != QJsonValue(1) || !json.value("extensions").isArray() ||
        !json.value("releases").isObject()) return Output::failure(indexError(workspaceText("extensions.invalidExtensionCatalog")));
    Index index;
    index.releases = json.value("releases").toObject();
    for (auto entry : {std::make_pair("retired", &index.retired),
                       std::make_pair("retiredLanguages", &index.retiredLocalizations)}) {
        if (json.contains(entry.first) && !json.value(entry.first).isArray())
            return Output::failure(indexError(workspaceText("extensions.invalidRetiredArtifactList")));
        for (const auto item : json.value(entry.first).toArray()) {
            const auto hash = item.toString();
            if (!digest(hash)) return Output::failure(indexError(workspaceText("extensions.invalidRetiredArtifactDigest")));
            entry.second->insert(hash);
        }
    }
    QSet<QString> plugins, locales;
    for (const auto entry : json.value("extensions").toArray()) {
        auto parsed = deserialize(entry.toObject(), root);
        if (!parsed.hasValue()) return Output::failure(parsed.error());
        auto p = std::move(parsed).value();
        const bool language = p.kind == "language";
        if (index.current.contains(p.moduleId) ||
            (language ? locales.contains(p.locale) : plugins.contains(p.pluginId) || index.retired.contains(p.sha256)) ||
            index.retiredLocalizations.contains(localizationDigest(p)) ||
            index.releases.value(releaseKey(p)).toString() != fingerprint(p))
            return Output::failure(indexError(workspaceText("extensions.inconsistentIdentityOrReleaseRecordInThe")));
        if (language) locales.insert(p.locale);
        else plugins.insert(p.pluginId);
        index.current.insert(p.moduleId, p);
    }
    const auto selected = index.current.constFind(json.value("selectedLanguage").toString());
    if (selected != index.current.cend() && selected->kind == "language") index.selectedLanguage = selected->moduleId;
    return Output::success(std::move(index));
}

Result<void> prepareSave(QSaveFile& output, const Index& index)
{
    QJsonArray records;
    for (const auto& p : index.current) {
        auto record = serialize(p);
        // Local installation facts must not change release identity.
        if (p.packageBytes > 0) record.insert("packageBytes", static_cast<double>(p.packageBytes));
        if (p.installedAt.isValid()) record.insert("installedAt", p.installedAt.toString(Qt::ISODateWithMs));
        if (p.downloadedFrom) record.insert("downloadedFrom", serialize(*p.downloadedFrom));
        records.append(record);
    }
    QJsonArray retired;
    for (const auto& hash : index.retired) retired.append(hash);
    QJsonObject state{{"formatVersion", 1}, {"extensions", records}, {"releases", index.releases}, {"retired", retired}};
    if (!index.selectedLanguage.isEmpty()) state.insert("selectedLanguage", index.selectedLanguage);
    if (!index.retiredLocalizations.isEmpty()) {
        QJsonArray languages;
        for (const auto& hash : index.retiredLocalizations) languages.append(hash);
        state.insert("retiredLanguages", languages);
    }
    const auto bytes = QJsonDocument(state).toJson(QJsonDocument::Compact);
    output.setDirectWriteFallback(false);
    if (bytes.size() > maxIndexBytes || !output.open(QIODevice::WriteOnly) ||
        output.write(bytes) != bytes.size())
        return Result<void>::failure(indexError(workspaceText("extensions.cannotAtomicallyPublishTheExtensionCatalog"), ErrorCode::ConfigIo));
    return Result<void>::success();
}

Result<void> save(const QDir& root, const Index& index)
{
    QSaveFile output(root.filePath(indexName));
    const auto staged = prepareSave(output, index);
    if (!staged.hasValue()) return staged;
    if (!output.commit())
        return Result<void>::failure(indexError(workspaceText("extensions.cannotAtomicallyPublishTheExtensionCatalog"), ErrorCode::ConfigIo));
    return Result<void>::success();
}

void collect(const QDir& root, Index& index)
{
    // The queue is durable before the first deletion. Losing this housekeeping write only retries a missing hash.
    bool changed = false;
    for (auto it = index.retired.begin(); it != index.retired.end();) {
        if (detail::reclaimArtifact(root.filePath("artifacts"), *it)) {
            it = index.retired.erase(it);
            changed = true;
        } else ++it;
    }
    if (!redirected(QFileInfo(root.filePath("languages")))) {
        for (auto it = index.retiredLocalizations.begin(); it != index.retiredLocalizations.end();) {
            const auto file = localizationPath(root, *it);
            if (QFile::remove(file) || (!QFileInfo::exists(file) && !QFileInfo(file).isSymLink())) {
                it = index.retiredLocalizations.erase(it);
                changed = true;
            } else ++it;
        }
    }
    if (changed) (void)save(root, index);
}

Result<QByteArray> verifiedLocalizationBytes(const QString& path, const QString& sha256)
{
    using Output = Result<QByteArray>;
    const auto info = QFileInfo(path);
    QFile file(path);
    if (redirected(info) || redirected(QFileInfo(info.absolutePath())) || !info.isFile() ||
        !file.open(QIODevice::ReadOnly))
        return Output::failure(indexError(workspaceText("language.cannotReadTheInstalledLanguagePack"), ErrorCode::ConfigIo));
    const auto bytes = file.read(detail::maxLanguageBytes + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() > detail::maxLanguageBytes ||
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != sha256.toLatin1())
        return Output::failure(indexError(workspaceText("language.theLanguagePackHasChangedReviewIt"), ErrorCode::ConfigConflict));
    return Output::success(bytes);
}

Result<QJsonObject> verifiedLocalizations(const QDir& root, const Package& package)
{
    const auto& hash = localizationDigest(package);
    if (hash.isEmpty()) return Result<QJsonObject>::success({});
    if (!root.isAbsolute() || !digest(hash))
        return Result<QJsonObject>::failure(indexError(workspaceText("extensions.invalidExtensionIdentityInTheCatalog")));
    const auto bytes = verifiedLocalizationBytes(localizationPath(root, hash), hash);
    if (!bytes.hasValue()) return Result<QJsonObject>::failure(bytes.error());
    return detail::readLocalizationSnapshot(bytes.value(), package.kind == "language");
}

Result<bool> installLocalizations(const QDir& root, const QString& staging, Package& package)
{
    using Output = Result<bool>;
    const auto& hash = localizationDigest(package);
    if (hash.isEmpty()) return Output::success(false);
    const auto bytes = verifiedLocalizationBytes(QDir(staging).filePath(QLatin1String(detail::localizationSnapshotFile)), hash);
    if (!bytes.hasValue()) return Output::failure(bytes.error());
    package.resourcePath = localizationPath(root, hash);
    const QFileInfo resource(package.resourcePath);
    const bool existed = resource.exists();
    QSaveFile output(package.resourcePath);
    if (redirected(QFileInfo(root.filePath("languages"))) || redirected(resource) ||
        !root.mkpath("languages") || !output.open(QIODevice::WriteOnly) ||
        output.write(bytes.value()) != bytes.value().size() || !output.commit())
        return Output::failure(indexError(workspaceText("language.cannotInstallTheLanguagePack"), ErrorCode::ConfigIo));
    return Output::success(!existed);
}

Result<void> installNative(const QString& store, const QString& staging, Package& package, const Index& index)
{
    const auto install = [&] { return module::installModuleArtifact(staging.toStdString(), "module.json", store.toStdString()); };
    const auto installed = [&] {
        auto first = install();
        if (first.hasValue() || !index.current.contains(package.moduleId) ||
            index.current.value(package.moduleId).sha256 != package.sha256)
            return first;
        const auto& phase = first.error().phase;
        if (phase != "module.install.conflict" && phase != "module.hash" && phase != "module.manifest")
            return first;
        QFile manifest(QDir(staging).filePath("module.json"));
        if (!manifest.open(QIODevice::ReadOnly)) return first;
        const auto library = QJsonDocument::fromJson(manifest.readAll()).object().value("library").toString();
        if (library.isEmpty() || !detail::preserveDamagedArtifact(store, package.sha256, library)) return first;
        return install();
    }();
    if (!installed.hasValue()) return Result<void>::failure(installed.error());
    package.manifestPath = QString::fromStdString(installed.value().artifact().manifestPath());
    return Result<void>::success();
}

void retire(Index& index, const Package& package, const Package* replacement = nullptr)
{
    if (package.kind != "language" && (!replacement || package.sha256 != replacement->sha256))
        index.retired.insert(package.sha256);
    const auto& hash = localizationDigest(package);
    if (hash.isEmpty() || (replacement && hash == localizationDigest(*replacement))) return;
    const bool shared = std::any_of(index.current.cbegin(), index.current.cend(), [&](const auto& current) {
        return current.moduleId != package.moduleId && localizationDigest(current) == hash;
    });
    if (!shared) index.retiredLocalizations.insert(hash);
}
}

Catalog::Catalog(QString root) : root_(QDir::cleanPath(root)) {}

Result<QVector<Package>> Catalog::installed(LanguageSelection* requestedLanguage) const
{
    const QDir root(root_);
    auto loaded = load(root);
    if (!loaded.hasValue()) return Result<QVector<Package>>::failure(loaded.error());
    auto index = std::move(loaded).value();
    if (!index.retired.isEmpty() || !index.retiredLocalizations.isEmpty()) {
        QLockFile lock(root.filePath("catalog.lock"));
        if (lock.tryLock()) {
            auto latest = load(root);
            if (!latest.hasValue()) return Result<QVector<Package>>::failure(latest.error());
            index = std::move(latest).value();
            collect(root, index);
        }
    }
    if (requestedLanguage) {
        *requestedLanguage = {index.selectedLanguage, false};
        const auto package = index.current.constFind(requestedLanguage->moduleId);
        if (package != index.current.cend())
            requestedLanguage->resourceValid = verifiedLocalizations(root, *package).hasValue();
    }
    return Result<QVector<Package>>::success(index.current.values().toVector());
}

Result<Package> Catalog::install(const QString& file, const QString& expectedPackageHash, const QString& expectedModuleId,
                                 std::optional<QString> expectedInstalledHash,
                                 std::optional<UpdateSource> downloadedFrom, std::optional<QString> verifiedLegacyHash)
{
    return installPackage(file, expectedPackageHash, expectedModuleId, std::move(expectedInstalledHash),
                          std::move(downloadedFrom), std::move(verifiedLegacyHash), false);
}

Result<void> Catalog::installDefault(const QString& file, const QString& sha256)
{
    const auto installed = installPackage(file, sha256, {}, {}, {}, {}, true);
    return installed.hasValue() ? Result<void>::success() : Result<void>::failure(installed.error());
}

bool matchesCompanion(const PackageCompanion& companion, const Package& package)
{
    const auto version = QVersionNumber::fromString(package.version);
    return package.moduleId == companion.moduleId && package.companions.empty() &&
        (package.kind == "business" || package.kind == "service") &&
        package.updateSource == UpdateSource{companion.repository, companion.repositoryId} &&
        version.toString() == package.version && version >= QVersionNumber::fromString(companion.minVersion) &&
        version < QVersionNumber::fromString(companion.maxVersion);
}

namespace {
struct PendingIndex {
    explicit PendingIndex(const QString& directory)
        : root(directory), lock(root.filePath("catalog.lock")), output(root.filePath(indexName)) {}
    QDir root;
    QLockFile lock;
    QSaveFile output;
    Index index;
    QStringList newArtifacts, newLocalizations;
    bool committed = false;
    ~PendingIndex()
    {
        if (committed) return;
        for (const auto& hash : newArtifacts)
            (void)detail::reclaimArtifact(root.filePath("artifacts"), hash);
        if (!redirected(QFileInfo(root.filePath("languages"))))
            for (const auto& path : newLocalizations) (void)QFile::remove(path);
    }
    Result<void> publish()
    {
        if (committed || !output.commit())
            return Result<void>::failure(indexError(workspaceText("extensions.cannotAtomicallyPublishTheExtensionCatalog"), ErrorCode::ConfigIo));
        committed = true;
        collect(root, index);
        lock.unlock();
        return Result<void>::success();
    }
};

Result<Package> stagePackage(PendingIndex& batch, const ReviewedPackage& review, bool seed)
{
    using Output = Result<Package>;
    auto& index = batch.index;
    const auto& root = batch.root;
    const auto& [file, expectedPackageHash, expectedModuleId, expectedInstalledHash, downloadedFrom, verifiedLegacyHash, reuse] = review;
    if (reuse) {
        const auto installed = index.current.constFind(expectedModuleId);
        if (installed == index.current.cend() || installed->packageHash != expectedPackageHash ||
            expectedInstalledHash != expectedPackageHash)
            return Output::failure(indexError(workspaceText("extensions.theInstalledVersionChangedAfterPreviewReview"), ErrorCode::ConfigConflict));
        return Output::success(*installed);
    }
    QTemporaryDir staging;
    if (!staging.isValid()) return Output::failure(indexError(workspaceText("extensions.cannotCreateStagingDirectory"), ErrorCode::ConfigIo));
    auto unpacked = detail::unpack(file, staging.path());
    if (!unpacked.hasValue()) return Output::failure(unpacked.error());
    auto p = std::move(unpacked).value();
    if (p.packageHash != expectedPackageHash) return Output::failure(indexError(workspaceText("extensions.packageChangedSincePreview")));
    if (!expectedModuleId.isEmpty() && p.moduleId != expectedModuleId)
        return Output::failure(indexError(workspaceText("extensions.theSelectedPackageHasADifferentModule")));

    const bool language = p.kind == "language";
    if (!root.mkpath(language ? "." : "artifacts"))
        return Output::failure(indexError(workspaceText("extensions.cannotOpenExtensionStorage"), ErrorCode::ConfigIo));
    const auto selected = index.current.constFind(p.moduleId);
    if (seed) {
        const auto releases = index.releases.keys();
        const auto module = p.moduleId + '/';
        // The durable release history survives uninstall and prevents a default from reappearing.
        if (std::any_of(releases.cbegin(), releases.cend(), [&](const QString& key) { return key.startsWith(module); }))
            return Output::success(std::move(p));
    }
    if (expectedInstalledHash && *expectedInstalledHash !=
            (selected == index.current.cend() ? QString{} : selected->packageHash))
        return Output::failure(indexError(workspaceText("extensions.theInstalledVersionChangedAfterPreviewReview"), ErrorCode::ConfigConflict));
    if (downloadedFrom) {
        auto source = detail::readUpdateSource(serialize(*downloadedFrom));
        if (!source.hasValue()) return Output::failure(source.error());
        const auto verified = std::move(source).value();
        if (p.updateSource && *p.updateSource != verified)
            return Output::failure(indexError(workspaceText("github.repositoryChanged"), ErrorCode::ConfigConflict));
        if (selected != index.current.cend()) {
            const auto origin = selected->updateSource ? selected->updateSource : selected->downloadedFrom;
            const bool sourceNotAuthorized = (origin && origin != downloadedFrom) || p.updateSource != downloadedFrom;
            const bool attachLegacyBusiness = p.kind == "business" && selected->publisher == p.publisher &&
                !p.publisher.isEmpty() && (origin || (verifiedLegacyHash && *verifiedLegacyHash == selected->packageHash));
            const bool unreviewedFirstSource = !selected->updateSource &&
                ((p.kind != "language" && !attachLegacyBusiness) || !expectedInstalledHash ||
                selected->kind != p.kind || selected->pluginId != p.pluginId ||
                QVersionNumber::fromString(p.version) <= QVersionNumber::fromString(selected->version));
            if (sourceNotAuthorized || unreviewedFirstSource)
                return Output::failure(indexError(workspaceText("github.repositoryChanged"), ErrorCode::ConfigConflict));
        }
        p.downloadedFrom = verified;
    }
    const auto identity = fingerprint(p);
    const auto published = index.releases.value(releaseKey(p));
    if (!published.isUndefined() && published.toString() != identity) {
        // load() has already checked the selected record against this release fingerprint.
        // An identical archive may now expose fields that the previous reader didn't record.
        const bool sameLegacyRelease = selected != index.current.cend() && selected->version == p.version &&
            selected->packageHash == p.packageHash && published.toString() == fingerprint(p, ReleaseFields::BeforeResources);
        if (!sameLegacyRelease)
            return Output::failure(indexError(workspaceText("extensions.thisModuleVersionWasAlreadyPublishedWith")));
    }
    bool localizationReferenced = false;
    const auto& localization = localizationDigest(p);
    for (const auto& current : index.current) {
        if (current.moduleId == p.moduleId &&
            (current.pluginId != p.pluginId || current.kind != p.kind || current.locale != p.locale))
            return Output::failure(indexError(workspaceText("extensions.anUpdateCannotChangeTheExtensionS")));
        if (!p.pluginId.isEmpty() && current.pluginId == p.pluginId && current.moduleId != p.moduleId)
            return Output::failure(indexError(workspaceText("extensions.thePluginIDAlreadyBelongsToAnother")));
        if (!p.locale.isEmpty() && current.locale == p.locale && current.moduleId != p.moduleId)
            return Output::failure(indexError(workspaceText("language.selectionChanged")));
        localizationReferenced |= !localization.isEmpty() && localizationDigest(current) == localization;
    }
    const auto resource = installLocalizations(root, staging.path(), p);
    if (!resource.hasValue()) return Output::failure(resource.error());
    if (resource.value() && !localizationReferenced) batch.newLocalizations.push_back(p.resourcePath);
    if (!language) {
        const auto existing = QFileInfo::exists(root.filePath("artifacts/" + p.sha256)) ||
            std::any_of(index.current.cbegin(), index.current.cend(), [&](const auto& row) { return row.sha256 == p.sha256; });
        const auto artifact = installNative(root.filePath("artifacts"), staging.path(), p, index);
        if (!artifact.hasValue()) return Output::failure(artifact.error());
        if (!existing) batch.newArtifacts.push_back(p.sha256);
    }
    const auto previous = index.current.constFind(p.moduleId);
    const bool sameArchive = previous != index.current.cend() && previous->packageHash == p.packageHash;
    p.installedAt = sameArchive && previous->installedAt.isValid() ? previous->installedAt : QDateTime::currentDateTimeUtc();
    if (previous != index.current.cend()) retire(index, *previous, &p);
    if (!language) index.retired.remove(p.sha256);
    index.retiredLocalizations.remove(localization);
    index.releases.insert(releaseKey(p), identity);
    index.current.insert(p.moduleId, p);
    return Output::success(std::move(p));
}

Result<PreparedInstall> prepareInstall(const QString& directory, const std::vector<ReviewedPackage>& selected, bool seed)
{
    using Output = Result<PreparedInstall>;
    const auto conflict = [] { return Output::failure(indexError(workspaceText("extensions.packageChangedSincePreview"), ErrorCode::ConfigConflict)); };
    if (selected.empty() || selected.front().reuse) return conflict();
    auto pending = std::make_shared<PendingIndex>(directory);
    const auto& root = pending->root;
    if (!root.isAbsolute() || !root.mkpath("."))
        return Output::failure(indexError(workspaceText("extensions.cannotOpenExtensionStorage"), ErrorCode::ConfigIo));
    if (!pending->lock.tryLock(writerWaitMs))
        return Output::failure(indexError(workspaceText("extensions.extensionCatalogIsBusy"), ErrorCode::ConfigIo));
    auto loaded = load(root);
    if (!loaded.hasValue()) return Output::failure(loaded.error());
    pending->index = std::move(loaded).value();

    PreparedInstall prepared;
    auto primary = stagePackage(*pending, selected.front(), seed);
    if (!primary.hasValue()) return Output::failure(primary.error());
    prepared.packages.append(std::move(primary).value());
    const auto links = prepared.packages.front().companions;
    std::size_t position = 1;
    for (const auto& link : links) {
        if (position == selected.size() || selected[position].moduleId != link.moduleId) {
            if (link.optional) continue;
            return conflict();
        }
        const auto& candidate = selected[position++];
        const auto installed = pending->index.current.value(link.moduleId);
        if (!installed.moduleId.isEmpty() &&
            (installed.updateSource != UpdateSource{link.repository, link.repositoryId} ||
             (!candidate.reuse && matchesCompanion(link, installed) &&
              installed.workbenchContract == prepared.packages.front().workbenchContract))) return conflict();
        auto staged = stagePackage(*pending, candidate, false);
        if (!staged.hasValue()) return Output::failure(staged.error());
        if (!matchesCompanion(link, staged.value()) ||
            QVersionNumber::fromString(staged.value().version) < QVersionNumber::fromString(installed.version))
            return conflict();
        prepared.packages.append(std::move(staged).value());
    }
    if (position != selected.size()) return conflict();
    const auto staged = prepareSave(pending->output, pending->index);
    if (!staged.hasValue()) return Output::failure(staged.error());
    prepared.commit = [pending] { return pending->publish(); };
    return Output::success(std::move(prepared));
}
}

Result<PreparedInstall> prepareLinkedInstall(const QString& directory, const std::vector<ReviewedPackage>& selected)
{
    return prepareInstall(directory, selected, false);
}

Result<Package> Catalog::installPackage(const QString& file, const QString& expectedPackageHash, const QString& expectedModuleId,
                                        std::optional<QString> expectedInstalledHash,
                                        std::optional<UpdateSource> downloadedFrom, std::optional<QString> verifiedLegacyHash,
                                        bool seed)
{
    auto prepared = prepareInstall(root_, {{file, expectedPackageHash, expectedModuleId, expectedInstalledHash,
                                            downloadedFrom, verifiedLegacyHash}}, seed);
    if (!prepared.hasValue()) return Result<Package>::failure(prepared.error());
    auto staged = std::move(prepared).value();
    auto result = staged.commit();
    if (!result.hasValue()) return Result<Package>::failure(result.error());
    return Result<Package>::success(std::move(staged.packages.front()));
}

Result<void> Catalog::remove(const QString& moduleId, const QString& expectedPackageHash)
{
    return removeInstallation(root_, moduleId, expectedPackageHash);
}

Result<void> removeInstallation(const QString& rootPath, const QString& moduleId, const QString& expectedPackageHash,
                                 const std::function<Result<void>()>& deleteData)
{
    const auto noInstallation = [&] {
        return deleteData ? Result<void>::failure(indexError(workspaceText("extensions.extensionIsNoLongerInstalled"),
                                                            ErrorCode::ConfigConflict)) : Result<void>::success();
    };
    const QDir root(rootPath);
    if (!root.isAbsolute()) return Result<void>::failure(indexError(workspaceText("extensions.anAbsoluteExtensionDirectoryIsRequired")));
    if (!root.exists()) return noInstallation();
    QLockFile lock(root.filePath("catalog.lock"));
    if (!lock.tryLock(writerWaitMs)) return Result<void>::failure(indexError(workspaceText("extensions.extensionCatalogIsBusy"), ErrorCode::ConfigIo));
    auto loaded = load(root);
    if (!loaded.hasValue()) return Result<void>::failure(loaded.error());
    auto index = std::move(loaded).value();
    auto current = index.current.find(moduleId);
    if (current == index.current.end()) return noInstallation();
    if (current->packageHash != expectedPackageHash)
        return Result<void>::failure(indexError(workspaceText("extensions.theInstalledVersionChangedReviewItBefore"),
                                                ErrorCode::ConfigConflict));
    // A mapped image may remain retired until its host exits.
    if (index.selectedLanguage == moduleId) index.selectedLanguage.clear();
    retire(index, *current);
    index.current.erase(current);
    if (!deleteData) {
        const auto committed = save(root, index);
        if (committed.hasValue()) collect(root, index);
        return committed;
    }
    QSaveFile output(root.filePath(indexName));
    const auto staged = prepareSave(output, index);
    if (!staged.hasValue()) return staged;
    const auto cleaned = deleteData();
    if (!cleaned.hasValue()) return cleaned;
    if (!output.commit())
        return Result<void>::failure(indexError(workspaceText("extensions.dataDeletedRemovalNeedsRetry"), ErrorCode::ConfigIo));
    collect(root, index);
    return Result<void>::success();
}

Result<Language> Catalog::selectedLanguage() const
{
    using Output = Result<Language>;
    const QDir root(root_);
    if (!root.isAbsolute() || !root.exists()) return Output::success({});
    QLockFile lock(root.filePath("catalog.lock"));
    if (!lock.tryLock(writerWaitMs)) return Output::success({});
    const auto index = load(root);
    if (!index.hasValue() || index.value().selectedLanguage.isEmpty()) return Output::success({});
    const auto& package = index.value().current.value(index.value().selectedLanguage);
    const auto messages = verifiedLocalizations(root, package);
    if (!messages.hasValue()) return Output::success({});
    return Output::success({package.locale, package.moduleId, package.sha256, messages.value()});
}

Result<QJsonObject> Catalog::localizations(const Package& package) const
{
    return verifiedLocalizations(QDir(root_), package);
}

Result<void> Catalog::selectLanguage(const QString& moduleId, const QString& expectedPackageHash, bool enable)
{
    const QDir root(root_);
    if (!root.isAbsolute() || !root.exists())
        return Result<void>::failure(indexError(workspaceText("language.selectionChanged"), ErrorCode::ConfigConflict));
    QLockFile lock(root.filePath("catalog.lock"));
    if (!lock.tryLock(writerWaitMs)) return Result<void>::failure(indexError(workspaceText("extensions.extensionCatalogIsBusy"), ErrorCode::ConfigIo));
    auto loaded = load(root);
    if (!loaded.hasValue()) return Result<void>::failure(loaded.error());
    auto index = std::move(loaded).value();
    const auto package = index.current.constFind(moduleId);
    if (package == index.current.cend() || package->kind != "language" || package->packageHash != expectedPackageHash)
        return Result<void>::failure(indexError(workspaceText("language.theLanguagePackHasChangedReviewIt"), ErrorCode::ConfigConflict));
    if (enable) {
        const auto messages = verifiedLocalizations(root, *package);
        if (!messages.hasValue()) return Result<void>::failure(messages.error());
        if (index.selectedLanguage == moduleId) return Result<void>::success();
        index.selectedLanguage = moduleId;
    } else {
        if (index.selectedLanguage.isEmpty()) return Result<void>::success();
        if (index.selectedLanguage != moduleId)
            return Result<void>::failure(indexError(workspaceText("language.selectionChanged"), ErrorCode::ConfigConflict));
        index.selectedLanguage.clear();
    }
    return save(root, index);
}
} // namespace plugin_runtime::extensions
