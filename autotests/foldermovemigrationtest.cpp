// SPDX-License-Identifier: GPL-2.0-or-later
// This computer's side of the migration to one kind of folder (docs/one-folder-kind.md of the
// server), over a fixture Library with every case of "What a client does". What the publisher
// settles with the server is tested by tools/publisher/tests/folder_moves_server.py.
#include "../part/foldermovemigration.h"
#include "../part/libraryprojectstore.h"
#include "../part/projectconfiguration.h"
#include "../part/sourceowner.h"
#include "../part/thoughtsplatform.h"
#include "../tools/publisher/foldermoves.h"
#include "../tools/publisher/pyerror.h"
#include "../tools/publisher/pyfs.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

using namespace Qt::Literals::StringLiterals;
using Thoughts::FolderMoveMigration;
using Thoughts::LibraryProjectStore;
using Thoughts::ProjectConfiguration;
using Thoughts::SourceOwner;
namespace Py = Thoughts::Py;

namespace
{
const QString Apps = u"new:apps"_s, Empty = u"new:empty"_s, Offline = u"new:offline"_s;
const QString Folder = u"docs-apps-aaaaaa"_s, FolderId = u"aaaaaa00-0000-4000-8000-000000000001"_s, LinkedId = u"aaaaaa00-0000-4000-8000-000000000002"_s;

QString sha(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }

void put(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    QVERIFY2(QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(), qPrintable(path));
}

QByteArray get(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(no file)");
}

QJsonObject json(const QString &path) { return QJsonDocument::fromJson(get(path)).object(); }
QByteArray bytesOf(const QJsonObject &value) { return QJsonDocument(value).toJson(); }
QJsonObject base(const QByteArray &bytes, int revision = 1) { return {{u"revision"_s, revision}, {u"sha256"_s, sha(bytes)}, {u"object_sha256"_s, sha(bytes)}}; }

QJsonObject served(const QJsonObject &value)
{
    QJsonArray folders;
    for (const auto &raw : value[u"source_folders"_s].toArray())
        if (raw[u"path"_s].toString().startsWith("docs-"_L1)) folders.append(QJsonObject{{u"project"_s, raw[u"path"_s]}, {u"folder"_s, raw[u"path"_s]}});
    const auto bytes = bytesOf(value);
    return {{u"id"_s, value[u"id"_s]}, {u"name"_s, value[u"name"_s]}, {u"revision"_s, 1}, {u"documents"_s, QJsonArray{}}, {u"sources"_s, QJsonArray{}},
            {u"source_folders"_s, folders}, {u"project_configuration"_s, value},
            {u"source_manifests"_s, QJsonArray{QJsonObject{{u"path"_s, ProjectConfiguration::configuredPath(value)},
                {u"content"_s, QString::fromLatin1(bytes.toBase64())}, {u"sha256"_s, sha(bytes)}}}}};
}

QStringList query(const QString &database, const QString &statement)
{
    QStringList rows;
    const QString connection = QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connection);
        db.setDatabaseName(database);
        db.open();
        QSqlQuery select(db);
        if (!select.exec(statement)) rows.append(u"error"_s);
        while (select.next()) rows.append(select.value(0).toString());
    }
    QSqlDatabase::removeDatabase(connection);
    return rows;
}
}

class FolderMoveMigrationTest : public QObject
{
    Q_OBJECT
    QTemporaryDir m_temp;
    FolderMoveMigration::Paths m_paths;
    QString m_segment = QStringLiteral("default");

    QString docs(const QString &path) const { return QDir(m_paths.docsRoot).filePath(path); }
    QString state(const QString &path) const { return QDir(m_paths.stateRoot).filePath(path); }
    QString old(const QString &id) const { return SourceOwner::defaultFolder(SourceOwner::projectHash(id), SourceOwner::DefaultSegment); }
    QString local(const QString &id) const { return SourceOwner::defaultFolder(SourceOwner::projectHash(id), SourceOwner::DefaultSegment).chopped(7) + m_segment; }
    QString six(const QString &id) const { return SourceOwner::projectManifest(SourceOwner::projectHash(id)); }
    QJsonObject publication() const { return json(state(u"source-publication.json"_s)); }
    QJsonObject leftovers() const { return publication()[u"folder_move_leftovers"_s].toObject(); }

