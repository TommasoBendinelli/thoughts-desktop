// SPDX-License-Identifier: GPL-2.0-or-later
// Project manifests of version 6 (docs/one-folder-kind.md of the server): no default folder, the
// manifest in no folder, imported PDFs in the Project's docs-* folders. The app and the publisher
// read the same files here.
#include "../part/documentbuildselection.h"
#include "../part/libraryprojectstore.h"
#include "../part/projectconfiguration.h"
#include "../part/sourcedocumentmove.h"
#include "../tools/publisher/buildinputs.h"
#include "../tools/publisher/projectconfig.h"
#include "../tools/publisher/pyio.h"
#include "../tools/publisher/pyerror.h"
#include "../tools/publisher/pyjson.h"
#include "../tools/publisher/sourceinventory.h"
#include "../tools/publisher/sourcemerge.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

using namespace Qt::Literals::StringLiterals;
using Thoughts::DocumentBuildSelection;
using Thoughts::LibraryProjectStore;
using Thoughts::ProjectConfiguration;
using Thoughts::SourceOwner;
namespace Publisher = Thoughts::Publisher;
namespace Py = Thoughts::Py;

namespace
{
const QString Reading = u"new:reading"_s, Other = u"new:other"_s;
const QString Folder = u"docs-reading-aaaaaa"_s, Second = u"docs-figures-bbbbbb"_s, Destination = u"docs-other-cccccc"_s;

QString uid() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
QString sha256Hex(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }
QByteArray pdf(const QByteArray &text = "one") { return "%PDF-1.4\n" + text + "\n%%EOF\n"; }

bool write(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

QJsonObject manifest(const QStringList &folders = {Folder}, const QString &id = Reading, const QString &name = u"Reading"_s)
{
    QJsonArray bindings;
    for (const auto &path : folders) bindings.append(QJsonObject{{u"folder_id"_s, uid()}, {u"path"_s, path}, {u"document_id"_s, uid()}});
    return {{u"schema_version"_s, 6}, {u"kind"_s, u"thoughts-project"_s}, {u"id"_s, id}, {u"name"_s, name}, {u"source_folders"_s, bindings},
            {u"documents"_s, QJsonArray{}}, {u"rendering"_s, QJsonObject{}}, {u"document_names"_s, QJsonObject{}}};
}

QString declare(QJsonObject &value, const QString &path, int folder = 0, const QString &sha256 = QString(64, u'a'))
{
    const auto id = uid();
    const auto format = path.endsWith(".pdf"_L1) ? u"pdf"_s : path.endsWith(".tex"_L1) ? u"latex"_s : u"markdown"_s;
    auto documents = value[u"documents"_s].toArray();
    documents.append(QJsonObject{{u"document_id"_s, id}, {u"format"_s, format}, {u"included"_s, true},
        {u"source"_s, QJsonObject{{u"folder_id"_s, value[u"source_folders"_s].toArray()[folder].toObject()[u"folder_id"_s]}, {u"path"_s, path}}}});
    value[u"documents"_s] = documents;
    if (format == "pdf"_L1) {
        auto rendering = value[u"rendering"_s].toObject();
        rendering[id] = QJsonObject{{u"sha256"_s, sha256}};
        value[u"rendering"_s] = rendering;
    }
    return id;
}

QByteArray bytesOf(const QJsonObject &value) { return QJsonDocument(value).toJson(); }

// The server's catalogue entry of a Project.
QJsonObject served(const QJsonObject &value, int revision)
{
    QJsonArray folders;
    for (const auto &raw : value[u"source_folders"_s].toArray())
        if (raw[u"path"_s].toString().startsWith("docs-"_L1)) folders.append(QJsonObject{{u"project"_s, raw[u"path"_s]}, {u"folder"_s, raw[u"path"_s]}});
    const auto bytes = bytesOf(value);
    return {{u"id"_s, value[u"id"_s]}, {u"name"_s, value[u"name"_s]}, {u"revision"_s, revision}, {u"target"_s, QString()}, {u"documents"_s, QJsonArray{}},
            {u"sources"_s, QJsonArray{}}, {u"source_folders"_s, folders}, {u"project_configuration"_s, value},
            {u"source_manifests"_s, QJsonArray{QJsonObject{{u"path"_s, ProjectConfiguration::configuredPath(value)},
                {u"content"_s, QString::fromLatin1(bytes.toBase64())}, {u"sha256"_s, sha256Hex(bytes)}}}}};
}

QJsonObject catalogue(const QJsonArray &projects) { return {{u"projects"_s, projects}}; }

QJsonObject project(const LibraryProjectStore &store, const QString &id = Reading, bool inventory = true)
{
    for (const auto &value : store.projects(inventory))
        if (value[u"id"_s] == id) return value.toObject();
    return {};
}

QJsonObject source(const QJsonObject &project, const QString &folder)
{
    for (const auto &value : project[u"sources"_s].toArray())
        if (value[u"id"_s] == folder) return value.toObject();
    return {};
}

QStringList files(const QJsonObject &source)
{
    QStringList names;
    for (const auto &file : source[u"files"_s].toArray()) names.append(file[u"relative_path"_s].toString());
    names.sort();
    return names;
}

QStringList folders(const QJsonObject &project)
{
    QStringList names;
    for (const auto &value : project[u"source_folders"_s].toArray()) names.append(value[u"project"_s].toString());
    return names;
}

QString publisherError(const QJsonObject &value)
{
    try {
        Publisher::validateConfiguration(Py::loadsBytes(bytesOf(value)));
        return {};
    } catch (const Py::Exception &error) {
        return error.message;
    }
}

QHash<QString, QString> inputs(const QString &root, const QString &owner)
{
    QHash<QString, QString> roles;
    const Py::Path docs = Py::resolve(Py::Path(root));
    for (const auto &entry : Publisher::projectBuildInputEntries(docs, owner, docs / owner, {})) roles.insert(entry.path, entry.role);
    return roles;
}
}

class ProjectManifestV6Test : public QObject
{
    Q_OBJECT
private:
    static QString install(const QTemporaryDir &root, const QJsonObject &value)
    {
        const auto path = root.filePath(ProjectConfiguration::configuredPath(value));
        return ProjectConfiguration::saveBytes(path, bytesOf(value));
    }

private Q_SLOTS:
    void initTestCase() { QStandardPaths::setTestModeEnabled(true); }

