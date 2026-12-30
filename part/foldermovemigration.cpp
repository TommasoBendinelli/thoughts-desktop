// SPDX-License-Identifier: GPL-2.0-or-later
#include "foldermovemigration.h"

#include "projectconfiguration.h"
#include "sourceowner.h"
#include "thoughtsplatform.h"

#include "../tools/publisher/pyerror.h"
#include "../tools/publisher/sourceinventory.h"
#include "../tools/publisher/statelock.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QUuid>

#include <memory>
#include <optional>

namespace Thoughts
{
namespace
{
const QString ManifestName = QStringLiteral("thoughts-project.json");
// In source-publication.json: what the publisher still has to do (SourcePublisher::settleFolderMoves).
const QString LeftoversKey = QStringLiteral("folder_move_leftovers");

QString sha256Hex(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

std::optional<QByteArray> readFile(const QString &path)
{
    QFile file(path);
    if (QFileInfo(path).isSymLink() || !file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    return file.readAll();
}

QString fileSha256(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? QString::fromLatin1(hash.result().toHex()) : QString();
}

bool writeFile(const QString &path, const QByteArray &bytes)
{
    return QDir().mkpath(QFileInfo(path).absolutePath()) && Platform::replaceFileContents(path, bytes);
}

bool moveFile(const QString &from, const QString &to)
{
    return QDir().mkpath(QFileInfo(to).absolutePath()) && Platform::withRetries([&] {
        return QFile::rename(from, to);
    });
}

bool exists(const QString &path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

QString now()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

// The old folder in both spellings.
QStringList spellings(const FolderMove &move)
{
    const QString project = move.oldFolder.left(move.oldFolder.lastIndexOf(QLatin1Char('/')) + 1);
    return {project + SourceOwner::DefaultSegment, project + SourceOwner::LegacyDefaultSegment};
}

QString manifestPath(const FolderMove &move)
{
    return SourceOwner::projectManifest(SourceOwner::projectHash(move.projectId));
}

QJsonObject toJson(const FolderMove &move)
{
    return {{QStringLiteral("migration_id"), move.migrationId}, {QStringLiteral("project_id"), move.projectId}, {QStringLiteral("folder_id"), move.folderId},
            {QStringLiteral("old"), move.oldFolder}, {QStringLiteral("new"), move.newFolder.isEmpty() ? QJsonValue() : QJsonValue(move.newFolder)}};
}

QList<FolderMove> movesOf(const QJsonArray &values)
{
    QList<FolderMove> result;
    for (const QJsonValue &value : values) {
        const QJsonObject entry = value.toObject();
        const FolderMove move{entry.value(QStringLiteral("migration_id")).toString(), entry.value(QStringLiteral("project_id")).toString(),
                              entry.value(QStringLiteral("folder_id")).toString(), entry.value(QStringLiteral("old")).toString(), entry.value(QStringLiteral("new")).toString()};
        const bool named = entry.value(QStringLiteral("new")).isNull() || SourceFolderNames::isFolderSegment(move.newFolder);
        if (SourceOwner::isDefaultFolder(move.oldFolder) && named
            && move.oldFolder.mid(SourceOwner::ProjectsPrefix.size(), SourceOwner::HashLength) == SourceOwner::projectHash(move.projectId)) {
            result.append(move);
        }
    }
    return result;
}

// One move per folder: of two entries the one that has a folder.
QList<FolderMove> onePerFolder(const QList<FolderMove> &moves)
{
    QList<FolderMove> result;
    for (const FolderMove &move : moves) {
        const auto same = std::find_if(result.begin(), result.end(), [&move](const FolderMove &other) {
            return other.oldFolder == move.oldFolder;
        });
        if (same == result.end()) {
            result.append(move);
        } else if (!move.newFolder.isEmpty()) {
            *same = move;
        }
    }
    return result;
}

bool sameEntry(const FolderMove &a, const FolderMove &b)
{
    return a.migrationId == b.migrationId && a.oldFolder == b.oldFolder;
}

// Files of the old folder the server did not move either: rebuilt ones, and the older copies in pdf/.
bool leftBehind(const QString &relative, bool tracked)
{
    return relative == ManifestName || relative.startsWith(QLatin1String("build/")) || QFileInfo(relative).fileName() == QLatin1String(".DS_Store")
        || (!tracked && relative.startsWith(QLatin1String("pdf/")));
}

// The folder and its subfolders, never through a link: Qt follows a Windows junction.
QStringList foldersIn(const QString &folder)
{
    if (!QFileInfo(folder).isDir() || Platform::isDirectoryLink(QFileInfo(folder))) {
        return {};
    }
    QStringList folders{folder};
    for (const QString &name : QDir(folder).entryList(QDir::Dirs | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        folders.append(foldersIn(folder + QLatin1Char('/') + name));
    }
    return folders;
}

// The old folder's files, relative to it.
QStringList filesIn(const QString &folder)
{
    QStringList files;
    for (const QString &directory : foldersIn(folder)) {
        for (const QString &name : QDir(directory).entryList(QDir::Files | QDir::Hidden | QDir::System)) {
            files.append(QString(directory + QLatin1Char('/') + name).mid(folder.size() + 1));
        }
    }
    files.sort();
    return files;
}

bool removeLink(const QString &link)
{
    return QFile::remove(link) || QDir().rmdir(link);
}

struct Database {
    QString connection = QStringLiteral("folder-move-migration-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QSqlDatabase db;
    explicit Database(const QString &path)
    {
        db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=10000"));
        db.open();
    }
    ~Database()
    {
        db.close();
        db = {};
        QSqlDatabase::removeDatabase(connection);
    }
};

// Every row about one of paths, in every table with a path column (desktop-sync.sqlite).
QString dropRows(const QString &file, const QStringList &paths)
{
    if (paths.isEmpty() || !QFileInfo(file).isFile()) {
        return {};
    }
    Database database(file);
    QSqlQuery tables(database.db);
    QStringList names;
    if (!database.db.transaction() || !tables.exec(QStringLiteral("SELECT m.name FROM sqlite_master m JOIN pragma_table_info(m.name) c ON c.name = 'path' WHERE m.type = 'table'"))) {
        return file + QStringLiteral(": ") + database.db.lastError().text();
    }
    while (tables.next()) {
        names.append(tables.value(0).toString());
    }
    tables.finish();
    for (const QString &name : std::as_const(names)) {
        QSqlQuery drop(database.db);
        drop.prepare(QStringLiteral("DELETE FROM \"%1\" WHERE path = ?").arg(name));
        for (const QString &path : paths) {
            drop.bindValue(0, path);
            if (!drop.exec()) {
                const QString error = drop.lastError().text();
                database.db.rollback();
                return file + QStringLiteral(": ") + error;
            }
        }
    }
    return database.db.commit() ? QString() : file + QStringLiteral(": ") + database.db.lastError().text();
}

// Two folders of the source inventory became one: one entry per folder and per path.
void joinInventory(const QString &path)
{
    const auto bytes = readFile(path);
    QJsonObject value = bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
    if (value.isEmpty()) {
        return;
    }
    QSet<QString> seen;
    const auto unique = [&seen](const QJsonArray &files) {
        QJsonArray result;
        for (const QJsonValue &file : files) {
            const QString name = file.toObject().value(QStringLiteral("path")).toString();
            if (!seen.contains(name)) {
                seen.insert(name);
                result.append(file);
            }
        }
        return result;
    };
    const QJsonObject before = value;
    if (value.contains(QStringLiteral("shared_files"))) {
        value.insert(QStringLiteral("shared_files"), unique(value.value(QStringLiteral("shared_files")).toArray()));
    }
    QList<QJsonObject> projects;
    for (const QJsonValue &raw : value.value(QStringLiteral("projects")).toArray()) {
        QJsonObject project = raw.toObject();
        const QJsonArray files = unique(project.value(QStringLiteral("files")).toArray());
        const auto same = std::find_if(projects.begin(), projects.end(), [&project](const QJsonObject &other) {
            return other.value(QStringLiteral("project")) == project.value(QStringLiteral("project"));
        });
        if (same == projects.end()) {
            project.insert(QStringLiteral("files"), files);
            projects.append(project);
            continue;
        }
        QJsonArray joined = same->value(QStringLiteral("files")).toArray();
        for (const QJsonValue &file : files) {
            joined.append(file);
        }
        same->insert(QStringLiteral("files"), joined);
    }
    QJsonArray list;
    for (const QJsonObject &project : std::as_const(projects)) {
        list.append(project);
    }
    value.insert(QStringLiteral("projects"), list);
    if (value != before) {
        writeFile(path, QJsonDocument(value).toJson());
    }
}

// Steps 2 to 4 of one run; `run` is the journal's record of it.
class Mover
{
public:
    Mover(const FolderMoveMigration::Paths &paths, const QList<FolderMove> &moves, QJsonObject &run)
        : m_paths(paths)
        , m_docs(paths.docsRoot)
        , m_state(paths.stateRoot)
        , m_moves(moves)
        , m_run(run)
        , m_publicationPath(m_state.filePath(QStringLiteral("source-publication.json")))
        , m_cataloguePath(m_docs.filePath(QStringLiteral(".thoughts/library-projects.json")))
    {
        const auto bytes = readFile(m_publicationPath);
        m_publication = bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
        m_bases = m_publication.value(QStringLiteral("bases")).toObject();
        // A file an editor saved at its old path after an earlier run: its base is in that run's copy.
        const auto earlier = readFile(QDir(run.value(QStringLiteral("previous_backup")).toString()).filePath(QStringLiteral("state/source-publication.json")));
        m_earlierBases = earlier ? QJsonDocument::fromJson(*earlier).object().value(QStringLiteral("bases")).toObject() : QJsonObject();
    }

    // Rule P's pairs: the configuration first, then the folder.
    SourceFolderRenames renames() const
    {
        SourceFolderRenames result;
        for (const QJsonValue &value : m_run.value(QStringLiteral("waiting")).toArray()) {
            result.append({QString(), value.toObject().value(QStringLiteral("old")).toString(), value.toObject().value(QStringLiteral("new")).toString()});
        }
        for (const FolderMove &move : m_moves) {
            for (const QString &folder : spellings(move)) {
                result.append({move.folderId, folder + QLatin1Char('/') + ManifestName, manifestPath(move)});
                if (!move.newFolder.isEmpty()) {
                    result.append({move.folderId, folder, move.newFolder});
                }
            }
        }
        return result;
    }

    // Step 1: everything this run changes.
    QStringList changedFiles() const
    {
        QStringList files = SourceFolderMigration::rewriteState(m_paths, renames(), true).files;
        files.append({m_publicationPath, m_cataloguePath, m_state.filePath(QStringLiteral("desktop-sync.sqlite")), m_state.filePath(SourceFolderMigration::MovesJournalName)});
        for (const FolderMove &move : m_moves) {
            files.append(m_docs.filePath(manifestPath(move)));
            for (const QString &folder : spellings(move)) {
                for (const QString &relative : filesIn(m_docs.filePath(folder))) {
                    files.append(m_docs.filePath(folder + QLatin1Char('/') + relative));
                    if (!move.newFolder.isEmpty()) {
                        files.append(m_docs.filePath(move.newFolder + QLatin1Char('/') + relative));
                    }
                }
            }
        }
        files.removeDuplicates();
        files.removeIf([](const QString &path) {
            return !exists(path);
        });
        return files;
    }

    QString backUp(const QString &directory) const
    {
        const QStringList files = changedFiles();
        qint64 size = 0;
        for (const QString &path : files) {
            size += QFileInfo(path).isSymLink() ? 0 : QFileInfo(path).size();
        }
        if (!QDir().mkpath(directory)) {
            return directory;
        }
        const qint64 available = QStorageInfo(directory).bytesAvailable();
        if (available >= 0 && available < size + (qint64(512) << 20)) {
            return QStringLiteral("%1 MB are needed for a copy of the files that change, and only %2 MB are free.").arg((size >> 20) + 513).arg(available >> 20);
        }
        const QList<QPair<QString, QString>> roots{{m_paths.docsRoot, QStringLiteral("library")}, {m_paths.stateRoot, QStringLiteral("state")}, {m_paths.thoughtsDataRoot, QStringLiteral("data")}};
        QJsonObject places;
        for (const QString &path : files) {
            QString name;
            for (const auto &[root, label] : roots) {
                if (name.isEmpty() && !root.isEmpty() && path.startsWith(root + QLatin1Char('/'))) {
                    name = label + QLatin1Char('/') + QDir(root).relativeFilePath(path);
                }
            }
            if (name.isEmpty()) {
                return path;
            }
            const QString copy = QDir(directory).filePath(name);
            if (!QDir().mkpath(QFileInfo(copy).absolutePath())) {
                return copy;
            }
            if (path.endsWith(QLatin1String(".sqlite"))) {
                Database database(path);
                QSqlQuery query(database.db);
                query.prepare(QStringLiteral("VACUUM INTO ?"));
                query.addBindValue(copy);
                if (!query.exec()) {
                    return path + QStringLiteral(": ") + query.lastError().text();
                }
            } else if (QFileInfo(path).isSymLink() ? !QFile::link(QFileInfo(path).symLinkTarget(), copy) : !QFile::copy(path, copy)) {
                return path;
            }
            places.insert(name, path);
        }
        const QByteArray note = "The files Thoughts changed when it followed the server's move of this Library's folders, as they were before.\n"
                                "paths.json names the place each one had. To go back, quit Thoughts and copy them there.\n";
        if (!writeFile(QDir(directory).filePath(QStringLiteral("README.txt")), note)
            || !writeFile(QDir(directory).filePath(QStringLiteral("paths.json")), QJsonDocument(places).toJson())) {
            return directory;
        }
        return {};
    }

    // Step 2. `saveRun` stores the run in the journal: each decision that a second look could no
    // longer make is recorded before it is carried out.
    QString moveFiles(const std::function<bool()> &saveRun)
    {
        for (const FolderMove &move : m_moves) {
            for (const QString &folder : spellings(move)) {
                for (const QString &relative : filesIn(m_docs.filePath(folder))) {
                    const QString old = folder + QLatin1Char('/') + relative;
                    const QJsonObject base = baseOf(old);
                    if (leftBehind(relative, !base.isEmpty())) {
                        continue;
                    }
                    const QString oldFile = m_docs.filePath(old);
                    const QString oldSha = fileSha256(oldFile);
                    if (unreadable(oldFile, oldSha)) {
                        return oldFile;
                    }
                    const bool unsent = isUnsent(base, oldSha);
                    if (!base.isEmpty() && !m_bases.contains(old)) {
                        QJsonObject earlier = m_run.value(QStringLiteral("earlier_bases")).toObject();
                        earlier.insert(old, base);
                        m_run.insert(QStringLiteral("earlier_bases"), earlier);
                    }
                    if (relative == QLatin1String(".ThoughtIgnore") && !unsent) {
                        record(QStringLiteral("dropped"), old); // the server moved it only if it says something of its own; then it arrives
                        if (!saveRun() || !Platform::removeFile(oldFile)) {
                            return oldFile;
                        }
                        continue;
                    }
                    if (move.newFolder.isEmpty()) {
                        if (const QString failed = keepWaiting(move, old, relative, saveRun); !failed.isEmpty()) {
                            return failed;
                        }
                        continue;
                    }
                    const QString path = spelled(move.newFolder + QLatin1Char('/') + relative);
                    const QString file = m_docs.filePath(path);
                    if (!exists(file)) {
                        // The other copy may have been deleted here: this one is the file now.
                        if (m_bases.contains(path)) {
                            record(QStringLiteral("dropped"), path);
                            if (!saveRun()) {
                                return oldFile;
                            }
                        }
                        if (!moveFile(oldFile, file)) {
                            return oldFile;
                        }
                        continue;
                    }
                    const QString sha = fileSha256(file);
                    if (unreadable(file, sha)) {
                        return file;
                    }
                    const QJsonObject otherBase = m_bases.value(path).toObject();
                    const bool otherUnsent = isUnsent(otherBase, sha);
                    // The configuration here is still version 5: ask by the old folder.
                    const bool source = !base.isEmpty() || Publisher::isAuthoredSourcePath(Py::Path(m_docs.filePath(folder)), relative);
                    const bool sameEdit = sha == oldSha && (base.value(QStringLiteral("sha256")) == otherBase.value(QStringLiteral("sha256")) || !source);
                    if (unsent && !otherUnsent && sha != oldSha) {
                        record(QStringLiteral("dropped"), path);
                        if (!saveRun() || !Platform::removeFile(file)) {
                            return file;
                        }
                        if (!moveFile(oldFile, file)) {
                            return oldFile;
                        }
                        continue;
                    }
                    if (unsent && otherUnsent && !sameEdit) {
                        if (!source) {
                            // Not a source, so the server has neither copy: both stay.
                            const QFileInfo info(file);
                            QString free;
                            for (int n = 2; free.isEmpty() || exists(free); ++n) {
                                free = QStringLiteral("%1/%2-%3%4").arg(info.path(), info.completeBaseName()).arg(n).arg(info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix());
                            }
                            if (!moveFile(oldFile, free)) {
                                return oldFile;
                            }
                            continue;
                        }
                        const QString copy = m_state.filePath(QStringLiteral("folder-moves/%1-%2").arg(sha256Hex(path.toUtf8()), oldSha.left(12)));
                        const auto bytes = readFile(oldFile);
                        if (!bytes || !writeFile(copy, *bytes)) {
                            return oldFile;
                        }
                        QJsonObject leftovers = m_run.value(LeftoversKey).toObject();
                        QJsonArray copies = leftovers.value(QStringLiteral("copies")).toArray();
                        const QJsonObject entry{{QStringLiteral("path"), path}, {QStringLiteral("base"), base.isEmpty() ? QJsonValue() : QJsonValue(base)}, {QStringLiteral("file"), copy}};
                        if (!copies.contains(entry)) {
                            copies.append(entry);
                        }
                        leftovers.insert(QStringLiteral("copies"), copies);
                        m_run.insert(LeftoversKey, leftovers);
                    }
                    record(QStringLiteral("dropped"), old);
                    if (!saveRun() || !Platform::removeFile(oldFile)) {
                        return oldFile;
                    }
                }
            }
        }
        return {};
    }

    // Step 3, first part: the version 6 configuration takes the version 5 one's place.
    QString replaceConfigurations(const std::function<bool()> &saveRun)
    {
        const auto bytes = readFile(m_cataloguePath);
        const QJsonObject generated = (bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject()).value(QStringLiteral("generated_manifests")).toObject();
        for (const FolderMove &move : m_moves) {
            const QString text = m_run.value(QStringLiteral("configurations")).toObject().value(move.projectId).toString();
            for (const QString &folder : spellings(move)) {
                const QString old = folder + QLatin1Char('/') + ManifestName;
                const auto content = readFile(m_docs.filePath(old));
                if (!content) {
                    continue;
                }
                const QJsonObject base = baseOf(old);
                if (!text.isEmpty() && generated.value(old).toString() != sha256Hex(*content) && isUnsent(base, sha256Hex(*content))) {
                    // Edited here: the publisher makes the change again on version 6.
                    const QString copy = m_state.filePath(QStringLiteral("folder-moves/%1-v5.json").arg(SourceOwner::projectHash(move.projectId)));
                    if (!writeFile(copy, *content)) {
                        return copy;
                    }
                    QJsonObject leftovers = m_run.value(LeftoversKey).toObject();
                    QJsonObject edited = leftovers.value(QStringLiteral("configurations")).toObject();
                    edited.insert(manifestPath(move), QJsonObject{{QStringLiteral("base"), base.isEmpty() ? QJsonValue() : QJsonValue(base)}, {QStringLiteral("file"), copy},
                                                                  {QStringLiteral("new"), move.newFolder}});
                    leftovers.insert(QStringLiteral("configurations"), edited);
                    m_run.insert(LeftoversKey, leftovers);
                    if (!saveRun()) {
                        return old;
                    }
                }
                if (!Platform::removeFile(m_docs.filePath(old))) {
                    return m_docs.filePath(old);
                }
            }
            const QString file = m_docs.filePath(manifestPath(move));
            const auto present = ProjectConfiguration::isManifestFile(file) ? readFile(file) : std::nullopt;
            const bool own = !present || generated.value(manifestPath(move)).toString() == sha256Hex(*present)
                || !isUnsent(m_bases.value(manifestPath(move)).toObject(), sha256Hex(*present));
            if (!text.isEmpty() && own && !writeFile(file, text.toUtf8())) {
                return file;
            }
            // All that is left was rebuilt from other files or is in the copy. Windows keeps a folder
            // that is the current one of a terminal: empty, or with such files only, it does no harm.
            for (const QString &folder : spellings(move)) {
                const QString directory = m_docs.filePath(folder);
                if (Platform::isDirectoryLink(QFileInfo(directory))) {
                    if (!removeLink(directory)) {
                        return directory;
                    }
                    continue;
                }
                for (const QString &inside : foldersIn(directory)) {
                    for (const QFileInfo &info : QDir(inside).entryInfoList(QDir::Dirs | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
                        if (Platform::isDirectoryLink(info)) {
                            removeLink(info.filePath());
                        }
                    }
                }
                QDir(directory).removeRecursively();
            }
        }
        return {};
    }

    // Step 4. The publication state changes in one write; a second run finds nothing left to change in it.
    QStringList rewrite(const std::function<bool()> &saveRun)
    {
        const QStringList dropped = m_run.value(QStringLiteral("dropped")).toVariant().toStringList();
        QStringList errors;
        if (!m_publication.isEmpty() && m_publication.value(QStringLiteral("folder_moves_run")) != m_run.value(QStringLiteral("id")) && !writePublication(dropped, saveRun)) {
            errors.append(m_publicationPath);
        }
        // Once only: rule P gives these paths new rows.
        if (!m_run.value(QStringLiteral("rows_dropped")).toBool()) {
            const QString error = dropRows(m_state.filePath(QStringLiteral("desktop-sync.sqlite")), dropped);
            m_run.insert(QStringLiteral("rows_dropped"), true);
            if (!error.isEmpty() || !saveRun()) {
                return {error.isEmpty() ? m_state.path() : error};
            }
        }
        const auto rewritten = SourceFolderMigration::rewriteState(m_paths, renames());
        errors.append(rewritten.errors);
        // The server knows a repeated publication by the text it had.
        if (const QJsonValue pending = m_run.value(QStringLiteral("pending_publication")); pending.isObject()) {
            const auto bytes = readFile(m_publicationPath);
            QJsonObject value = bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
            value.insert(QStringLiteral("pending_publication"), pending);
            if (!bytes || !writeFile(m_publicationPath, QJsonDocument(value).toJson())) {
                errors.append(m_publicationPath);
            }
        }
        if (!m_paths.thoughtsDataRoot.isEmpty()) {
            joinInventory(QDir(m_paths.thoughtsDataRoot).filePath(QStringLiteral("source-manifest.json")));
        }
        if (const QString error = writeCatalogue(); !error.isEmpty()) {
            errors.append(error);
        }
        return errors;
    }

private:
    QJsonObject baseOf(const QString &old) const
    {
        const QJsonObject base = m_bases.value(old).toObject();
        return base.isEmpty() ? m_earlierBases.value(old).toObject() : base;
    }
    static bool isUnsent(const QJsonObject &base, const QString &sha256)
    {
        return base.isEmpty() || base.value(QStringLiteral("deleted")).toBool() || base.value(QStringLiteral("sha256")).toString() != sha256;
    }
    // Another program keeps the file to itself (Windows): it must not count as edited.
    static bool unreadable(const QString &path, const QString &sha256)
    {
        return sha256.isEmpty() && !QFileInfo(path).isSymLink();
    }
    // The spelling of a synchronized file at this path: on a Mac's or Windows' disk A.md and a.md are one file.
    QString spelled(const QString &path) const
    {
        if (!m_bases.contains(path) && exists(m_docs.filePath(path))) {
            for (auto it = m_bases.constBegin(); it != m_bases.constEnd(); ++it) {
                if (it.key().compare(path, Qt::CaseInsensitive) == 0) {
                    return it.key();
                }
            }
        }
        return path;
    }
    void record(const QString &key, const QString &path)
    {
        QJsonArray values = m_run.value(key).toArray();
        if (!values.contains(path)) {
            values.append(path);
        }
        m_run.insert(key, values);
    }

    // A file made here in a Project that has no folder yet waits where LibraryProjectStore::placeWaitingFiles finds it.
    QString keepWaiting(const FolderMove &move, const QString &old, const QString &relative, const std::function<bool()> &saveRun)
    {
        const bool pdf = relative.endsWith(QLatin1String(".pdf"), Qt::CaseInsensitive) && !relative.contains(QLatin1Char('/'));
        const QString path = (pdf ? QStringLiteral(".thoughts/project-imports/") : QStringLiteral(".thoughts/project-notes/") + SourceOwner::projectHash(move.projectId) + QLatin1Char('/')) + relative;
        QJsonArray waiting = m_run.value(QStringLiteral("waiting")).toArray();
        const QJsonObject entry{{QStringLiteral("old"), old}, {QStringLiteral("new"), path}};
        if (!waiting.contains(entry)) {
            waiting.append(entry);
        }
        m_run.insert(QStringLiteral("waiting"), waiting);
        const QString file = m_docs.filePath(path);
        if (exists(file) || !saveRun() || !moveFile(m_docs.filePath(old), file)) {
            return m_docs.filePath(old);
        }
        return {};
    }

    bool writePublication(const QStringList &dropped, const std::function<bool()> &saveRun)
    {
        QJsonObject value = m_publication;
        const SourceFolderRenames pairs = renames();
        // A publication without its answer is sent again as it is, unless the server would refuse it for
        // good (a version 5 configuration, a deletion) or it names a copy that is gone. Its changes are
        // still in the files, so the next publication finds them.
        bool refused = false;
        for (const QJsonValue &raw : value.value(QStringLiteral("pending_publication")).toObject().value(QStringLiteral("mutations")).toArray()) {
            const QString path = raw.toObject().value(QStringLiteral("path")).toString();
            refused = refused || dropped.contains(path)
                || (SourceFolderNames::mentionsOld(path, pairs) && (path.endsWith(QLatin1Char('/') + ManifestName) || raw.toObject().value(QStringLiteral("action")) == QLatin1String("delete")));
        }
        if (refused) {
            value.remove(QStringLiteral("pending_frozen_activations"));
        } else if (value.contains(QStringLiteral("pending_publication"))) {
            m_run.insert(QStringLiteral("pending_publication"), value.value(QStringLiteral("pending_publication")));
            if (!saveRun()) {
                return false;
            }
        }
        value.remove(QStringLiteral("pending_publication")); // back at the end of rewrite()
        // The configuration's base is version 5; the server's version 6 text is on disk.
        QStringList gone = dropped;
        for (const FolderMove &move : m_moves) {
            for (const QString &folder : spellings(move)) {
                gone.append(folder + QLatin1Char('/') + ManifestName);
                if (move.newFolder.isEmpty()) {
                    for (const QString &path : m_bases.keys()) {
                        if (path.startsWith(folder + QLatin1Char('/'))) {
                            gone.append(path);
                        }
                    }
                }
            }
        }
        QJsonObject leftovers = value.value(LeftoversKey).toObject();
        QJsonObject deletions = leftovers.value(QStringLiteral("deletions")).toObject();
        QJsonObject bases = value.value(QStringLiteral("bases")).toObject();
        const QJsonObject earlier = m_run.value(QStringLiteral("earlier_bases")).toObject();
        for (auto it = earlier.constBegin(); it != earlier.constEnd(); ++it) {
            const QString path = SourceFolderNames::rewrite(it.key(), pairs);
            if (!bases.contains(path) || gone.contains(path)) {
                bases.insert(it.key(), it.value());
            }
        }
        value.insert(QStringLiteral("bases"), bases);
        for (auto it = bases.constBegin(); it != bases.constEnd(); ++it) {
            if (gone.contains(it.key()) || it.value().toObject().value(QStringLiteral("deleted")).toBool() || !SourceFolderNames::mentionsOld(it.key(), pairs)) {
                continue;
            }
            const QString path = SourceFolderNames::rewrite(it.key(), pairs);
            if (!exists(m_docs.filePath(path))) {
                deletions.insert(path, it.value());
            }
        }
        // Everything recorded per path (bases, receipts, conflicts, ...).
        for (const QString &key : value.keys()) {
            if (QJsonObject entries = value.value(key).toObject(); !entries.isEmpty()) {
                for (const QString &path : std::as_const(gone)) {
                    entries.remove(path);
                }
                value.insert(key, entries);
            }
        }
        value = SourceFolderNames::rewriteJson(value, pairs);
        const QJsonObject added = m_run.value(LeftoversKey).toObject();
        QJsonArray copies = leftovers.value(QStringLiteral("copies")).toArray();
        for (const QJsonValue &copy : added.value(QStringLiteral("copies")).toArray()) {
            copies.append(copy);
        }
        QJsonObject configurations = leftovers.value(QStringLiteral("configurations")).toObject();
        const QJsonObject edited = added.value(QStringLiteral("configurations")).toObject();
        for (auto it = edited.constBegin(); it != edited.constEnd(); ++it) {
            configurations.insert(it.key(), it.value());
        }
        if (!copies.isEmpty() || !configurations.isEmpty() || !deletions.isEmpty()) {
            value.insert(LeftoversKey, QJsonObject{{QStringLiteral("copies"), copies}, {QStringLiteral("configurations"), configurations}, {QStringLiteral("deletions"), deletions}});
        }
        value.insert(QStringLiteral("folder_moves_run"), m_run.value(QStringLiteral("id")));
        return writeFile(m_publicationPath, QJsonDocument(value).toJson());
    }

    // The catalogue shows the version 6 configurations until the next answer, with the queued changes made again.
    QString writeCatalogue()
    {
        const auto bytes = readFile(m_cataloguePath);
        QJsonObject catalogue = bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
        if (catalogue.isEmpty()) {
            return {};
        }
        QJsonArray projects = catalogue.value(QStringLiteral("projects")).toArray();
        QJsonObject generated = catalogue.value(QStringLiteral("generated_manifests")).toObject();
        for (const FolderMove &move : m_moves) {
            const QString text = m_run.value(QStringLiteral("configurations")).toObject().value(move.projectId).toString();
            if (text.isEmpty()) {
                continue;
            }
            for (qsizetype i = 0; i < projects.size(); ++i) {
                QJsonObject project = projects.at(i).toObject();
                if (project.value(QStringLiteral("id")) == move.projectId) {
                    project.insert(QStringLiteral("project_configuration"), QJsonDocument::fromJson(text.toUtf8()).object());
                    project.remove(QStringLiteral("source_manifests"));
                    projects[i] = project;
                }
            }
            const QString file = m_docs.filePath(manifestPath(move));
            const auto present = readFile(file);
            if (!present || *present != text.toUtf8()) {
                continue; // edited since, or by an earlier pass over the changes below
            }
            for (const QJsonValue &value : catalogue.value(QStringLiteral("pending")).toArray()) {
                const QJsonObject operation = value.toObject();
                if (operation.value(QStringLiteral("project_id")) == move.projectId) {
                    // One that no longer applies is the server's to refuse.
                    ProjectConfiguration::change(m_paths.docsRoot, {{QStringLiteral("id"), move.projectId}}, operation.value(QStringLiteral("action")).toString(), operation);
                }
            }
            generated.insert(manifestPath(move), fileSha256(file));
        }
        catalogue.insert(QStringLiteral("projects"), projects);
        catalogue.insert(QStringLiteral("generated_manifests"), generated);
        return writeFile(m_cataloguePath, QJsonDocument(catalogue).toJson()) ? QString() : m_cataloguePath;
    }

    const FolderMoveMigration::Paths &m_paths;
    const QDir m_docs;
    const QDir m_state;
    const QList<FolderMove> &m_moves;
    QJsonObject &m_run;
    const QString m_publicationPath;
    const QString m_cataloguePath;
    QJsonObject m_publication;
    QJsonObject m_bases;
    QJsonObject m_earlierBases;
};
}

FolderMoveMigration::FolderMoveMigration(Paths paths)
    : m_paths(std::move(paths))
{
    // One spelling per file, also of a root written with backslashes on Windows.
    for (QString *root : {&m_paths.docsRoot, &m_paths.stateRoot, &m_paths.applicationDataRoot, &m_paths.thoughtsDataRoot}) {
        *root = QDir::cleanPath(*root);
    }
}

QList<FolderMove> FolderMoveMigration::movesFrom(const QJsonObject &librarySnapshot)
{
    QList<FolderMove> moves = movesOf(librarySnapshot.value(QStringLiteral("default_folder_moves")).toArray());
    moves.removeIf([](const FolderMove &move) {
        return move.migrationId.isEmpty();
    });
    return moves;
}

QString FolderMoveMigration::journalPath() const
{
    return QDir(m_paths.stateRoot).filePath(SourceFolderMigration::MovesJournalName);
}

QJsonObject FolderMoveMigration::journal() const
{
    const auto bytes = readFile(journalPath());
    return bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
}

bool FolderMoveMigration::writeJournal(const QJsonObject &value) const
{
    return writeFile(journalPath(), QJsonDocument(value).toJson());
}

bool FolderMoveMigration::interrupted() const
{
    return journal().contains(QStringLiteral("run"));
}

bool FolderMoveMigration::followed() const
{
    return !journal().value(QStringLiteral("applied")).toArray().isEmpty();
}

bool FolderMoveMigration::undone() const
{
    return journal().value(QStringLiteral("undone")).toBool();
}

bool FolderMoveMigration::movedElsewhere() const
{
    return undone() && journal().value(QStringLiteral("moved_elsewhere")).toBool();
}

bool FolderMoveMigration::leftForPublisher() const
{
    const auto bytes = followed() ? readFile(QDir(m_paths.stateRoot).filePath(QStringLiteral("source-publication.json"))) : std::nullopt;
    return bytes && bytes->contains(LeftoversKey.toUtf8()) && !QJsonDocument::fromJson(*bytes).object().value(LeftoversKey).toObject().isEmpty();
}

QStringList FolderMoveMigration::unsentEdits() const
{
    QStringList result;
    const auto bytes = readFile(QDir(m_paths.stateRoot).filePath(QStringLiteral("source-publication.json")));
    const QJsonObject state = bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject();
    const QJsonObject bases = state.value(QStringLiteral("bases")).toObject();
    const QDir docs(m_paths.docsRoot);
    for (auto it = bases.constBegin(); it != bases.constEnd(); ++it) {
        const QJsonObject base = it.value().toObject();
        if (!base.value(QStringLiteral("deleted")).toBool() && fileSha256(docs.filePath(it.key())) != base.value(QStringLiteral("sha256")).toString()) {
            result.append(it.key());
        }
    }
    for (const QString &folder : SourceFolderMigration(m_paths).declaredFolders()) {
        const Py::Path project(docs.filePath(folder));
        for (const QString &relative : filesIn(docs.filePath(folder))) {
            if (!bases.contains(folder + QLatin1Char('/') + relative) && Publisher::isAuthoredSourcePath(project, relative)) {
                result.append(folder + QLatin1Char('/') + relative);
            }
        }
    }
    for (const QJsonValue &copy : state.value(LeftoversKey).toObject().value(QStringLiteral("copies")).toArray()) {
        result.append(copy.toObject().value(QStringLiteral("file")).toString());
    }
    result.sort();
    return result;
}

QList<FolderMove> FolderMoveMigration::pending(const QJsonObject &librarySnapshot) const
{
    const QList<FolderMove> moves = movesFrom(librarySnapshot);
    const QList<FolderMove> applied = movesOf(journal().value(QStringLiteral("applied")).toArray());
    QList<FolderMove> result;
    for (const FolderMove &move : moves) {
        const bool known = std::any_of(applied.cbegin(), applied.cend(), [&move](const FolderMove &other) {
            return sameEntry(other, move);
        });
        // An editor with a file open from before can save it at its old path again.
        const QStringList folders = spellings(move);
        const bool returned = known && std::any_of(folders.cbegin(), folders.cend(), [this](const QString &folder) {
            const QStringList files = filesIn(QDir(m_paths.docsRoot).filePath(folder));
            return std::any_of(files.cbegin(), files.cend(), [](const QString &file) {
                return file == ManifestName || !leftBehind(file, false);
            });
        });
        if (!known || returned) {
            result.append(move);
        }
    }
    const auto bytes = readFile(QDir(m_paths.stateRoot).filePath(QStringLiteral("source-publication.json")));
    const QJsonObject bases = (bytes ? QJsonDocument::fromJson(*bytes).object() : QJsonObject()).value(QStringLiteral("bases")).toObject();
    for (const QJsonValue &value : librarySnapshot.value(QStringLiteral("projects")).toArray()) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        const QString hash = SourceOwner::projectHash(id);
        const QJsonArray manifests = value.toObject().value(QStringLiteral("source_manifests")).toArray();
        const bool versionSix = std::any_of(manifests.cbegin(), manifests.cend(), [&hash](const QJsonValue &manifest) {
            return manifest.toObject().value(QStringLiteral("path")) == SourceOwner::projectManifest(hash);
        });
        const FolderMove move{{}, id, {}, SourceOwner::ProjectsPrefix + hash + QLatin1Char('/') + SourceOwner::DefaultSegment, {}};
        const bool listed = std::any_of(moves.cbegin(), moves.cend(), [&move](const FolderMove &other) {
            return other.oldFolder == move.oldFolder;
        });
        const QStringList folders = spellings(move);
        // The server never had its version 5 configuration.
        const bool madeHere = std::any_of(folders.cbegin(), folders.cend(), [&](const QString &folder) {
            const QString manifest = folder + QLatin1Char('/') + ManifestName;
            return exists(QDir(m_paths.docsRoot).filePath(manifest)) && !bases.contains(manifest);
        });
        if (versionSix && !listed && madeHere) {
            result.append(move);
        }
    }
    return result;
}

FolderMoveMigration::Check FolderMoveMigration::check(const QJsonObject &librarySnapshot)
{
    const QList<FolderMove> moves = movesFrom(librarySnapshot);
    QJsonObject value = journal();
    const QList<FolderMove> applied = movesOf(value.value(QStringLiteral("applied")).toArray());
    // By the folders: a later migration of the same folder has an entry with another id. One applied
    // without a new folder moved no files, so any entry follows it.
    bool undone = false, elsewhere = false;
    for (const FolderMove &known : onePerFolder(applied)) {
        bool listed = false, same = false;
        for (const FolderMove &move : moves) {
            listed = listed || move.oldFolder == known.oldFolder;
            same = same || (move.oldFolder == known.oldFolder && (known.newFolder.isEmpty() || move.newFolder == known.newFolder));
        }
        undone = undone || !same;
        elsewhere = elsewhere || (listed && !same);
    }
    if (undone != value.value(QStringLiteral("undone")).toBool() || elsewhere != value.value(QStringLiteral("moved_elsewhere")).toBool()) {
        value.insert(QStringLiteral("undone"), undone);
        value.insert(QStringLiteral("moved_elsewhere"), elsewhere);
        writeJournal(value);
    }
    if (undone) {
        return Check::Undone;
    }
    return interrupted() || !pending(librarySnapshot).isEmpty() ? Check::Follow : Check::Nothing;
}

FolderMoveMigration::Result FolderMoveMigration::run(const QJsonObject &librarySnapshot)
{
    Result result;
    const auto stopped = [&](const QString &error, const QString &details = {}) {
        result.success = false;
        result.error = error;
        result.details = details;
        return result;
    };
    const auto reached = [this](const QString &step) {
        return !checkpoint || checkpoint(step);
    };
    const QString interruptedMessage = QStringLiteral("Moving the source folders was interrupted.");
    const QString failedMessage = QStringLiteral("The source folders could not be moved as on the server. If a program has the file below open, close it and Sync again.");

    const QDir docs(m_paths.docsRoot);
    std::unique_ptr<Publisher::SourceStateLock> stateLock;
    try {
        QDir().mkpath(m_paths.stateRoot);
        stateLock = std::make_unique<Publisher::SourceStateLock>(Py::Path(QDir(m_paths.stateRoot).filePath(QStringLiteral("source-publication.json"))), 30);
    } catch (const Py::Exception &error) {
        return stopped(QStringLiteral("The source folders could not be moved: another source writer is active."), error.line());
    }
    const QString cataloguePath = docs.filePath(QStringLiteral(".thoughts/library-projects.json"));
    QDir().mkpath(QFileInfo(cataloguePath).absolutePath());
    QLockFile catalogueLock(cataloguePath + QStringLiteral(".lock"));
    if (!catalogueLock.tryLock(10000)) {
        return stopped(QStringLiteral("The source folders could not be moved: the project catalogue is busy."));
    }

    QJsonObject value = journal();
    QJsonObject run = value.value(QStringLiteral("run")).toObject();
    const bool resumed = !run.isEmpty();
    const QList<FolderMove> entries = resumed ? movesOf(run.value(QStringLiteral("moves")).toArray()) : pending(librarySnapshot);
    if (entries.isEmpty()) {
        return result;
    }
    const QList<FolderMove> moves = onePerFolder(entries);
    // Windows cannot move or replace a file a program has open: nothing changes until all are free.
    QStringList busy;
    for (const FolderMove &move : moves) {
        for (const QString &folder : spellings(move)) {
            for (const QString &relative : filesIn(docs.filePath(folder))) {
                if (relative != ManifestName && leftBehind(relative, true)) {
                    continue;
                }
                busy.append(docs.filePath(folder + QLatin1Char('/') + relative));
                if (!move.newFolder.isEmpty()) {
                    busy.append(docs.filePath(move.newFolder + QLatin1Char('/') + relative));
                }
            }
        }
    }
    Platform::withRetries([&] {
        busy.removeIf([this](const QString &path) {
            return inUse ? !inUse(path) : !Platform::fileInUse(path);
        });
        return busy.isEmpty();
    });
    if (!busy.isEmpty()) {
        return stopped(QStringLiteral("Source files have to move, but some are open. Close them (PDFs, editors, terminals) and Sync again."), busy.join(QLatin1Char('\n')));
    }

    if (!resumed) {
        QJsonArray list;
        QJsonObject configurations;
        for (const FolderMove &move : entries) {
            list.append(toJson(move));
        }
        for (const FolderMove &move : moves) {
            for (const QJsonValue &raw : librarySnapshot.value(QStringLiteral("projects")).toArray()) {
                for (const QJsonValue &manifest : raw.toObject().value(QStringLiteral("source_manifests")).toArray()) {
                    const QJsonObject item = manifest.toObject();
                    if (raw.toObject().value(QStringLiteral("id")) != move.projectId || item.value(QStringLiteral("path")) != manifestPath(move)) {
                        continue;
                    }
                    const QByteArray bytes = QByteArray::fromBase64(item.value(QStringLiteral("content")).toString().toLatin1());
                    if (sha256Hex(bytes) != item.value(QStringLiteral("sha256")).toString() || !ProjectConfiguration::oneFolderKind(QJsonDocument::fromJson(bytes).object())) {
                        return stopped(QStringLiteral("The Project configuration failed verification."), manifestPath(move));
                    }
                    configurations.insert(move.projectId, QString::fromUtf8(bytes));
                }
            }
        }
        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QDir backups(QDir(m_paths.stateRoot).filePath(QStringLiteral("folder-move-backups")));
        // Copies an interrupted run did not finish; nothing had changed yet.
        for (const QString &name : backups.entryList({QStringLiteral("*.partial")}, QDir::Dirs)) {
            QDir(backups.filePath(name)).removeRecursively();
        }
        const QString backup = backups.filePath(QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss-")) + id.left(8));
        run = {{QStringLiteral("id"), id}, {QStringLiteral("started_at"), now()}, {QStringLiteral("moves"), list}, {QStringLiteral("configurations"), configurations},
               {QStringLiteral("backup"), backup}, {QStringLiteral("previous_backup"), value.value(QStringLiteral("backup"))}};
        const QString failed = Mover(m_paths, moves, run).backUp(backup + QStringLiteral(".partial"));
        if (!reached(QStringLiteral("copied"))) {
            return stopped(interruptedMessage);
        }
        if (!failed.isEmpty() || !Platform::withRetries([&backup] { return QDir().rename(backup + QStringLiteral(".partial"), backup); })) {
            QDir(backup + QStringLiteral(".partial")).removeRecursively();
            return stopped(QStringLiteral("The source folders were not moved: this computer's files could not be copied first."), failed);
        }
    }
    result.backup = run.value(QStringLiteral("backup")).toString();
    int saves = 0;
    const auto saveRun = [&] {
        value.insert(QStringLiteral("schema_version"), 1);
        value.insert(QStringLiteral("run"), run);
        return writeJournal(value) && reached(QStringLiteral("recorded %1").arg(++saves));
    };
    if (!saveRun()) {
        return stopped(interruptedMessage, journalPath());
    }
    Mover mover(m_paths, moves, run);
    if (const QString failed = mover.moveFiles(saveRun); !failed.isEmpty()) {
        return stopped(failedMessage, failed);
    }
    if (!reached(QStringLiteral("moved"))) {
        return stopped(interruptedMessage);
    }
    if (const QString failed = mover.replaceConfigurations(saveRun); !failed.isEmpty()) {
        return stopped(failedMessage, failed);
    }
    if (!reached(QStringLiteral("configured"))) {
        return stopped(interruptedMessage);
    }
    if (const QStringList errors = mover.rewrite(saveRun); !errors.isEmpty()) {
        return stopped(failedMessage, errors.join(QLatin1Char('\n')));
    }
    if (!reached(QStringLiteral("rewritten"))) {
        return stopped(interruptedMessage);
    }

    result.renames = mover.renames();
    QJsonArray applied = value.value(QStringLiteral("applied")).toArray();
    const QList<FolderMove> known = movesOf(applied);
    for (const FolderMove &move : entries) {
        const bool recorded = std::any_of(known.cbegin(), known.cend(), [&move](const FolderMove &other) {
            return sameEntry(other, move);
        });
        if (!move.migrationId.isEmpty() && !recorded) {
            applied.append(toJson(move));
        }
    }
    value.insert(QStringLiteral("applied"), applied);
    value.insert(QStringLiteral("backup"), result.backup);
    value.insert(QStringLiteral("finished_at"), now());
    value.insert(QStringLiteral("report"), SourceFolderMigration::remainingOldNames(m_paths, result.renames));
    value.remove(QStringLiteral("run"));
    if (!writeJournal(value)) {
        return stopped(failedMessage, journalPath());
    }
    result.migrated = true;
    return result;
}

}