    QJsonObject five(const QString &id, const QString &name) const
    {
        auto value = ProjectConfiguration::empty(m_paths.docsRoot, id, name);
        auto folders = value[u"source_folders"_s].toArray();
        auto first = folders[0].toObject();
        first[u"path"_s] = local(id);
        folders[0] = first;
        if (id == Apps) folders.append(QJsonObject{{u"folder_id"_s, FolderId}, {u"path"_s, Folder}, {u"document_id"_s, LinkedId}});
        value[u"source_folders"_s] = folders;
        return value;
    }
    static QJsonObject declared(QJsonObject value, const QString &path, const QString &id, const QString &folder)
    {
        auto documents = value[u"documents"_s].toArray();
        documents.append(QJsonObject{{u"document_id"_s, id}, {u"format"_s, path.endsWith(".pdf"_L1) ? u"pdf"_s : u"markdown"_s}, {u"included"_s, true},
                                     {u"source"_s, QJsonObject{{u"folder_id"_s, folder}, {u"path"_s, path}}}});
        value[u"documents"_s] = documents;
        if (path.endsWith(".pdf"_L1)) value[u"rendering"_s] = QJsonObject{{id, QJsonObject{{u"sha256"_s, sha("%PDF paper")}}}};
        return value;
    }
    static QJsonObject sixth(const QString &id, const QString &name, bool folder)
    {
        auto value = ProjectConfiguration::empty({}, id, name, true);
        if (folder) value[u"source_folders"_s] = QJsonArray{QJsonObject{{u"folder_id"_s, FolderId}, {u"path"_s, Folder}, {u"document_id"_s, LinkedId}}};
        return value;
    }
    QJsonObject appsNow() const
    {
        return declared(declared(sixth(Apps, u"Apps"_s, true), u"notes/a.md"_s, u"d0000000-0000-4000-8000-000000000001"_s, FolderId), u"paper.pdf"_s, u"d0000000-0000-4000-8000-000000000002"_s, FolderId);
    }
    QJsonObject move(const QString &project, const QJsonValue &folder, const QString &migration) const
    {
        return {{u"migration_id"_s, migration}, {u"project_id"_s, project}, {u"folder_id"_s, u"f0000000-0000-4000-8000-000000000001"_s}, {u"old"_s, old(project)}, {u"new"_s, folder}};
    }
    QJsonObject snapshot(const QString &migration = u"m-1"_s) const
    {
        return {{u"projects"_s, QJsonArray{served(appsNow()), served(sixth(Empty, u"Empty"_s, false))}},
                {u"default_folder_moves"_s, QJsonArray{move(Apps, Folder, migration), move(Empty, QJsonValue(), migration)}}};
    }