    void locationAndReading()
    {
        QTemporaryDir root;
        auto value = manifest({Folder, Second});
        declare(value, u"notes/a.md"_s);
        declare(value, u"b.tex"_s, 1);
        declare(value, u"paper.pdf"_s, 1);
        QCOMPARE(ProjectConfiguration::configuredPath(value), u".thoughts/projects/%1/thoughts-project.json"_s.arg(SourceOwner::projectHash(Reading)));
        QCOMPARE(install(root, value), QString());
        const auto path = ProjectConfiguration::path(root.path(), Reading);
        QCOMPARE(path, root.filePath(ProjectConfiguration::configuredPath(value)));
        QString error;
        QCOMPARE(ProjectConfiguration::read(path, &error), value);
        QCOMPARE(ProjectConfiguration::manifestPaths(root.path()), QStringList{path});
        QCOMPARE(ProjectConfiguration::find(root.path(), Second), value);
        QCOMPARE(ProjectConfiguration::newDocumentFolder(value)[u"path"_s].toString(), Folder);
        QCOMPARE(publisherError(value), QString());
        const auto found = Publisher::findConfiguration(Py::Path(root.path()), Second);
        QVERIFY(found);
        QCOMPARE(Publisher::folderPdfs(Py::Path(root.path()) / Folder), QSet<QString>{Second + u"/paper.pdf"_s});
        // Without documents it needs no folder.
        QCOMPARE(publisherError(manifest({})), QString());
        QVERIFY(ProjectConfiguration::newDocumentFolder(manifest({})).isEmpty());
    }

    void newProjectsStayVersion5()
    {
        QTemporaryDir root;
        const auto value = ProjectConfiguration::empty(root.path(), Reading, u"Reading"_s);
        QCOMPARE(value[u"schema_version"_s].toInt(), 5);
        QCOMPARE(ProjectConfiguration::newDocumentFolder(value)[u"path"_s].toString(), ProjectConfiguration::defaultFolderPath(value));
    }

