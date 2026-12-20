/** @file catalog_test.cpp
 * @brief 按真实归档、安装索引和崩溃恢复约束验证目录操作。
 */
#include <plugin_runtime/extensions/catalog.hpp>
#include "desktop_text.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QTemporaryDir>
#include <stdexcept>
#include <string>

using plugin_runtime::extensions::Catalog;
namespace {
/** @brief 发布构建也要检查断言并保留失败原因。 */
void expect(bool condition, const char* reason)
{
    if (!condition) throw std::runtime_error(reason);
}
/** @brief 取得目录操作结果，失败时附上发生阶段。 */
template<class T>
T require(plugin_runtime::Result<T> result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().phase + ": " + result.error().message);
    return std::move(result).value();
}
/** @brief 写入完整的测试文件，拒绝短写。 */
void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    expect(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(), "write failed");
}
/** @brief 按原始字节读取归档、索引或工作区，保留换行差异。 */
QByteArray read(const QString& path)
{
    QFile file(path);
    expect(file.open(QIODevice::ReadOnly), "read failed");
    return file.readAll();
}
/** @brief 在隔离目录中运行打包工具，出错时报告标准错误。 */
void run(const QString& program, const QStringList& args, const QString& cwd)
{
    QProcess process;
    process.setWorkingDirectory(cwd);
    process.start(program, args);
    expect(process.waitForFinished(30000), "CMake timed out");
    if (process.exitCode() != 0) throw std::runtime_error(process.readAllStandardError().toStdString());
}
/** @brief 检查发布来源、实际下载仓库及确认时的版本约束。 */
void remoteSources(const QStringList& args, const QDir& dir)
{
    using plugin_runtime::extensions::UpdateSource;
    const UpdateSource approved{"https://github.com/extension-test/language", 3001};
    const UpdateSource elsewhere{"https://github.com/another/language", 4002};
    const auto root = dir.filePath("approved sources");
    Catalog catalog(root);
    write(dir.filePath("l10n.remote.json"), R"({"hello":"Bonjour"})");
    const auto build = [&](const QString& version, const QJsonValue& source) {
        QJsonObject descriptor{{"formatVersion", 1}, {"kind", "language"}, {"name", "Source fixture"},
            {"publisher", "Test"}, {"moduleId", "org.test.remote"}, {"locale", "fr"}, {"version", version},
            {"translations", QJsonArray{QJsonObject{{"id", "org.test.application"}, {"path", "l10n.remote.json"}}}}};
        if (!source.isUndefined()) descriptor.insert("updateSource", source);
        const auto metadata = dir.filePath("remote-package.json");
        const auto archive = dir.filePath("remote-" + version + ".pluginpkg");
        write(metadata, QJsonDocument(descriptor).toJson());
        run(args[1], {"-DPACKAGE_JSON=" + metadata, "-DOUTPUT=" + archive, "-P", args[2]}, dir.path());
        return archive;
    };
    const QJsonObject declared{{"repository", approved.repository}, {"repositoryId", 3001}};
    const auto first = build("1.0.0", declared);
    const auto review = require(Catalog::preview(first));
    expect(review.updateSource && *review.updateSource == approved, "package declares verified update identity");
    expect(!catalog.install(first, review.packageHash, review.moduleId, QString{}, elsewhere).hasValue(),
           "a GitHub asset cannot assert an unrelated repository");
    auto installed = require(catalog.install(first, review.packageHash, review.moduleId, QString{}, approved));
    expect(installed.downloadedFrom && *installed.downloadedFrom == approved, "origin stored at installation");
    const auto reopened = require(Catalog(root).installed());
    expect(reopened.size() == 1 && reopened.first().updateSource == review.updateSource &&
           reopened.first().downloadedFrom == installed.downloadedFrom, "approved and actual origins round-trip");
    const auto newer = build("1.1.0", declared);
    const auto candidate = require(Catalog::preview(newer));
    expect(!catalog.install(newer, candidate.packageHash, candidate.moduleId, QString{}, approved).hasValue(),
           "an installation between download and confirmation invalidates review");
    expect(require(catalog.install(newer, candidate.packageHash, candidate.moduleId, review.packageHash, approved)).version == "1.1.0",
           "confirmed update from approved repository succeeds");
}
/** @brief 以语言包验证共享资源、索引发布、断电恢复和撤销。 */
void languagePackages(const QStringList& args, const QDir& dir)
{
    const auto metadata = dir.filePath("language-package.json");
    Catalog catalog(dir.filePath("language catalog"));
    const auto packBundles = [&](const QString& id, const QString& locale, const QString& version,
                                 const QMap<QString, QByteArray>& bundles) {
        QJsonArray translations;
        for (auto entry = bundles.cbegin(); entry != bundles.cend(); ++entry) {
            const auto path = QStringLiteral("l10n.%1.json").arg(translations.size());
            write(dir.filePath(path), entry.value());
            translations.append(QJsonObject{{"id", entry.key()}, {"path", path}});
        }
        const QJsonObject descriptor{{"formatVersion", 1}, {"kind", "language"}, {"name", "Translations"},
            {"publisher", "Test"}, {"moduleId", id}, {"locale", locale}, {"version", version},
            {"translations", translations}};
        write(metadata, QJsonDocument(descriptor).toJson());
        const auto output = dir.filePath("language-" + id + '-' + version + ".pluginpkg");
        run(args[1], {"-DPACKAGE_JSON=" + metadata, "-DOUTPUT=" + output, "-P", args[2]}, dir.path());
        return output;
    };
    const auto pack = [&](const QString& id, const QString& locale, const QString& version, const QByteArray& messages,
                          const QString& owner = "org.pluginruntime.desktop") {
        return packBundles(id, locale, version, {{owner, messages}});
    };
    const QByteArray desktopMessages = R"({"settings.title":"Preferences"})";
    const QMap<QString, QByteArray> bundles{{"org.pluginruntime.desktop", desktopMessages},
        {"org.test.other", R"({"settings.title":"Other preferences","logs.instanceEpoch":"An unrelated key"})"}};
    const auto first = packBundles("org.test.french", "fr", "1.0.0", bundles);
    const auto second = packBundles("org.test.german", "de", "1.0.0", bundles);
    const auto preview = require(Catalog::preview(first));
    expect(preview.kind == "language" && preview.pluginId.isEmpty() && preview.locale == "fr" &&
        preview.resourcePath.isEmpty() && preview.manifestPath.isEmpty(), "data-only language review");
    expect(require(catalog.selectedLanguage()).locale == "en", "read-only English default");
    const auto french = require(catalog.install(first, preview.packageHash, preview.moduleId, QString{}));
    const auto germanPreview = require(Catalog::preview(second));
    const auto german = require(catalog.install(second, germanPreview.packageHash));
    const auto messages = read(french.resourcePath);
    expect(french.resourcePath == german.resourcePath && read(german.resourcePath) == messages, "shared immutable language data");
    expect(!catalog.install(first, preview.packageHash, preview.moduleId, QString{}).hasValue(), "language snapshot protects reinstall");
    const auto moved = pack(preview.moduleId, "fr", preview.version, desktopMessages, "org.test.moved");
    const auto movedPreview = require(Catalog::preview(moved));
    expect(!catalog.install(moved, movedPreview.packageHash).hasValue(), "owner changes affect the release fingerprint");
    expect(!catalog.selectLanguage(french.moduleId, QStringLiteral("stale"), true).hasValue(), "language selection binds hash");
    require(catalog.selectLanguage(french.moduleId, french.packageHash, true));
    const auto chosen = require(catalog.selectedLanguage());
    expect(chosen.locale == "fr" && chosen.moduleId == french.moduleId && chosen.sha256 == french.sha256 &&
        chosen.messages.value("org.pluginruntime.desktop").toObject().value("settings.title") == "Preferences" &&
        chosen.messages.value("org.test.other").toObject().value("settings.title") == "Other preferences",
        "same message ID resolves independently under each owner in the verified language snapshot");
    require(catalog.selectLanguage(german.moduleId, german.packageHash, true));
    const auto stale = catalog.selectLanguage(french.moduleId, french.packageHash, false);
    expect(!stale.hasValue() && stale.error().code == plugin_runtime::ErrorCode::ConfigConflict &&
        require(catalog.selectedLanguage()).locale == "de", "stale disable leaves another selection intact");
    require(catalog.remove(french.moduleId, french.packageHash));
    expect(QFileInfo::exists(german.resourcePath), "removing one language preserves shared data");

    const auto indexPath = dir.filePath("language catalog/extensions.json");
    const auto indexBytes = read(indexPath);
    const auto indexPermissions = QFile::permissions(indexPath);
    const QDir resources = QFileInfo(german.resourcePath).dir();
    const auto newer = pack(german.moduleId, "de", "2.0.0", R"({"settings.title":"Einstellungen"})");
    const auto newerPreview = require(Catalog::preview(newer));
    expect(QFile::setPermissions(indexPath, QFileDevice::ReadOwner | QFileDevice::ReadUser), "make catalog read-only");
    const auto rejectedInstall = catalog.install(newer, newerPreview.packageHash);
    expect(QFile::setPermissions(indexPath, indexPermissions), "restore catalog permissions");
    expect(!rejectedInstall.hasValue() && rejectedInstall.error().code == plugin_runtime::ErrorCode::ConfigIo &&
        !resources.exists(newerPreview.sha256 + ".json") && read(german.resourcePath) == messages &&
        read(indexPath) == indexBytes, "failed catalog publish removes only the new unreferenced language resource");

    // 同一目录的另一宿主可读已确认版本。配置写入和索引发布间中断时保留两代文件。
    const auto workspace = dir.filePath("session.yaml");
    const QByteArray baseline = "# baseline\nformatVersion: 1\nplugins: []\n";
    const QByteArray target = "# target\nformatVersion: 1\nplugins: []\n";
    write(workspace, baseline);
    require(catalog.recover(workspace));
    const plugin_runtime::extensions::ReviewedPackage review{
        newer, newerPreview.packageHash, german.moduleId, german.packageHash, {}, {}, false};
    auto candidate = require(catalog.prepareLinkedInstall({review}));
    const auto candidateData = candidate.packages.first().resourcePath;
    require(candidate.bindWorkspace(target.toStdString(), {}));
    expect(read(indexPath) == indexBytes && require(catalog.installed()).first().packageHash == german.packageHash,
           "uncommitted index is invisible");
    expect(!candidate.commit().hasValue(), "do not publish before saving the matching workspace");
    write(workspace, target);
    candidate.retainForRecovery();
    Catalog restarted(dir.filePath("language catalog"));
    expect(!candidate.commit().hasValue() && !restarted.collectRetired().hasValue() &&
           !restarted.remove(german.moduleId, german.packageHash).hasValue() &&
           QFileInfo::exists(candidateData) && read(german.resourcePath) == messages, "pending operation pins both versions");
    require(restarted.recover(workspace));
    expect(read(workspace) == baseline && read(indexPath) == indexBytes, "old index selects the exact old configuration");
    auto cancelled = require(restarted.prepareLinkedInstall({review}));
    require(cancelled.abort());
    expect(!cancelled.commit().hasValue() && read(indexPath) == indexBytes, "cancel releases the writer without publishing");
    auto accepted = require(restarted.prepareLinkedInstall({review}));
    require(accepted.bindWorkspace(target.toStdString(), {}));
    write(workspace, target);
    require(accepted.commit());
    expect(!accepted.commit().hasValue() && require(restarted.installed()).first().packageHash == newerPreview.packageHash,
           "a completed operation cannot be replayed");
    require(restarted.recover(workspace));
    expect(read(workspace) == target, "confirmed index preserves the new configuration");

    // 为后续损坏资源测试恢复原始快照。
    write(indexPath, indexBytes);
    write(german.resourcePath, messages);
    // A matching digest protects the bytes, but the stored data must still satisfy the translation contract.
    const QByteArray incompatible = R"({"org.pluginruntime.desktop":{"settings.title":42}})";
    const auto incompatibleHash = QString::fromLatin1(QCryptographicHash::hash(incompatible, QCryptographicHash::Sha256).toHex());
    write(resources.filePath(incompatibleHash + ".json"), incompatible);
    auto index = QJsonDocument::fromJson(indexBytes).object();
    auto record = index.value("extensions").toArray().first().toObject();
    record.insert("sha256", incompatibleHash);
    index.insert("extensions", QJsonArray{record});
    // 构造内容摘要匹配、翻译值无效的归档。安装归属同时间和字节数一样只属于本机。
    for (const auto* field : {"packageHash", "packageBytes", "installedAt", "installation"}) record.remove(field);
    auto releases = index.value("releases").toObject();
    const auto releaseHash = QCryptographicHash::hash(QJsonDocument(record).toJson(QJsonDocument::Compact),
                                                      QCryptographicHash::Sha256).toHex();
    releases.insert(german.moduleId + '/' + german.version, QString::fromLatin1(releaseHash));
    index.insert("releases", releases);
    write(indexPath, QJsonDocument(index).toJson());
    plugin_runtime::extensions::LanguageSelection requested;
    expect(require(catalog.installed(&requested)).size() == 1 && requested.moduleId == german.moduleId && !requested.resourceValid &&
        require(catalog.selectedLanguage()).locale == "en", "inventory and startup both reject invalid translations with a matching digest");
    write(indexPath, indexBytes);

    write(german.resourcePath, R"({"org.pluginruntime.desktop":{"settings.title":"Unverified"}})");
    expect(require(catalog.selectedLanguage()).locale == "en", "corrupt installed language falls back to English");
    expect(require(catalog.installed(&requested)).size() == 1 && requested.moduleId == german.moduleId && !requested.resourceValid,
        "fallback does not change the requested language");
    expect(!catalog.selectLanguage(german.moduleId, german.packageHash, true).hasValue(), "corrupt data cannot be enabled");
    require(catalog.install(second, german.packageHash, german.moduleId, german.packageHash));
    expect(require(catalog.selectedLanguage()).locale == "de", "exact confirmed reinstall restores a selected language");
    require(catalog.remove(german.moduleId, german.packageHash));
    expect(require(catalog.selectedLanguage()).locale == "en" && !QFileInfo::exists(german.resourcePath),
        "uninstall commits language selection and membership before reclaiming data");

    const auto rawPackage = [&](const QString& filename, const QString& locale, const QJsonValue& translations,
                                const QStringList& members) {
        QJsonObject descriptor{{"formatVersion", 1}, {"kind", "language"}, {"name", "Translations"},
            {"publisher", "Test"}, {"moduleId", "org.test.raw"}, {"locale", locale}, {"version", "1.0.0"}};
        if (translations.isArray()) descriptor.insert("translations", translations);
        write(dir.filePath("package.json"), QJsonDocument(descriptor).toJson());
        const auto path = dir.filePath(filename);
        run(args[1], QStringList{"-E", "tar", "cf", path, "--format=zip", "--", "package.json"} + members,
            dir.path());
        return path;
    };
    // Handcraft invalid archives to exercise preflight independently of the package writer.
    const QJsonArray owned{QJsonObject{{"id", "org.pluginruntime.desktop"}, {"path", "l10n.0.json"}}};
    write(dir.filePath("l10n.0.json"), desktopMessages);
    write(dir.filePath("unclaimed.json"), desktopMessages);
    const auto english = rawPackage("raw-english.pluginpkg", "en", owned, {"l10n.0.json"});
    const auto reserved = pack("org.pluginruntime.workspace.extensions", "es", "1.0.0", desktopMessages);
    const auto startup = pack("org.pluginruntime.startup", "es", "1.0.0", desktopMessages);
    expect(!Catalog::preview(english).hasValue() && Catalog::preview(reserved).hasValue() &&
        !Catalog::preview(startup).hasValue(),
        "English and startup are intrinsic; selected product identities belong to the installation profile");
    auto duplicate = owned;
    duplicate.append(QJsonObject{{"id", "org.test.other"}, {"path", "l10n.0.json"}});
    const auto alias = rawPackage("raw-alias.pluginpkg", "fr", duplicate, {"l10n.0.json"});
    const auto extra = rawPackage("raw-extra.pluginpkg", "fr", owned, {"l10n.0.json", "unclaimed.json"});
    auto escaping = owned;
    escaping.replace(0, QJsonObject{{"id", "org.pluginruntime.desktop"}, {"path", "../l10n.0.json"}});
    const auto unsafe = rawPackage("raw-unsafe.pluginpkg", "fr", escaping, {"l10n.0.json"});
    write(dir.filePath("language.json"), R"({"translations":{"settings.title":"Preferences"}})");
    const auto oldFormat = rawPackage("raw-flat.pluginpkg", "fr", {}, {"language.json"});
    expect(!Catalog::preview(alias).hasValue() && !Catalog::preview(extra).hasValue() &&
        !Catalog::preview(unsafe).hasValue() && !Catalog::preview(oldFormat).hasValue(),
        "only explicitly declared, unique, flat localization members are accepted");
    const auto malformed = pack("org.test.french", "fr", "2.0.0", R"({"settings.title":42})");
    expect(!Catalog::preview(malformed).hasValue(), "reject malformed translation data");
    const auto workspaceArgument = pack("org.test.french", "fr", "2.2.0",
        R"({"extensions.missingWorkspaceExtension":"Extension manquante"})", "org.pluginruntime.workspace.extensions");
    expect(!Catalog::preview(workspaceArgument).hasValue(),
        "reject parameters omitted from a message in the workspace's defaults");
    const auto insertedArgument = pack("org.test.french", "fr", "2.3.0",
        R"({"extensions.available":"Disponible %1"})", "org.pluginruntime.workspace.extensions");
    expect(!Catalog::preview(insertedArgument).hasValue(), "reject parameters added to a message without arguments");
}
/** @brief 使用临时目录测试完整的安装、版本切换、修复与卸载。 */
void test(const QStringList& args)
{
    QTemporaryDir temp;
    expect(temp.isValid() && args.size() == 6, "fixture arguments");
    QDir dir(temp.path());
    languagePackages(args, dir);
    remoteSources(args, dir);
    const auto bundled = require(Catalog::previewBundled(args[5]));
    const auto availableService = require(Catalog::preview(args[5]));
    expect(bundled.kind == "service" && bundled.moduleId == "org.pluginruntime.workspace.extensions" &&
        bundled.pluginId == "plugin_runtime.workspace.extensions" && bundled.sha256.size() == 64 &&
        availableService.packageHash == bundled.packageHash, "the package format admits service extensions independently of the profile");
    const auto root = dir.filePath("user catalog");
    const auto metadata = dir.filePath("package.json");
    Catalog catalog(root);
    expect(require(catalog.installed()).isEmpty() && !QFileInfo::exists(root), "read-only first launch");
    const auto pack = [&](const QString& dll, const QString& output, const QString& publisher,
                          const QString& readme = {}, const QJsonObject& fields = {}, const QString& changelog = {}) {
        QJsonObject descriptor{{"formatVersion", 2}, {"kind", "business"}, {"name", "Notebook"},
            {"publisher", publisher}, {"defaultConfig", QJsonObject{{"label", "Example"}}}};
        for (auto field = fields.begin(); field != fields.end(); ++field)
            descriptor.insert(field.key(), field.value());
        write(metadata, QJsonDocument(descriptor).toJson());
        const auto path = dir.filePath(output);
        run(args[1], {"-DLIBRARY=" + dll, "-DPACKAGE_JSON=" + metadata, "-DREADME=" + readme,
                      "-DCHANGELOG=" + changelog, "-DOUTPUT=" + path, "-P", args[2]}, dir.path());
        return path;
    };
    {
        const plugin_runtime::extensions::UpdateSource origin{"https://github.com/extension-test/business", 3002};
        const QJsonObject fields{{"updateSource", QJsonObject{{"repository", origin.repository}, {"repositoryId", 3002}}}};
        const auto legacyFile = pack(args[3], "unpinned-business.pluginpkg", "Publisher");
        const auto candidateFile = pack(args[4], "pinned-business.pluginpkg", "Publisher", {}, fields);
        const auto wrongPublisherFile = pack(args[4], "different-publisher.pluginpkg", "Other publisher", {}, fields);
        Catalog migration(dir.filePath("business source migration"));
        const auto legacy = require(Catalog::preview(legacyFile));
        const auto candidate = require(Catalog::preview(candidateFile));
        const auto wrongPublisher = require(Catalog::preview(wrongPublisherFile));
        require(migration.install(legacyFile, legacy.packageHash));
        expect(!migration.install(candidateFile, candidate.packageHash, legacy.moduleId, legacy.packageHash, origin).hasValue(),
               "local business update needs proof of the earlier published package");
        expect(!migration.install(candidateFile, candidate.packageHash, legacy.moduleId, legacy.packageHash, origin,
                                  candidate.packageHash).hasValue(), "proof must match the installed archive");
        expect(!migration.install(wrongPublisherFile, wrongPublisher.packageHash, legacy.moduleId, legacy.packageHash,
                                  origin, legacy.packageHash).hasValue(), "the candidate cannot change the publisher when acquiring a source");
        const auto updated = require(migration.install(candidateFile, candidate.packageHash, legacy.moduleId, legacy.packageHash,
                                                       origin, legacy.packageHash));
        expect(updated.updateSource == origin && updated.downloadedFrom == origin, "the checked source becomes authoritative");
    }
    {
        const QJsonObject files{{"localizations", QJsonObject{{"en", "l10n.en.json"}, {"fr", "l10n.fr.json"}}}};
        write(dir.filePath("l10n.en.json"), R"({"greeting":"Hello %1","fallback":"Default only"})");
        write(dir.filePath("l10n.fr.json"), R"({"greeting":"Bonjour %1"})");
        const auto first = pack(args[3], "localized.pluginpkg", "Test", {}, files);
        const auto preview = require(Catalog::preview(first));
        expect(preview.localizationHash.size() == 64 && preview.resourcePath.isEmpty(),
               "native preflight verifies localization data without exposing installed paths");
        const auto localizedRoot = dir.filePath("localized catalog");
        Catalog localized(localizedRoot);
        const auto installed = require(localized.install(first, preview.packageHash));
        const auto record = require(Catalog(localizedRoot).installed()).first();
        const auto data = require(localized.localizations(record));
        expect(record.resourcePath == installed.resourcePath && record.localizationHash == installed.localizationHash &&
            data.value("en").toObject().value("fallback") == "Default only" &&
            data.value("fr").toObject().value("greeting") == "Bonjour %1", "reopen the plugin-owned locale dictionaries");

        write(dir.filePath("l10n.fr.json"), R"({"greeting":"Bonjour"})");
        const auto mismatch = pack(args[3], "localized-mismatch.pluginpkg", "Test", {}, files);
        expect(!Catalog::preview(mismatch).hasValue(), "owned translations preserve format arguments");
        write(dir.filePath("l10n.fr.json"), R"({"unexpected":"Bonjour %1"})");
        const auto unknown = pack(args[3], "localized-unknown.pluginpkg", "Test", {}, files);
        expect(!Catalog::preview(unknown).hasValue(), "owned translations cannot define messages absent from their English resources");

        write(dir.filePath("l10n.fr.json"), R"({"greeting":"Bienvenue %1"})");
        const auto conflict = pack(args[3], "localized-conflict.pluginpkg", "Test", {}, files);
        const auto changed = require(Catalog::preview(conflict));
        expect(changed.sha256 == installed.sha256 && changed.localizationHash != installed.localizationHash &&
               !localized.install(conflict, changed.packageHash).hasValue(), "localization data belongs to release identity");

        write(installed.resourcePath, R"({"en":{"greeting":"tampered"}})");
        expect(!localized.localizations(record).hasValue(), "tampered native localization bytes are rejected");
        const auto next = pack(args[4], "localized-newer.pluginpkg", "Test", {}, files);
        const auto upgraded = require(localized.install(next, require(Catalog::preview(next)).packageHash));
        expect(upgraded.localizationHash == changed.localizationHash && !QFileInfo::exists(installed.resourcePath),
               "replacing a plugin retires its previous localization data");
        expect(require(localized.localizations(upgraded)).value("fr").toObject().value("greeting") == "Bienvenue %1",
               "the replacement owns the new translations");
        require(localized.remove(upgraded.moduleId, upgraded.packageHash));
        expect(!QFileInfo::exists(upgraded.resourcePath), "uninstall reclaims unreferenced plugin localization data");
    }
    const auto first = pack(args[3], "first.pluginpkg", "Test");
    const auto readmeFile = dir.filePath("notes.md");
    const auto markdown = QStringLiteral("# 使用说明\n\n- Open the **Notebook** panel.\n");
    write(readmeFile, markdown.toUtf8());
    const auto changesFile = dir.filePath("release-notes.md");
    const auto changes = QStringLiteral("## 1.1.0\n\n- Added **notes**.\n");
    write(changesFile, changes.toUtf8());
    const QJsonObject resources{{"categories", QJsonArray{"Notes", " Workbench ", "notes"}},
        {"homepage", "https://example.org"}, {"repository", QJsonObject{{"url", "https://example.org/source"}}},
        {"bugs", QJsonObject{{"url", "https://example.org/issues"}}}, {"license", "MIT OR Apache-2.0"}};
    const auto newer = pack(args[4], "newer.pluginpkg", "Test", readmeFile, resources, changesFile);
    const auto documentedFirst = pack(args[3], "documented.pluginpkg", "Test", readmeFile);
    const auto conflicting = pack(args[3], "conflict.pluginpkg", "Changed publisher");
    const auto preview = require(Catalog::preview(first));
    const auto update = require(Catalog::preview(newer));
    expect(preview.readme.isEmpty() && update.readme == markdown, "preview optional package README");
    expect(preview.changelog.isEmpty() && update.changelog == changes, "preview optional release notes");
    expect(preview.categories.isEmpty() && preview.license.isEmpty() &&
        update.categories.join('|') == "Notes|Workbench" && update.repository == "https://example.org/source" &&
        update.issues == "https://example.org/issues" && update.homepage == "https://example.org" &&
        update.license == "MIT OR Apache-2.0", "preview optional package resources");
    for (const auto& fields : {QJsonObject{{"homepage", "file:///local/path"}},
                               QJsonObject{{"bugs", "https://user:pass@example.org/"}},
                               QJsonObject{{"repository", QJsonObject{{"type", "git"}}}},
                               QJsonObject{{"categories", QJsonArray{"Notes", 1}}},
                               QJsonObject{{"license", "javascript:alert(1)"}}}) {
        const auto invalid = pack(args[3], "bad-resource.pluginpkg", "Test", {}, fields);
        expect(!Catalog::preview(invalid).hasValue(), "reject invalid resource declaration");
    }
    expect(preview.kind == "business" && preview.version == "1.0.0" && preview.name == "Notebook" &&
        preview.manifestPath.isEmpty() && preview.defaultConfig.contains("Example") && !QFileInfo::exists(root), "preview");
    expect(preview.packageBytes == QFileInfo(first).size() && !preview.installedAt.isValid(),
           "preview reports exact archive bytes and no local installation time");
    Catalog defaultCatalog(dir.filePath("default catalog"));
    require(defaultCatalog.installDefault(first, preview.packageHash));
    require(defaultCatalog.installDefault(newer, update.packageHash));
    const auto seeded = require(defaultCatalog.installed());
    expect(seeded.size() == 1 && seeded.front().packageHash == preview.packageHash,
           "new defaults preserve a user's installed version");
    require(defaultCatalog.remove(preview.moduleId, preview.packageHash));
    require(defaultCatalog.installDefault(first, preview.packageHash));
    expect(require(defaultCatalog.installed()).isEmpty(), "an uninstalled default stays uninstalled");
    expect(!catalog.install(newer, preview.packageHash).hasValue(), "confirmation binds exact archive bytes");
    expect(!catalog.install(first, preview.packageHash, "other.module").hasValue(), "repair binds module ID");
    const auto active = require(catalog.install(first, preview.packageHash));
    expect(QFileInfo::exists(active.manifestPath), "content-addressed installation");
    const auto installed = require(Catalog(root).installed());
    expect(installed.size() == 1 && installed.first().packageBytes == preview.packageBytes &&
           active.installedAt.isValid() && active.installedAt.timeSpec() == Qt::UTC &&
           installed.first().installedAt == active.installedAt, "persist and reopen local installation facts");

    const auto indexPath = QDir(root).filePath("extensions.json");
    auto index = QJsonDocument::fromJson(read(indexPath)).object();
    auto record = index.value("extensions").toArray().first().toObject();
    for (const auto plugin : {"HOST.CONFIGURATION", "host.test"}) {
        auto reserved = record;
        reserved.insert("pluginId", plugin);
        index.insert("extensions", QJsonArray{reserved});
        write(indexPath, QJsonDocument(index).toJson());
        const auto rejected = catalog.installed();
        expect(!rejected.hasValue() && rejected.error().message == "Invalid extension identity in the catalog.",
               "catalog cannot claim an always-reserved identity");
    }
    const auto knownTime = QDateTime::fromString(QStringLiteral("2001-12-02T03:04:05.678Z"), Qt::ISODateWithMs);
    record.insert("installedAt", knownTime.toString(Qt::ISODateWithMs));
    index.insert("extensions", QJsonArray{record});
    write(indexPath, QJsonDocument(index).toJson());
    const auto repeated = require(catalog.install(first, preview.packageHash));
    expect(repeated.installedAt == knownTime && require(Catalog(root).installed()).size() == 1,
           "exact same archive preserves its known time");

    // 缺少或损坏本地回执不会改变发行身份，也不能授权组合操作。
    const auto manual = require(catalog.origins()).records.value(preview.moduleId);
    expect(manual.packageHash == preview.packageHash && manual.batch.isEmpty(), "individual install stays independent");
    record.insert("installation", QJsonObject{{"hash", "stale"}, {"manual", true}});
    index.insert("extensions", QJsonArray{record});
    write(indexPath, QJsonDocument(index).toJson());
    expect(require(catalog.origins()).records.isEmpty() && require(catalog.installed()).size() == 1,
           "unverified origin cannot authorize changes or hide a valid release");
    record.remove("installation");
    record.remove("installedAt");
    record.remove("packageBytes");
    index.insert("extensions", QJsonArray{record});
    write(indexPath, QJsonDocument(index).toJson());
    const auto legacy = require(Catalog(root).installed()).first();
    expect(legacy.packageBytes == -1 && !legacy.installedAt.isValid() && require(catalog.origins()).records.isEmpty(),
           "legacy local installation facts stay unknown");
    const auto conflict = require(Catalog::preview(conflicting));
    expect(!catalog.install(conflicting, conflict.packageHash).hasValue(), "immutable release content");
    const auto addedReadme = require(Catalog::preview(documentedFirst));
    expect(!catalog.install(documentedFirst, addedReadme.packageHash).hasValue(), "README is part of published release");
    const auto changelogOnly = pack(args[3], "changelog.pluginpkg", "Test", {}, {}, changesFile);
    const auto notesOnly = require(Catalog::preview(changelogOnly));
    expect(notesOnly.readme.isEmpty() && notesOnly.changelog == changes &&
           !catalog.install(changelogOnly, notesOnly.packageHash).hasValue(), "standalone changelog changes release identity");
    const auto reclassified = pack(args[3], "resources.pluginpkg", "Test", {}, resources);
    const auto resourceHash = require(Catalog::preview(reclassified)).packageHash;
    expect(!catalog.install(reclassified, resourceHash).hasValue(),
           "resource declarations are part of release identity");

    // Simulate the record an earlier reader wrote for this exact resource-bearing archive.
    // All the old descriptor fields and its release fingerprint are identical to the first fixture.
    const auto earlierRoot = dir.filePath("older catalog");
    expect(dir.mkdir("older catalog"), "create isolated older catalog");
    auto earlierRecord = record;
    earlierRecord.insert("installedAt", knownTime.toString(Qt::ISODateWithMs));
    auto earlierIndex = index;
    const auto earlierFile = QDir(earlierRoot).filePath("extensions.json");
    Catalog earlier(earlierRoot);
    earlierIndex.insert("extensions", QJsonArray{});
    write(earlierFile, QJsonDocument(earlierIndex).toJson());
    expect(!earlier.install(reclassified, resourceHash).hasValue(), "historical fingerprint alone cannot migrate");
    earlierRecord.insert("packageHash", conflict.packageHash);
    earlierIndex.insert("extensions", QJsonArray{earlierRecord});
    write(earlierFile, QJsonDocument(earlierIndex).toJson());
    expect(!earlier.install(conflicting, conflict.packageHash).hasValue(), "archive hash cannot override old descriptor fields");
    earlierRecord.insert("packageHash", resourceHash);
    earlierIndex.insert("extensions", QJsonArray{earlierRecord});
    write(earlierFile, QJsonDocument(earlierIndex).toJson());
    expect(require(earlier.installed()).first().categories.isEmpty(), "legacy reader omitted resources");
    const auto migrated = require(earlier.install(reclassified, resourceHash));
    const auto migratedRecord = require(Catalog(earlierRoot).installed()).first();
    expect(migrated.installedAt == knownTime && migratedRecord.installedAt == knownTime &&
        migratedRecord.categories.join('|') == "Notes|Workbench" && migratedRecord.repository == update.repository,
        "reinstall exact original archive migrates its ignored metadata and preserves installation time");
    expect(!earlier.install(first, preview.packageHash).hasValue(), "upgraded fingerprint rejects stripped metadata");

    // A mounted workspace may continue to own the previous version's read-only module handles.
    QFile pinned(active.manifestPath);
    expect(pinned.open(QIODevice::ReadOnly), "pin the old artifact");
    const auto upgraded = require(catalog.install(newer, update.packageHash));
    expect(upgraded.version == "1.1.0" && require(catalog.installed()).first().sha256 == update.sha256, "select update");
    const auto reopened = require(Catalog(root).installed()).first();
    expect(reopened.changelog == changes, "read installed changelog after reopening catalog");
    expect(reopened.categories.join('|') == "Notes|Workbench" && reopened.homepage == update.homepage &&
        reopened.repository == update.repository && reopened.issues == update.issues && reopened.license == update.license,
        "reopen installed resources offline");
    expect(reopened.readme == markdown && reopened.packageBytes == QFileInfo(newer).size() &&
           upgraded.installedAt.isValid() && reopened.installedAt == upgraded.installedAt,
           "reopen installed README and local installation facts offline");
    expect(QFileInfo::exists(active.manifestPath), "preserve in-use artifact");
    const auto staleRemoval = catalog.remove(active.moduleId, active.packageHash);
    expect(!staleRemoval.hasValue() && staleRemoval.error().code == plugin_runtime::ErrorCode::ConfigConflict,
           "reject stale uninstall as a conflict");
    pinned.close();
    require(Catalog(root).installed());
    expect(QFileInfo::exists(active.manifestPath), "read-only snapshot leaves retired files intact");
    require(catalog.collectRetired());
    expect(!QFileInfo::exists(active.manifestPath), "reclaim unpinned old bytes");
    const auto reselected = require(catalog.install(first, preview.packageHash, upgraded.moduleId));
    const auto selected = require(Catalog(root).installed()).first();
    expect(selected.version == preview.version && selected.packageBytes == preview.packageBytes &&
           reselected.installedAt.isValid() && selected.installedAt == reselected.installedAt,
           "reselect a previous release from its original archive");
    expect(QFileInfo::exists(reselected.manifestPath) && !QFileInfo::exists(upgraded.manifestPath),
           "version selection reinstalls the retained release from its original archive");
    require(catalog.remove(reselected.moduleId, reselected.packageHash));
    expect(require(catalog.installed()).isEmpty() && !QFileInfo::exists(reselected.manifestPath), "uninstall");
    require(catalog.remove(reselected.moduleId, reselected.packageHash));
    expect(!catalog.install(conflicting, conflict.packageHash).hasValue(), "release identity survives uninstall");
    const auto restored = require(catalog.install(first, preview.packageHash));
    expect(QFileInfo::exists(restored.manifestPath), "reinstall");

    // Unrecognized package contents never reach the artifact store.
    const auto invalid = dir.filePath("invalid.pluginpkg");
    const auto dllName = QFileInfo(args[3]).fileName();
    expect(QFile::copy(args[3], dir.filePath(dllName)), "stage fabricated fixture");
    expect(QFile::copy(QFileInfo(args[3]).dir().filePath("module.json"), dir.filePath("module.json")), "stage manifest");
    write(dir.filePath("extra.txt"), "unexpected");
    run(args[1], {"-E", "tar", "cf", invalid, "--format=zip", "--", "module.json", "package.json", dllName,
                  "extra.txt"}, dir.path());
    expect(!Catalog::preview(invalid).hasValue(), "reject unexpected member");
    const auto malformedDocument = [&](const QString& filename, const QByteArray& contents) {
        write(dir.filePath(filename), contents);
        run(args[1], {"-E", "tar", "cf", invalid, "--format=zip", "--", "module.json", "package.json", dllName,
                      filename}, dir.path());
        return !Catalog::preview(invalid).hasValue();
    };
    for (const auto& name : {QStringLiteral("README.md"), QStringLiteral("CHANGELOG.md")}) {
        expect(malformedDocument(name, QByteArray::fromHex("61c0af")), "reject non-UTF-8 package Markdown");
        expect(malformedDocument(name, QByteArray(256 * 1024 + 1, 'a')), "bound decompressed Markdown");
    }
    write(dir.filePath(dllName), "not the declared module");
    run(args[1], {"-E", "tar", "cf", invalid, "--format=zip", "--", "module.json", "package.json", dllName}, dir.path());
    expect(!Catalog::preview(invalid).hasValue(), "verify module DLL");
    write(invalid, read(first).left(32));
    expect(!Catalog::preview(invalid).hasValue(), "reject truncated ZIP");

    // Removing a workspace-independent catalog record still works when the DLL has gone missing.
    expect(QFile::remove(restored.manifestPath), "simulate missing module");
    expect(require(catalog.installed()).first().moduleId == restored.moduleId, "keep missing artifact visible");
    auto repaired = require(catalog.install(first, preview.packageHash, preview.moduleId));
    expect(QFileInfo::exists(repaired.manifestPath), "restore a damaged installation from its reviewed package");
    expect(QFile::remove(repaired.manifestPath), "remove repaired manifest for uninstall check");
    require(catalog.remove(restored.moduleId, restored.packageHash));
    expect(require(catalog.installed()).isEmpty(), "remove missing artifact");
}
}
/** @brief 装入测试消息目录，向 CTest 报告首个失败。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    app.setProperty(plugin_runtime::detail::messageSourcesProperty, QJsonObject{{"org.pluginruntime.workspace.extensions",
        plugin_runtime::detail::messageDefaults(plugin_runtime::detail::MessageCatalog::Workspace)}});
    try { test(app.arguments()); }
    catch (const std::exception& error) { qCritical() << error.what(); return 1; }
    return 0;
}