    void build(const QString &segment = u"default"_s, bool editedConfiguration = false)
    {
        m_segment = segment;
        const QString root = m_temp.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces));
        m_paths = {root + u"/docs"_s, root + u"/app/thoughts-server"_s, root + u"/app"_s, root + u"/data"_s};
        const QString D = local(Apps) + u'/', F = Folder + u'/';
        QJsonObject bases;
        const auto known = [&](const QString &path, const QByteArray &sent, const QByteArray &now) {
            bases[path] = base(sent);
            if (now != "-") put(docs(path), now);
        };
        known(D + u"notes/a.md"_s, "a\n", "a\n");
        known(D + u"moved-edit.md"_s, "sent\n", "edited, unsent\n");
        known(D + u"same.md"_s, "same\n", "same\n");
        known(F + u"same.md"_s, "same\n", "same\n");
        known(D + u"old-edit.md"_s, "x\n", "edited in old\n");
        known(F + u"old-edit.md"_s, "x\n", "x\n");
        known(D + u"new-edit.md"_s, "y\n", "y\n");
        known(F + u"new-edit.md"_s, "y\n", "edited in new\n");
        known(D + u"both-edit.md"_s, "z old\n", "edited in old too\n");
        known(F + u"both-edit.md"_s, "z new\n", "edited in new too\n");
        known(D + u"gone.md"_s, "gone\n", "-");
        known(D + u"gone-here.md"_s, "g\n", "-"); // deleted in the old folder, still in the new one
        known(F + u"gone-here.md"_s, "g\n", "g\n");
        known(D + u"kept.md"_s, "k\n", "k\n"); // the other way round
        known(F + u"kept.md"_s, "k\n", "-");
        put(docs(D + u"new.md"_s), "never sent\n");
        put(docs(D + u"paper.pdf"_s), "%PDF paper");
        put(docs(D + u"staged.pdf"_s), "%PDF staged");
        put(docs(D + u"data.bin"_s), "one");
        put(docs(F + u"data.bin"_s), "two");
        put(docs(D + u"build/a.aux"_s), "x");
        put(docs(D + u".DS_Store"_s), "x");
        put(docs(D + u"pdf/older.pdf"_s), "%PDF older");
        known(D + u".ThoughtIgnore"_s, "build/\n", "build/\n");
        const QString defaultId = five(Apps, u"Apps"_s)[u"default_folder_id"_s].toString();
        auto apps = declared(declared(five(Apps, u"Apps"_s), u"notes/a.md"_s, u"d0000000-0000-4000-8000-000000000001"_s, defaultId), u"paper.pdf"_s, u"d0000000-0000-4000-8000-000000000002"_s, defaultId);
        auto now = apps;
        if (editedConfiguration) now[u"name"_s] = u"Edited by hand"_s;
        known(D + u"thoughts-project.json"_s, bytesOf(apps), bytesOf(now));
        // A Project that had only its configuration, and a first note nobody sent yet.
        const auto empty = five(Empty, u"Empty"_s);
        known(local(Empty) + u"/thoughts-project.json"_s, bytesOf(empty), bytesOf(empty));
        put(docs(local(Empty) + u"/first.md"_s), "first\n");

        QJsonObject value{{u"bases"_s, bases}, {u"next_device_sequence"_s, 9},
            {u"conflicts"_s, QJsonObject{{QString(D + u"moved-edit.md"_s), QJsonObject{{u"path"_s, QString(D + u"moved-edit.md"_s)}, {u"text"_s, D}}}}},
            {u"materialized_sources"_s, QJsonObject{{QString(D + u"same.md"_s), 1}, {QString(F + u"same.md"_s), 2}, {QString(D + u"notes/a.md"_s), 3}}},
            {u"pending_publication"_s, QJsonObject{{u"publication_id"_s, u"p"_s}, {u"mutations"_s, QJsonArray{
                QJsonObject{{u"path"_s, QString(D + u"moved-edit.md"_s)}, {u"action"_s, u"upsert"_s}}, QJsonObject{{u"path"_s, QString(D + u"gone.md"_s)}, {u"action"_s, u"delete"_s}}}}}}};
        put(state(u"source-publication.json"_s), bytesOf(value));
        put(docs(u".thoughts/library-projects.json"_s), bytesOf({
            {u"projects"_s, QJsonArray{served(apps), served(empty)}},
            {u"generated_manifests"_s, QJsonObject{{QString(D + u"thoughts-project.json"_s), sha(bytesOf(apps))}, {QString(local(Empty) + u"/thoughts-project.json"_s), sha(bytesOf(empty))}}},
            {u"pending"_s, QJsonArray{
                QJsonObject{{u"operation_id"_s, u"o1"_s}, {u"action"_s, u"rename"_s}, {u"project_id"_s, Apps}, {u"base_revision"_s, 1}, {u"name"_s, u"Renamed here"_s}},
                QJsonObject{{u"operation_id"_s, u"o2"_s}, {u"action"_s, u"import"_s}, {u"project_id"_s, Apps}, {u"base_revision"_s, 2}, {u"filename"_s, u"staged.pdf"_s}, {u"name"_s, u"Staged"_s},
                    {u"sha256"_s, sha("%PDF staged")}, {u"document_id"_s, u"d0000000-0000-4000-8000-000000000003"_s}, {u"local_path"_s, docs(QString(D + u"staged.pdf"_s))}}}}}));
        // A comment, a card, the source inventory, the Library policy.
        put(docs(u"comments/x_comments.jsonl"_s), QJsonDocument(QJsonObject{{u"id"_s, u"c"_s}, {u"source_file"_s, QString(D + u"notes/a.md"_s)}, {u"contents"_s, QString(u"about "_s + D)}}).toJson(QJsonDocument::Compact) + '\n');
        const auto file = [](const QString &path) { return QJsonObject{{u"path"_s, path}}; };
        put(m_paths.thoughtsDataRoot + u"/source-manifest.json"_s, bytesOf({{u"schema_version"_s, 3}, {u"shared_files"_s, QJsonArray{file(D + u"thoughts-project.json"_s)}},
            {u"projects"_s, QJsonArray{QJsonObject{{u"project"_s, local(Apps)}, {u"files"_s, QJsonArray{file(D + u"notes/a.md"_s), file(D + u"same.md"_s)}}},
                                      QJsonObject{{u"project"_s, Folder}, {u"files"_s, QJsonArray{file(F + u"same.md"_s)}}}}}}));
        {
            auto db = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"fixture"_s);
            db.setDatabaseName(state(u"desktop-sync.sqlite"_s));
            QVERIFY(db.open());
            QSqlQuery run(db);
            QVERIFY(run.exec(u"CREATE TABLE desktop_pending_paths(path TEXT PRIMARY KEY, generation INTEGER NOT NULL, action TEXT NOT NULL)"_s));
            QVERIFY(run.exec(u"CREATE TABLE desktop_source_baselines(path TEXT PRIMARY KEY, sha256 TEXT NOT NULL)"_s));
            QVERIFY(run.exec(u"INSERT INTO desktop_pending_paths VALUES('%1moved-edit.md', 1, 'upsert'), ('%1gone.md', 2, 'delete'), ('%1same.md', 3, 'upsert')"_s.arg(D)));
            QVERIFY(run.exec(u"INSERT INTO desktop_source_baselines VALUES('%1same.md', 'old'), ('%2same.md', 'new'), ('%1old-edit.md', 'old'), ('%2old-edit.md', 'new'), ('%1notes/a.md', 'a')"_s.arg(D, F)));
            db.close();
        }
        QSqlDatabase::removeDatabase(u"fixture"_s);
    }

    void verifyMoved(bool editedConfiguration = false)
    {
        const QString F = Folder + u'/';
        for (const QString &id : {Apps, Empty})
            for (const auto segment : {u"default"_s, u"documents"_s}) QVERIFY(!QFileInfo::exists(docs(old(id).chopped(7) + segment)));
        const QHash<QString, QByteArray> files{{u"notes/a.md"_s, "a\n"}, {u"moved-edit.md"_s, "edited, unsent\n"}, {u"same.md"_s, "same\n"}, {u"old-edit.md"_s, "edited in old\n"},
            {u"new-edit.md"_s, "edited in new\n"}, {u"both-edit.md"_s, "edited in new too\n"}, {u"gone-here.md"_s, "g\n"}, {u"kept.md"_s, "k\n"}, {u"new.md"_s, "never sent\n"},
            {u"paper.pdf"_s, "%PDF paper"}, {u"staged.pdf"_s, "%PDF staged"}, {u"data.bin"_s, "two"}, {u"data-2.bin"_s, "one"}};
        for (auto it = files.cbegin(); it != files.cend(); ++it) QVERIFY2(get(docs(F + it.key())) == it.value(), qPrintable(it.key() + u": "_s + QString::fromUtf8(get(docs(F + it.key())))));
        const auto found = QDir(docs(Folder)).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
        QVERIFY2(found.size() == files.size(), qPrintable(found.join(u" "_s)));
        QCOMPARE(get(docs(LibraryProjectStore::projectNotes(Empty) + u"/first.md"_s)), QByteArray("first\n"));

        // Bases: a file kept from the old folder keeps the one its edits were made on.
        const auto value = publication();
        const auto bases = value[u"bases"_s].toObject();
        QCOMPARE(bases.keys(), (QStringList{F + u"both-edit.md"_s, F + u"gone-here.md"_s, F + u"gone.md"_s, F + u"kept.md"_s, F + u"moved-edit.md"_s, F + u"new-edit.md"_s, F + u"notes/a.md"_s, F + u"old-edit.md"_s, F + u"same.md"_s}));
        QCOMPARE(bases[F + u"both-edit.md"_s].toObject(), base("z new\n"));
        QVERIFY(!value.contains(u"pending_publication"_s)); // it had a deletion, which the server refuses
        QCOMPARE(value[u"materialized_sources"_s].toObject(), (QJsonObject{{QString(F + u"same.md"_s), 2}, {QString(F + u"notes/a.md"_s), 3}}));
        QCOMPARE(value[u"conflicts"_s].toObject().keys(), QStringList{F + u"moved-edit.md"_s});
        QCOMPARE(leftovers()[u"deletions"_s].toObject().keys(), QStringList{F + u"gone.md"_s});
        const auto copies = leftovers()[u"copies"_s].toArray();
        QCOMPARE(copies.size(), 1);
        QCOMPARE(copies[0][u"path"_s].toString(), F + u"both-edit.md"_s);
        QCOMPARE(copies[0][u"base"_s].toObject(), base("z old\n"));
        QCOMPARE(get(copies[0][u"file"_s].toString()), QByteArray("edited in old too\n"));
        QCOMPARE(leftovers()[u"configurations"_s].toObject().size(), editedConfiguration ? 1 : 0);

        const QString database = state(u"desktop-sync.sqlite"_s);
        QCOMPARE(query(database, u"SELECT path || ' ' || generation FROM desktop_pending_paths ORDER BY path"_s), (QStringList{F + u"gone.md 2"_s, F + u"moved-edit.md 1"_s}));
        QCOMPARE(query(database, u"SELECT path || ' ' || sha256 FROM desktop_source_baselines ORDER BY path"_s), (QStringList{F + u"notes/a.md a"_s, F + u"old-edit.md old"_s, F + u"same.md new"_s}));

        // The configuration is the server's, with the queued changes made again.
        const auto store = LibraryProjectStore(m_paths.docsRoot);
        const auto projects = store.projects(false);
        QVERIFY2(store.error().isEmpty(), qPrintable(store.error()));
        QCOMPARE(projects.size(), 2);
        for (const auto &raw : projects) {
            const auto configuration = raw[u"project_configuration"_s].toObject();
            QCOMPARE(configuration[u"schema_version"_s].toInt(), 6);
            if (raw[u"id"_s] != Apps) continue;
            QCOMPARE(configuration[u"name"_s].toString(), u"Renamed here"_s);
            QStringList paths;
            for (const auto &document : configuration[u"documents"_s].toArray()) paths.append(ProjectConfiguration::location(configuration, document.toObject()));
            QCOMPARE(paths, (QStringList{F + u"notes/a.md"_s, F + u"paper.pdf"_s, F + u"staged.pdf"_s}));
        }
        const auto catalogue = json(docs(u".thoughts/library-projects.json"_s));
        QCOMPARE(catalogue[u"generated_manifests"_s].toObject()[six(Apps)].toString(), sha(get(docs(six(Apps)))));
        QCOMPARE(catalogue[u"pending"_s].toArray()[1][u"local_path"_s].toString(), docs(F + u"staged.pdf"_s));
        const auto comment = json(docs(u"comments/x_comments.jsonl"_s));
        QCOMPARE(comment[u"source_file"_s].toString(), F + u"notes/a.md"_s);
        QCOMPARE(comment[u"contents"_s].toString(), u"about "_s + local(Apps) + u'/'); // what the user wrote
        const auto inventory = json(m_paths.thoughtsDataRoot + u"/source-manifest.json"_s);
        QCOMPARE(inventory[u"projects"_s].toArray().size(), 1);
        QCOMPARE(inventory[u"projects"_s].toArray()[0][u"files"_s].toArray().size(), 2);
        const FolderMoveMigration migration(m_paths);
        QVERIFY(!migration.interrupted());
        QVERIFY(migration.followed());
        QCOMPARE(migration.journal()[u"report"_s][u"remaining_old_names"_s].toInt(-1), 0);
    }

    // Everything but the copies' own names, times and ids.
    QByteArray fingerprint() const
    {
        QByteArray result;
        QStringList paths;
        const QString root = QFileInfo(m_paths.docsRoot).absolutePath();
        for (QDirIterator walk(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); walk.hasNext();) paths.append(walk.next());
        paths.sort();
        for (const auto &path : std::as_const(paths)) {
            if (path.contains("/folder-move-backups/"_L1) || path.endsWith("default-folder-moves.json"_L1) || path.endsWith(".sqlite"_L1) || path.endsWith(".lock"_L1)) continue;
            QByteArray bytes = get(path);
            bytes.replace(root.toUtf8(), "ROOT");
            if (path.endsWith("source-publication.json"_L1)) {
                auto value = QJsonDocument::fromJson(bytes).object();
                value.remove(u"folder_moves_run"_s);
                bytes = bytesOf(value);
            }
            result += path.mid(root.size()).toUtf8() + '\n' + bytes + '\n';
        }
        return result;
    }