    void invalidManifests_data()
    {
        QTest::addColumn<QString>("change");
        QTest::addColumn<QString>("message");
        QTest::newRow("default folder id") << u"default_id"_s << u"Invalid Project configuration"_s;
        QTest::newRow("default folder") << u"default_folder"_s << u"connected source-folder location"_s;
        QTest::newRow("no folder for a document") << u"no_folder"_s << u"unknown source folder"_s;
        QTest::newRow("PDF in a subfolder") << u"nested"_s << u"directly in one of"_s;
        QTest::newRow("PDF filename twice") << u"twice"_s << u"Duplicate imported PDF filename"_s;
        QTest::newRow("version 7") << u"seven"_s << u"Invalid Project configuration"_s;
    }
    void invalidManifests()
    {
        QFETCH(QString, change);
        QFETCH(QString, message);
        auto value = manifest({Folder, Second});
        declare(value, u"a.md"_s);
        declare(value, u"paper.pdf"_s);
        QCOMPARE(publisherError(value), QString());
        if (change == "default_id"_L1) value[u"default_folder_id"_s] = value[u"source_folders"_s].toArray()[0][u"folder_id"_s];
        if (change == "default_folder"_L1) {
            auto list = value[u"source_folders"_s].toArray();
            list.append(QJsonObject{{u"folder_id"_s, uid()}, {u"path"_s, SourceOwner::defaultFolder(SourceOwner::projectHash(Reading), SourceOwner::DefaultSegment)}, {u"document_id"_s, uid()}});
            value[u"source_folders"_s] = list;
        }
        if (change == "no_folder"_L1) value[u"source_folders"_s] = QJsonArray{};
        if (change == "nested"_L1) {
            auto documents = value[u"documents"_s].toArray();
            auto document = documents[1].toObject();
            auto place = document[u"source"_s].toObject();
            place[u"path"_s] = u"papers/paper.pdf"_s;
            document[u"source"_s] = place;
            documents[1] = document;
            value[u"documents"_s] = documents;
        }
        if (change == "twice"_L1) declare(value, u"Paper.pdf"_s, 1);
        if (change == "seven"_L1) value[u"schema_version"_s] = 7;
        QVERIFY2(publisherError(value).contains(message), qPrintable(publisherError(value)));
        QTemporaryDir root;
        const auto path = root.filePath(SourceOwner::projectManifest(SourceOwner::projectHash(Reading)));
        QVERIFY(write(path, bytesOf(value)));
        QString error;
        QVERIFY(ProjectConfiguration::read(path, &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void bothLocationsAreAnErrorAndAnOlderFileIsNone()
    {
        QTemporaryDir root;
        const auto old = ProjectConfiguration::empty(root.path(), Reading, u"Reading"_s);
        QCOMPARE(install(root, old), QString());
        const auto five = ProjectConfiguration::path(root.path(), Reading);
        const auto six = root.filePath(SourceOwner::projectManifest(SourceOwner::projectHash(Reading)));
        QVERIFY(write(six, R"({"kind": "thoughts-library-project", "schema_version": 4})"));
        QCOMPARE(ProjectConfiguration::path(root.path(), Reading), five);
        QCOMPARE(ProjectConfiguration::manifestPaths(root.path()), QStringList{five});
        QCOMPARE(ProjectConfiguration::read(five), old);
        QCOMPARE(Publisher::configurationPaths(Py::Path(root.path())).size(), 1);
        QVERIFY(write(six, bytesOf(manifest())));
        for (const auto &path : {five, six}) {
            QString error;
            QVERIFY(ProjectConfiguration::read(path, &error).isEmpty());
            QVERIFY2(error.contains(u"both a version 5 and a version 6"_s), qPrintable(error));
        }
        const LibraryProjectStore store(root.path());
        QVERIFY(store.projects(false).isEmpty());
        QVERIFY(store.error().contains(u"both a version 5 and a version 6"_s));
        QString message;
        try {
            Publisher::configurationPaths(Py::Path(root.path()));
        } catch (const Py::Exception &error) {
            message = error.message;
        }
        QVERIFY(message.contains(u"both a version 5 and a version 6"_s));
    }

    // Another device's new note installs where the publisher would list it: anywhere in a version 6
    // folder. In version 5 such notes went into the default folder.
    void notesAnywhereInAFolderAreSources()
    {
        QTemporaryDir six, five;
        QCOMPARE(install(six, manifest()), QString());
        auto old = ProjectConfiguration::empty(five.path(), Reading, u"Reading"_s);
        auto bindings = old[u"source_folders"_s].toArray();
        bindings.append(manifest()[u"source_folders"_s].toArray()[0]);
        old[u"source_folders"_s] = bindings;
        QCOMPARE(install(five, old), QString());
        for (const auto &path : {u"idea.md"_s, u"notes/idea.md"_s}) {
            QVERIFY(Publisher::isManagedSourcePath(Py::Path(six.path()), {Folder}, Folder + u'/' + path));
            QVERIFY(!Publisher::isManagedSourcePath(Py::Path(five.path()), {Folder}, Folder + u'/' + path));
            QVERIFY(Publisher::isManagedSourcePath(Py::Path(five.path()), {ProjectConfiguration::defaultFolderPath(old)}, ProjectConfiguration::defaultFolderPath(old) + u'/' + path));
        }
        QVERIFY(!Publisher::isManagedSourcePath(Py::Path(six.path()), {Folder}, Folder + u"/paper.pdf"_s));
    }

    // Sources refuses to rename or delete it as a file.
    void importedPdfBelongsToItsProject()
    {
        QTemporaryDir root;
        auto value = manifest({Folder, Second});
        declare(value, u"one.pdf"_s, 1);
        QCOMPARE(install(root, value), QString());
        QCOMPARE(ProjectConfiguration::projectOfImportedPdf(root.path(), root.filePath(Second + u"/one.pdf"_s)), u"Reading"_s);
        QCOMPARE(ProjectConfiguration::projectOfImportedPdf(root.path(), root.filePath(Folder + u"/one.pdf"_s)), QString());
        QCOMPARE(ProjectConfiguration::projectOfImportedPdf(root.path(), root.filePath(Second + u"/a.md"_s)), QString());
    }

    void versionsNeverMerge()
    {
        QTemporaryDir root;
        const auto base = manifest();
        auto ours = base, theirs = base;
        const auto first = declare(ours, u"a.md"_s), second = declare(theirs, u"b.md"_s);
        const auto six = ProjectConfiguration::configuredPath(base);
        const auto [merged, conflicts] = Publisher::mergeSources(bytesOf(base), bytesOf(ours), bytesOf(theirs), six);
        QCOMPARE(conflicts, 0);
        QSet<QString> ids;
        for (const auto &document : QJsonDocument::fromJson(merged)[u"documents"_s].toArray()) ids.insert(document[u"document_id"_s].toString());
        QCOMPARE(ids, (QSet<QString>{first, second}));
        const auto old = ProjectConfiguration::empty(root.path(), Reading, u"Reading"_s);
        const auto refused = [](const QByteArray &b, const QByteArray &c, const QByteArray &i, const QString &path) {
            try {
                Publisher::mergeSources(b, c, i, path);
            } catch (const Py::Exception &error) {
                return error.message.contains(u"cannot be merged"_s);
            }
            return false;
        };
        QVERIFY(refused(bytesOf(base), bytesOf(ours), bytesOf(old), six));
        QVERIFY(refused(bytesOf(old), bytesOf(old), bytesOf(ours), ProjectConfiguration::configuredPath(old)));
    }

    void folderViewKeepsPdfsInTheirFolders()
    {
        QTemporaryDir root;
        auto value = manifest({Folder, Second});
        declare(value, u"a.md"_s);
        declare(value, u"one.pdf"_s);
        declare(value, u"two.pdf"_s, 1);
        QCOMPARE(install(root, value), QString());
        auto view = ProjectConfiguration::projection(value, Folder);
        QStringList sources;
        for (const auto &document : view[u"documents"_s].toArray()) sources.append(document[u"source"_s].toString());
        QCOMPARE(sources, (QStringList{u"a.md"_s, u"one.pdf"_s, u"../"_s + Second + u"/two.pdf"_s}));
        const auto published = Publisher::projection(Py::loadsBytes(bytesOf(value)), Folder);
        QStringList publishedSources;
        for (const auto &document : published.value(u"documents"_s).items()) publishedSources.append(document.value(u"source"_s).toString());
        QCOMPARE(publishedSources, sources);
        // Read, change and write a folder's settings: the Project stays version 6.
        const auto settings = DocumentBuildSelection::manifestPath(root.path(), Folder);
        QString error;
        auto edited = DocumentBuildSelection::rawRead(settings, &error);
        QCOMPARE(error, QString());
        QCOMPARE(edited[u"documents"_s].toArray().size(), 3);
        QCOMPARE(DocumentBuildSelection::managedPdfSource(root.path(), Folder, u"two.pdf"_s), u"../"_s + Second + u"/two.pdf"_s);
        QCOMPARE(DocumentBuildSelection::managedPdfSource(root.path(), Folder, u"new.pdf"_s), u"new.pdf"_s);
        QCOMPARE(DocumentBuildSelection::rawWrite(settings, edited), QString());
        const auto after = ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading), &error);
        QCOMPARE(error, QString());
        QCOMPARE(after[u"schema_version"_s].toInt(), 6);
        QCOMPARE(after[u"documents"_s], value[u"documents"_s]);
    }

    void aProjectEndToEnd()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        auto value = manifest({Folder, Second});
        const auto other = manifest({Destination}, Other, u"Other"_s);
        for (const auto &folder : {Folder, Second, Destination}) QVERIFY(write(root.filePath(folder + u"/.ThoughtIgnore"_s), "tmp/\n"));
        QCOMPARE(store.receive(catalogue({served(value, 1), served(other, 1)})), QString());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), value);

        // A note in the first folder, declared as Manage documents does.
        QVERIFY(write(root.filePath(Folder + u"/a.md"_s), "# A note\n"));
        QString error;
        const auto candidates = DocumentBuildSelection::candidates(root.path(), Folder, &error);
        QCOMPARE(error, QString());
        QCOMPARE(candidates.size(), 1);
        const auto noteId = declare(value, u"a.md"_s);
        QCOMPARE(ProjectConfiguration::save(ProjectConfiguration::path(root.path(), Reading), value), QString());

        // An imported PDF goes beside it.
        const auto original = root.filePath(u"downloads/Paper.pdf"_s);
        QVERIFY(write(original, pdf()));
        QCOMPARE(store.importPdf(project(store), original, u"Paper"_s), QString());
        const auto operation = store.pending().first().toObject();
        const auto filename = operation[u"filename"_s].toString();
        QCOMPARE(operation[u"action"_s].toString(), u"import"_s);
        QCOMPARE(QFileInfo(operation[u"local_path"_s].toString()).canonicalFilePath(), QFileInfo(root.filePath(Folder + u'/' + filename)).canonicalFilePath());
        QVERIFY(!QFileInfo::exists(root.filePath(u".thoughts/projects/%1/default"_s.arg(SourceOwner::projectHash(Reading)))));
        const auto imported = ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading));
        QCOMPARE(imported[u"schema_version"_s].toInt(), 6);
        QCOMPARE(ProjectConfiguration::location(imported, imported[u"documents"_s].toArray()[1].toObject()), Folder + u'/' + filename);
        QCOMPARE(publisherError(imported), QString());

        // Listed in its folder; no other folder kind appears.
        const auto listed = project(store);
        QCOMPARE(folders(listed), (QStringList{Folder, Second}));
        QCOMPARE(listed[u"documents"_s].toArray().size(), 2);
        QCOMPARE(listed[u"sources"_s].toArray().size(), 2);
        QVERIFY(files(source(listed, Folder)).contains(filename));
        QVERIFY(files(source(listed, Folder)).contains(u"a.md"_s));
        QVERIFY(!bytesOf(listed).contains("Default source folder"));
        // The PDF is no candidate for a document of its own.
        QCOMPARE(DocumentBuildSelection::candidates(root.path(), Folder, &error).size(), 1);

        // Build inputs: the note is a source, the PDF an external PDF for both folders.
        const Py::Path docs = Py::resolve(Py::Path(root.path()));
        QCOMPARE(Publisher::sourceOwners(docs), (QSet<QString>{Folder, Second, Destination}));
        QCOMPARE(inputs(root.path(), Folder).value(Folder + u'/' + filename), u"external_pdf"_s);
        QCOMPARE(inputs(root.path(), Second).value(Folder + u'/' + filename), u"external_pdf"_s);
        const auto payload = Publisher::sourceManifestPayload(docs);
        QStringList shared;
        for (const auto &entry : Publisher::manifestSharedFiles(payload)) shared.append(entry.value(u"path"_s).toString());
        shared.sort();
        QStringList expected{ProjectConfiguration::configuredPath(value), ProjectConfiguration::configuredPath(other)};
        expected.sort();
        QCOMPARE(shared, expected);

        // The server applied the import. Then the folder moves out, with its PDF, and back.
        QCOMPARE(store.receive(catalogue({served(imported, 2), served(other, 1)}), operation[u"operation_id"_s].toString()), QString());
        QVERIFY(store.pending().isEmpty());
        QCOMPARE(store.enqueue(u"move_source"_s, project(store), {{u"source_project"_s, Folder}, {u"destination_project_id"_s, Other}, {u"destination_revision"_s, 1}}), QString());
        QCOMPARE(folders(project(store)), QStringList{Second});
        QVERIFY(project(store)[u"documents"_s].toArray().isEmpty());
        QCOMPARE(project(store, Other)[u"documents"_s].toArray().size(), 2);

        auto left = imported, right = other;
        const auto takeFolder = [](QJsonObject &from, QJsonObject &to, const QString &path) {
            QJsonArray stay, gone = to[u"source_folders"_s].toArray(), keep, moved = to[u"documents"_s].toArray();
            QString id;
            for (const auto &raw : from[u"source_folders"_s].toArray()) {
                if (raw[u"path"_s] == path) { id = raw[u"folder_id"_s].toString(); gone.append(raw); } else stay.append(raw);
            }
            auto fromRendering = from[u"rendering"_s].toObject(), toRendering = to[u"rendering"_s].toObject();
            for (const auto &raw : from[u"documents"_s].toArray()) {
                if (raw[u"source"_s][u"folder_id"_s] != id) { keep.append(raw); continue; }
                moved.append(raw);
                const auto document = raw[u"document_id"_s].toString();
                if (fromRendering.contains(document)) toRendering[document] = fromRendering.take(document);
            }
            auto names = from[u"document_names"_s].toObject();
            for (const auto &raw : std::as_const(moved)) names.remove(raw[u"document_id"_s].toString());
            from[u"document_names"_s] = names;
            from[u"source_folders"_s] = stay; from[u"documents"_s] = keep; from[u"rendering"_s] = fromRendering;
            to[u"source_folders"_s] = gone; to[u"documents"_s] = moved; to[u"rendering"_s] = toRendering;
        };
        takeFolder(left, right, Folder);
        QCOMPARE(publisherError(left), QString());
        QCOMPARE(publisherError(right), QString());
        QCOMPARE(store.receive(catalogue({served(left, 3), served(right, 2)}), store.pending().first()[u"operation_id"_s].toString()), QString());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Other)), right);
        QVERIFY(files(source(project(store, Other), Folder)).contains(filename));
        QCOMPARE(inputs(root.path(), Destination).value(Folder + u'/' + filename), u"external_pdf"_s);
        QVERIFY(!inputs(root.path(), Second).contains(Folder + u'/' + filename));

        QCOMPARE(store.enqueue(u"move_source"_s, project(store, Other), {{u"source_project"_s, Folder}, {u"destination_project_id"_s, Reading}, {u"destination_revision"_s, 3}}), QString());
        takeFolder(right, left, Folder);
        QCOMPARE(store.receive(catalogue({served(left, 4), served(right, 3)}), store.pending().first()[u"operation_id"_s].toString()), QString());
        QCOMPARE(folders(project(store)), (QStringList{Second, Folder}));
        QCOMPARE(project(store)[u"documents"_s].toArray().size(), 2);
        QVERIFY(bytesOf(project(store)).contains(noteId.toUtf8()));
        QCOMPARE(readFile(root.filePath(Folder + u'/' + filename)), pdf());
    }

    void aNoteMovesOutAndBack()
    {
        // The server plans and applies the move; the second Project gets its first folder by it.
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        const auto start = manifest(), empty = manifest({}, Other, u"Other"_s);
        auto with = start;
        const auto id = declare(with, u"a.md"_s);
        QVERIFY(write(root.filePath(Folder + u"/a.md"_s), "# A note\n"));
        QCOMPARE(store.receive(catalogue({served(with, 1), served(empty, 1)})), QString());
        const auto plan = [&id](const QString &from, const QString &to, const QString &project, int revision) {
            return QJsonObject{{u"document_id"_s, id}, {u"name"_s, u"A note"_s}, {u"plan_digest"_s, QString(64, u'd')},
                {u"source"_s, QJsonObject{{u"folder"_s, from}, {u"path"_s, u"a.md"_s}}},
                {u"destination"_s, QJsonObject{{u"folder"_s, to}, {u"path"_s, u"a.md"_s}, {u"project_id"_s, project}, {u"revision"_s, revision}}},
                {u"files"_s, QJsonArray{QJsonObject{{u"source"_s, u"a.md"_s}, {u"destination"_s, u"a.md"_s}, {u"action"_s, u"move"_s}}}}};
        };
        const auto out = plan(Folder, Destination, Other, 1);
        QString error;
        QVERIFY2(Thoughts::SourceDocumentMove::planBound(out, Folder, {}, {Folder}, &error), qPrintable(error));
        QCOMPARE(store.enqueue(Thoughts::SourceDocumentMove::action, project(store), Thoughts::SourceDocumentMove::operationValues(out, false)), QString());
        QVERIFY(project(store)[u"documents"_s].toArray().isEmpty());
        QCOMPARE(project(store, Other)[u"documents"_s].toArray().size(), 1);

        auto there = manifest({Destination}, Other, u"Other"_s);
        auto documents = with[u"documents"_s].toArray();
        auto document = documents[0].toObject();
        document[u"source"_s] = QJsonObject{{u"folder_id"_s, there[u"source_folders"_s].toArray()[0][u"folder_id"_s]}, {u"path"_s, u"a.md"_s}};
        there[u"documents"_s] = QJsonArray{document};
        QCOMPARE(store.receive(catalogue({served(start, 2), served(there, 2)}), store.pending().first()[u"operation_id"_s].toString()), QString());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), start);
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Other)), there);
        QCOMPARE(project(store, Other)[u"documents"_s].toArray()[0][u"document_id"_s].toString(), id);

        const auto back = plan(Destination, Folder, Reading, 2);
        QVERIFY2(Thoughts::SourceDocumentMove::planBound(back, Destination, {Folder}, {Destination}, &error), qPrintable(error));
        QCOMPARE(store.enqueue(Thoughts::SourceDocumentMove::action, project(store, Other), Thoughts::SourceDocumentMove::operationValues(back, false)), QString());
        there[u"documents"_s] = QJsonArray{};
        QCOMPARE(store.receive(catalogue({served(with, 3), served(there, 3)}), store.pending().first()[u"operation_id"_s].toString()), QString());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), with);
        QCOMPARE(project(store)[u"documents"_s].toArray()[0][u"document_id"_s].toString(), id);
        QVERIFY(project(store, Other)[u"documents"_s].toArray().isEmpty());
        QVERIFY(store.pending().isEmpty());
    }

    void aPlainPdfOfAFolderStaysAnAsset()
    {
        QTemporaryDir root;
        auto value = manifest();
        declare(value, u"a.tex"_s);
        declare(value, u"paper.pdf"_s, 0, sha256Hex(pdf()));
        QCOMPARE(install(root, value), QString());
        QVERIFY(write(root.filePath(Folder + u"/a.tex"_s), R"(\documentclass{article}\usepackage{graphicx}\begin{document}\includegraphics{plot}\end{document})"));
        QVERIFY(write(root.filePath(Folder + u"/paper.pdf"_s), pdf()));
        QVERIFY(write(root.filePath(Folder + u"/plot.pdf"_s), pdf("plot")));
        const auto roles = inputs(root.path(), Folder);
        QCOMPARE(roles.value(Folder + u"/paper.pdf"_s), u"external_pdf"_s);
        QCOMPARE(roles.value(Folder + u"/plot.pdf"_s), u"asset"_s);
    }

    void firstPdfOfAProjectWithoutFolders()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        const auto empty = manifest({});
        QCOMPARE(store.receive(catalogue({served(empty, 1)})), QString());
        QVERIFY(folders(project(store)).isEmpty());
        const auto original = root.filePath(u"downloads/Paper.pdf"_s);
        QVERIFY(write(original, pdf()));
        QCOMPARE(store.importPdf(project(store), original, u"Paper"_s), QString());
        const auto operation = store.pending().first().toObject();
        const auto filename = operation[u"filename"_s].toString();
        const auto waiting = root.filePath(LibraryProjectStore::projectImports() + u'/' + filename);
        QVERIFY(QFileInfo::exists(waiting));
        // The server makes the folder and declares both; here nothing is declared yet, but it is shown.
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), empty);
        QCOMPARE(project(store)[u"documents"_s].toArray().size(), 1);
        QCOMPARE(store.placeWaitingFiles(), QString());
        QVERIFY(QFileInfo::exists(waiting));

        auto value = manifest();
        declare(value, filename, 0, operation[u"sha256"_s].toString());
        QCOMPARE(store.receive(catalogue({served(value, 2)}), operation[u"operation_id"_s].toString()), QString());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), value);
        // Never makes the declared folder itself.
        QCOMPARE(store.placeWaitingFiles(), QString());
        QVERIFY(QFileInfo::exists(waiting));
        QVERIFY(!QFileInfo::exists(root.filePath(Folder)));
        QCOMPARE(files(source(project(store), Folder)), QStringList{filename});
        QVERIFY(write(root.filePath(Folder + u"/.ThoughtIgnore"_s), "tmp/\n"));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QVERIFY(!QFileInfo::exists(waiting));
        QCOMPARE(readFile(root.filePath(Folder + u'/' + filename)), pdf());
    }

    void aWithdrawnFirstImportLeavesNothing()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        const auto empty = manifest({});
        QCOMPARE(store.receive(catalogue({served(empty, 1)})), QString());
        QVERIFY(write(root.filePath(u"downloads/Paper.pdf"_s), pdf()));
        QCOMPARE(store.importPdf(project(store), root.filePath(u"downloads/Paper.pdf"_s), u"Paper"_s), QString());
        const auto operation = store.pending().first().toObject();
        QCOMPARE(store.cancelImport(operation[u"operation_id"_s].toString()), QString());
        QVERIFY(store.pending().isEmpty());
        QVERIFY(!QFileInfo::exists(operation[u"local_path"_s].toString()));
        QVERIFY(project(store)[u"documents"_s].toArray().isEmpty());
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), empty);
    }

    void firstNoteOfAProjectWithoutFolders()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        const auto empty = manifest({});
        QCOMPARE(store.receive(catalogue({served(empty, 1)})), QString());
        const auto waiting = root.filePath(LibraryProjectStore::projectNotes(Reading));
        QVERIFY(write(waiting + u"/first.md"_s, "# First\n\n"));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QCOMPARE(store.pending().size(), 1);
        const auto operation = store.pending().first().toObject();
        QCOMPARE(operation[u"action"_s].toString(), u"add_source_folder"_s);
        QCOMPARE(operation[u"base_revision"_s].toInt(), 1);
        // A second note, and every refresh, wait for the same folder.
        QVERIFY(write(waiting + u"/second.md"_s, "# Second\n\n"));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QCOMPARE(store.pending().size(), 1);

        const auto value = manifest();
        QCOMPARE(store.receive(catalogue({served(value, 2)}), operation[u"operation_id"_s].toString()), QString());
        QCOMPARE(store.placeWaitingFiles(), QString());
        QVERIFY(store.pending().isEmpty());
        QVERIFY(QFileInfo::exists(waiting + u"/first.md"_s));
        QVERIFY(!QFileInfo::exists(root.filePath(Folder)));
        QVERIFY(write(root.filePath(Folder + u"/.ThoughtIgnore"_s), "tmp/\n"));
        QVERIFY(write(root.filePath(Folder + u"/second.md"_s), "from another computer\n"));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QCOMPARE(readFile(root.filePath(Folder + u"/first.md"_s)), QByteArray("# First\n\n"));
        QCOMPARE(readFile(root.filePath(Folder + u"/second.md"_s)), QByteArray("from another computer\n"));
        QCOMPARE(readFile(root.filePath(Folder + u"/second-2.md"_s)), QByteArray("# Second\n\n"));
        QVERIFY(!QFileInfo::exists(waiting));
    }

    void aNoteWaitsForTheFolderAnImportMakes()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        QCOMPARE(store.receive(catalogue({served(manifest({}), 1)})), QString());
        QVERIFY(write(root.filePath(u"downloads/Paper.pdf"_s), pdf()));
        QCOMPARE(store.importPdf(project(store), root.filePath(u"downloads/Paper.pdf"_s), u"Paper"_s), QString());
        QVERIFY(write(root.filePath(LibraryProjectStore::projectNotes(Reading) + u"/first.md"_s), "# First\n\n"));
        QCOMPARE(store.placeWaitingFiles(), QString());
        QCOMPARE(store.pending().size(), 1);
        QCOMPARE(store.pending().first()[u"action"_s].toString(), u"import"_s);
    }

    void refusals()
    {
        QTemporaryDir root;
        const LibraryProjectStore store(root.path());
        const auto value = manifest();
        QCOMPARE(store.receive(catalogue({served(value, 1)})), QString());
        // A declared folder that has not arrived: making it here would look like deleted files.
        QVERIFY(write(root.filePath(u"downloads/Paper.pdf"_s), pdf()));
        QVERIFY(store.importPdf(project(store), root.filePath(u"downloads/Paper.pdf"_s), u"Paper"_s).contains(u"not on this computer yet"_s));
        QVERIFY(!QFileInfo::exists(root.filePath(Folder)));
        QVERIFY(store.pending().isEmpty());
        // The server's catalogue in the other version changes nothing here.
        QTemporaryDir older;
        const auto old = ProjectConfiguration::empty(older.path(), Reading, u"Reading"_s);
        const auto mismatch = store.receive(catalogue({served(old, 2)}));
        QVERIFY2(mismatch.contains(u"another version"_s), qPrintable(mismatch));
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(root.path(), Reading)), value);

        // A folder with imported PDFs fits neither a version 5 Project nor one with the same PDF.
        QTemporaryDir several;
        const LibraryProjectStore projects(several.path());
        auto from = manifest(), same = manifest({Destination}, Other, u"Other"_s);
        declare(from, u"paper.pdf"_s);
        declare(same, u"Paper.pdf"_s);
        const auto plain = ProjectConfiguration::empty(several.path(), u"new:plain"_s, u"Plain"_s);
        QCOMPARE(projects.receive(catalogue({served(from, 1), served(same, 1), served(plain, 1)})), QString());
        const auto move = [&](const QString &destination) {
            return projects.enqueue(u"move_source"_s, project(projects), {{u"source_project"_s, Folder}, {u"destination_project_id"_s, destination}, {u"destination_revision"_s, 1}});
        };
        QVERIFY(move(u"new:plain"_s).contains(u"imported PDFs"_s));
        QVERIFY(move(Other).contains(u"already contains the PDF paper.pdf"_s));
        QVERIFY(projects.pending().isEmpty());

        const LibraryProjectStore olderStore(older.path());
        QCOMPARE(olderStore.receive(catalogue({served(old, 1)})), QString());
        QVERIFY(olderStore.receive(catalogue({served(value, 2)})).contains(u"another version"_s));
        QCOMPARE(ProjectConfiguration::read(ProjectConfiguration::path(older.path(), Reading)), old);
    }

private:
    static QByteArray readFile(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
};

QTEST_GUILESS_MAIN(ProjectManifestV6Test)
#include "projectmanifestv6test.moc"