private Q_SLOTS:
    void initTestCase() { QStandardPaths::setTestModeEnabled(true); }

    void everyCase_data()
    {
        QTest::addColumn<QString>("segment");
        QTest::addColumn<bool>("edited");
        QTest::newRow("default") << u"default"_s << false;
        QTest::newRow("documents") << u"documents"_s << false;
        QTest::newRow("edited configuration") << u"default"_s << true;
    }
    void everyCase()
    {
        QFETCH(QString, segment);
        QFETCH(bool, edited);
        build(segment, edited);
        const auto before = get(state(u"source-publication.json"_s));
        FolderMoveMigration migration(m_paths);
        QCOMPARE(migration.check({{u"projects"_s, QJsonArray{}}}), FolderMoveMigration::Check::Nothing);
        QCOMPARE(migration.check(snapshot()), FolderMoveMigration::Check::Follow);
        const auto result = migration.run(snapshot());
        QVERIFY2(result.success && result.migrated, qPrintable(result.error + result.details));
        verifyMoved(edited);
        // The copy: every file as it was, and where it goes.
        QCOMPARE(QFileInfo(result.backup).absolutePath(), state(u"folder-move-backups"_s));
        QCOMPARE(get(result.backup + u"/state/source-publication.json"_s), before);
        QCOMPARE(get(result.backup + u"/library/"_s + local(Apps) + u"/both-edit.md"_s), QByteArray("edited in old too\n"));
        QCOMPARE(get(result.backup + u"/library/"_s + local(Apps) + u"/pdf/older.pdf"_s), QByteArray("%PDF older"));
        QCOMPARE(get(result.backup + u"/library/"_s + Folder + u"/old-edit.md"_s), QByteArray("x\n"));
        QCOMPARE(query(result.backup + u"/state/desktop-sync.sqlite"_s, u"SELECT count(*) FROM desktop_pending_paths"_s), QStringList{u"3"_s});
        QCOMPARE(json(result.backup + u"/paths.json"_s)[u"state/source-publication.json"_s].toString(), state(u"source-publication.json"_s));
        // Followed once; the server's answer installs over it.
        QCOMPARE(migration.check(snapshot()), FolderMoveMigration::Check::Nothing);
        const auto after = fingerprint();
        QVERIFY(!migration.run(snapshot()).migrated);
        QCOMPARE(fingerprint(), after);
        QCOMPARE(LibraryProjectStore(m_paths.docsRoot).receive(snapshot()), QString());
        QCOMPARE(LibraryProjectStore(m_paths.docsRoot).placeWaitingFiles(), QString());
        const auto pending = LibraryProjectStore(m_paths.docsRoot).pending();
        QCOMPARE(pending.last()[u"action"_s].toString(), u"add_source_folder"_s); // for the note that waits
        QCOMPARE(pending.last()[u"project_id"_s].toString(), Empty);
    }

    // Windows cannot move a file a program has open.
    void openFilesStopItBeforeAnythingChanges()
    {
        for (const QString &folder : {local(Apps), Folder}) { // the file that moves, and the one it replaces
            build();
            const auto before = fingerprint();
            const QString open = docs(folder + u"/old-edit.md"_s);
            FolderMoveMigration migration(m_paths);
            migration.inUse = [&](const QString &path) { return path == open; };
            const auto result = migration.run(snapshot());
            QVERIFY(!result.success);
            QCOMPARE(result.details, open);
            QCOMPARE(fingerprint(), before);
            QVERIFY(!migration.interrupted());
            QVERIFY(!QFileInfo::exists(state(u"folder-move-backups"_s)));
            migration.inUse = [&](const QString &path) { return path.contains("/build/"_L1); }; // stays behind
            QVERIFY(migration.run(snapshot()).success);
            verifyMoved();
        }
    }

    void readOnlyFilesAndLinkedFolders()
    {
        build();
        const QString outside = m_temp.filePath(u"outside"_s);
        put(outside + u"/theirs.md"_s, "theirs\n");
        const QString link = docs(local(Apps) + u"/linked"_s);
        QString error;
        QVERIFY2(Thoughts::Platform::replaceDirectoryLink(link, outside, &error), qPrintable(error));
        for (const QString &path : QStringList{local(Apps) + u"/same.md"_s, Folder + u"/old-edit.md"_s, local(Apps) + u"/thoughts-project.json"_s, local(Apps) + u"/build/a.aux"_s})
            QVERIFY(QFile::setPermissions(docs(path), QFileDevice::ReadOwner));
        const auto result = FolderMoveMigration(m_paths).run(snapshot());
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        verifyMoved();
        QCOMPARE(get(outside + u"/theirs.md"_s), QByteArray("theirs\n"));
    }

    // Over the 260 characters Windows programs can use by default.
    void longPaths()
    {
        build();
        const QString relative = u"/"_s + QString(100, u'a') + u'/' + QString(100, u'b') + u'/' + QString(100, u'c') + u".md"_s;
        const QString path = local(Apps) + relative;
        put(docs(path), "edited\n");
        auto value = publication();
        auto bases = value[u"bases"_s].toObject();
        bases[path] = base("sent\n");
        value[u"bases"_s] = bases;
        put(state(u"source-publication.json"_s), bytesOf(value));
        const auto result = FolderMoveMigration(m_paths).run(snapshot());
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        const QString moved = Folder + relative;
        QCOMPARE(get(docs(moved)), QByteArray("edited\n"));
        QVERIFY(!QFileInfo::exists(docs(local(Apps))));
        QCOMPARE(publication()[u"bases"_s].toObject()[moved].toObject(), base("sent\n"));
        QVERIFY(!leftovers()[u"deletions"_s].toObject().contains(moved));
        QCOMPARE(get(result.backup + u"/library/"_s + path), QByteArray("edited\n"));
        // The publisher's own file calls.
        const Py::Path file(docs(moved));
        QVERIFY(Py::isFile(file));
        QCOMPARE(Py::readBytes(file), QByteArray("edited\n"));
        Py::atomicWrite(file, "again\n");
        QCOMPARE(get(docs(moved)), QByteArray("again\n"));
    }

    // A state folder written as Windows programs write it, or with a detour.
    void otherSpellingOfTheRoots()
    {
        build();
        auto paths = m_paths;
        paths.stateRoot = QFileInfo(m_paths.stateRoot).path() + u"/../app/./thoughts-server/"_s;
        const auto result = FolderMoveMigration(paths).run(snapshot());
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        QVERIFY(QFileInfo::exists(result.backup + u"/state/source-publication.json"_s));
    }

    void interruptedAtEveryStep()
    {
        build();
        QVERIFY(FolderMoveMigration(m_paths).run(snapshot()).success);
        const auto expected = fingerprint();
        int steps = 0;
        for (int stop = 1;; ++stop) {
            build();
            const auto before = fingerprint();
            FolderMoveMigration migration(m_paths);
            QString stopped;
            int count = 0;
            migration.checkpoint = [&](const QString &step) {
                if (++count != stop) return true;
                stopped = step;
                return false;
            };
            const auto first = migration.run(snapshot());
            if (stopped.isEmpty()) {
                QVERIFY(first.success);
                break;
            }
            ++steps;
            QVERIFY2(!first.success, qPrintable(stopped));
            if (stopped == "copied"_L1) {
                QCOMPARE(fingerprint(), before);
            } else {
                // The publisher waits, also for a Sync of one document.
                QVERIFY2(migration.interrupted(), qPrintable(stopped));
                QVERIFY_THROWS_EXCEPTION(Py::Exception, Thoughts::Publisher::requireFinishedFolderMoves(Py::Path(state(u"source-publication.json"_s))));
            }
            migration.checkpoint = {};
            // As at the next start: without an answer of the server.
            const auto second = migration.run(stopped == "copied"_L1 ? snapshot() : QJsonObject());
            QVERIFY2(second.success, qPrintable(stopped + second.error + second.details));
            verifyMoved();
            QVERIFY2(!QTest::currentTestFailed(), qPrintable(stopped));
            QVERIFY2(fingerprint() == expected, qPrintable(stopped));
            Thoughts::Publisher::requireFinishedFolderMoves(Py::Path(state(u"source-publication.json"_s)));
        }
        QVERIFY(steps > 12);
    }

    void takenBackAndMovedAgain()
    {
        build();
        QVERIFY(FolderMoveMigration(m_paths).run(snapshot()).success);
        const auto after = fingerprint();
        FolderMoveMigration migration(m_paths);
        const QJsonObject rolledBack{{u"projects"_s, QJsonArray{served(five(Apps, u"Apps"_s))}}};
        QCOMPARE(migration.check(rolledBack), FolderMoveMigration::Check::Undone);
        QCOMPARE(fingerprint(), after);
        QVERIFY(migration.undone());
        QVERIFY_THROWS_EXCEPTION(Py::Exception, Thoughts::Publisher::requireFinishedFolderMoves(Py::Path(state(u"source-publication.json"_s))));
        const auto unsent = migration.unsentEdits();
        for (const auto &path : {Folder + u"/old-edit.md"_s, Folder + u"/new-edit.md"_s, Folder + u"/both-edit.md"_s, Folder + u"/new.md"_s, Folder + u"/moved-edit.md"_s}) QVERIFY2(unsent.contains(path), qPrintable(path));
        QVERIFY(!unsent.contains(Folder + u"/same.md"_s));
        QVERIFY(std::any_of(unsent.cbegin(), unsent.cend(), [](const QString &path) { return path.contains("/folder-moves/"_L1); }));
        // Still one missing: Apps' entry came back, Empty's did not.
        auto half = snapshot(u"m-2"_s);
        half[u"default_folder_moves"_s] = QJsonArray{move(Apps, Folder, u"m-2"_s)};
        QCOMPARE(migration.check(half), FolderMoveMigration::Check::Undone);
        QVERIFY(!migration.movedElsewhere());
        // Moved again, but Apps to another folder, or to none: this computer cannot follow that.
        for (const QJsonValue &elsewhere : {QJsonValue(u"docs-other-bbbbbb"_s), QJsonValue()}) {
            auto other = snapshot(u"m-2"_s);
            other[u"default_folder_moves"_s] = QJsonArray{move(Apps, elsewhere, u"m-2"_s), move(Empty, QJsonValue(), u"m-2"_s)};
            QCOMPARE(migration.check(other), FolderMoveMigration::Check::Undone);
            QVERIFY(migration.movedElsewhere());
            QCOMPARE(fingerprint(), after);
        }
        // Empty had no files to move: it may get a folder now.
        auto given = snapshot(u"m-2"_s);
        given[u"default_folder_moves"_s] = QJsonArray{move(Apps, Folder, u"m-2"_s), move(Empty, u"docs-empty-bbbbbb"_s, u"m-2"_s)};
        QCOMPARE(migration.check(given), FolderMoveMigration::Check::Follow);
        // A second migration of the server: followed as a new one, and nothing is left to move.
        QCOMPARE(migration.check(snapshot(u"m-2"_s)), FolderMoveMigration::Check::Follow);
        QVERIFY(!migration.undone());
        const auto again = migration.run(snapshot(u"m-2"_s));
        QVERIFY2(again.success && again.migrated, qPrintable(again.error + again.details));
        verifyMoved();
        QCOMPARE(migration.check(snapshot(u"m-2"_s)), FolderMoveMigration::Check::Nothing);
    }

    void twoEntriesForOneFolder()
    {
        // The first without a folder; another device's note made one later.
        build();
        FolderMoveMigration migration(m_paths);
        QVERIFY(migration.run(snapshot()).success);
        const QString waiting = docs(LibraryProjectStore::projectNotes(Empty) + u"/first.md"_s);
        QVERIFY(QFileInfo::exists(waiting));
        const QString late = u"docs-empty-bbbbbb"_s;
        auto value = sixth(Empty, u"Empty"_s, false);
        value[u"source_folders"_s] = QJsonArray{QJsonObject{{u"folder_id"_s, u"bbbbbb00-0000-4000-8000-000000000001"_s}, {u"path"_s, late}, {u"document_id"_s, u"bbbbbb00-0000-4000-8000-000000000002"_s}}};
        auto answer = snapshot();
        answer[u"projects"_s] = QJsonArray{served(appsNow()), served(value)};
        auto moves = answer[u"default_folder_moves"_s].toArray();
        moves.append(move(Empty, late, u"m-late"_s));
        answer[u"default_folder_moves"_s] = moves;
        QCOMPARE(migration.check(answer), FolderMoveMigration::Check::Follow);
        QVERIFY(migration.run(answer).success);
        QCOMPARE(migration.check(answer), FolderMoveMigration::Check::Nothing);
        QCOMPARE(migration.journal()[u"applied"_s].toArray().size(), 3);
        QCOMPARE(ProjectConfiguration::find(m_paths.docsRoot, late)[u"id"_s].toString(), Empty);
        QVERIFY(QDir().mkpath(docs(late))); // the publisher installs its .ThoughtIgnore
        QCOMPARE(LibraryProjectStore(m_paths.docsRoot).placeWaitingFiles(), QString());
        QCOMPARE(get(docs(late + u"/first.md"_s)), QByteArray("first\n"));

        // A device that sees both at once goes to the folder directly.
        build();
        FolderMoveMigration both(m_paths);
        const auto result = both.run(answer);
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        QCOMPARE(get(docs(late + u"/first.md"_s)), QByteArray("first\n"));
        QCOMPARE(both.check(answer), FolderMoveMigration::Check::Nothing);
    }

    void projectMadeOffline()
    {
        build();
        // Before it knew of the migration: version 5, a note, a PDF.
        LibraryProjectStore store(m_paths.docsRoot);
        QCOMPARE(store.enqueue(u"create"_s, {{u"id"_s, Offline}, {u"revision"_s, 0}}, {{u"name"_s, u"Offline"_s}}), QString());
        const QString mine = QFileInfo(ProjectConfiguration::path(m_paths.docsRoot, Offline)).absolutePath();
        QCOMPARE(QFileInfo(mine).fileName(), u"default"_s);
        put(mine + u"/idea.md"_s, "# Idea\n");
        const QString pdf = m_temp.filePath(u"chosen.pdf"_s);
        put(pdf, "%PDF chosen");
        QCOMPARE(store.importPdf({{u"id"_s, Offline}, {u"revision"_s, 0}}, pdf, u"chosen"_s), QString());
        const auto create = store.pending()[2].toObject(), import = store.pending()[3].toObject();
        QCOMPARE(create[u"action"_s].toString(), u"create"_s);
        // The answer to `create`: version 6 without folders, and no entry for it.
        auto answer = snapshot();
        auto projects = answer[u"projects"_s].toArray();
        projects.append(served(sixth(Offline, u"Offline"_s, false)));
        answer[u"projects"_s] = projects;
        FolderMoveMigration migration(m_paths);
        QCOMPARE(migration.check(answer), FolderMoveMigration::Check::Follow);
        const auto result = migration.run(answer);
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        QCOMPARE(migration.check(answer), FolderMoveMigration::Check::Nothing);
        QCOMPARE(store.receive(answer, create[u"operation_id"_s].toString()), QString());
        QVERIFY(!QFileInfo::exists(mine));
        QCOMPARE(ProjectConfiguration::path(m_paths.docsRoot, Offline), docs(six(Offline)));
        QCOMPARE(get(docs(LibraryProjectStore::projectNotes(Offline) + u"/idea.md"_s)), QByteArray("# Idea\n"));
        const QString staged = store.pending()[2][u"local_path"_s].toString();
        QCOMPARE(QFileInfo(staged).absolutePath(), docs(LibraryProjectStore::projectImports()));
        QCOMPARE(get(staged), QByteArray("%PDF chosen"));
        // The answer to `import` has the folder the server made; both files go there.
        const QString made = u"docs-offline-cccccc"_s;
        auto value = sixth(Offline, u"Offline"_s, false);
        value[u"source_folders"_s] = QJsonArray{QJsonObject{{u"folder_id"_s, u"cccccc00-0000-4000-8000-000000000001"_s}, {u"path"_s, made}, {u"document_id"_s, u"cccccc00-0000-4000-8000-000000000002"_s}}};
        value = declared(value, import[u"filename"_s].toString(), import[u"document_id"_s].toString(), u"cccccc00-0000-4000-8000-000000000001"_s);
        value[u"rendering"_s] = QJsonObject{{import[u"document_id"_s].toString(), QJsonObject{{u"sha256"_s, import[u"sha256"_s]}}}};
        projects[2] = served(value);
        answer[u"projects"_s] = projects;
        QCOMPARE(migration.check(answer), FolderMoveMigration::Check::Nothing);
        QCOMPARE(store.receive(answer, import[u"operation_id"_s].toString()), QString());
        QVERIFY(QDir().mkpath(docs(made)));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QCOMPARE(get(docs(made + u'/' + import[u"filename"_s].toString())), QByteArray("%PDF chosen"));
        QCOMPARE(get(docs(made + u"/idea.md"_s)), QByteArray("# Idea\n"));

        // From now on a Project is made in version 6.
        const QString next = u"new:next"_s;
        QCOMPARE(store.enqueue(u"create"_s, {{u"id"_s, next}, {u"revision"_s, 0}}, {{u"name"_s, u"Next"_s}}), QString());
        QCOMPARE(ProjectConfiguration::path(m_paths.docsRoot, next), docs(six(next)));
        const auto made6 = ProjectConfiguration::read(docs(six(next)));
        QCOMPARE(made6[u"schema_version"_s].toInt(), 6);
        QVERIFY(made6[u"source_folders"_s].toArray().isEmpty());
        QVERIFY(!QFileInfo::exists(docs(old(next))));
    }

    // Sent, but its answer was lost: the server recognises it only with the text it had.
    void unansweredPublicationStaysAsItWas()
    {
        build();
        auto value = publication();
        const QJsonObject pending{{u"publication_id"_s, u"p"_s}, {u"mutations"_s, QJsonArray{QJsonObject{{u"path"_s, QString(local(Apps) + u"/moved-edit.md"_s)}, {u"action"_s, u"upsert"_s}}}}};
        value[u"pending_publication"_s] = pending;
        value[u"pending_frozen_activations"_s] = QJsonObject{{QString(local(Apps) + u"/moved-edit.md"_s), u"x"_s}};
        put(state(u"source-publication.json"_s), bytesOf(value));
        FolderMoveMigration migration(m_paths);
        int step = 0;
        migration.checkpoint = [&step](const QString &) { return ++step != 12; };
        QVERIFY(!migration.run(snapshot()).success);
        migration.checkpoint = {};
        QVERIFY(migration.run().success);
        QCOMPARE(publication()[u"pending_publication"_s].toObject(), pending);
        QCOMPARE(publication()[u"pending_frozen_activations"_s].toObject().keys(), QStringList{Folder + u"/moved-edit.md"_s});
    }

    // An editor that had a file open writes it at its old path again.
    void savedAtTheOldPathAfterwards()
    {
        build();
        FolderMoveMigration migration(m_paths);
        QVERIFY(migration.run(snapshot()).success);
        put(docs(old(Apps) + u"/notes/a.md"_s), "a, edited in an open window\n");
        QCOMPARE(migration.check(snapshot()), FolderMoveMigration::Check::Follow);
        const auto result = migration.run(snapshot());
        QVERIFY2(result.success, qPrintable(result.error + result.details));
        QCOMPARE(get(docs(Folder + u"/notes/a.md"_s)), QByteArray("a, edited in an open window\n"));
        QCOMPARE(publication()[u"bases"_s].toObject()[Folder + u"/notes/a.md"_s].toObject(), base("a\n"));
        QVERIFY(!QFileInfo::exists(docs(old(Apps))));
    }
};

QTEST_GUILESS_MAIN(FolderMoveMigrationTest)
#include "foldermovemigrationtest.moc"
