// SPDX-License-Identifier: GPL-2.0-or-later
#include "foldermoves.h"

#include "projectconfig.h"
#include "pyerror.h"
#include "pyio.h"
#include "pyops.h"
#include "sha256.h"
#include "sourceapi.h"
#include "sourcemerge.h"
#include "sourceowner.h"
#include "sourcepublisher.h"

namespace Thoughts::Publisher
{
namespace
{
using Py::Json;

const QString LeftoversKey = QStringLiteral("folder_move_leftovers");

Json journalOf(const Py::Path &statePath)
{
    const Py::Path path = statePath.parent() / QStringLiteral("default-folder-moves.json");
    return Py::isFile(path) ? Py::loadsBytes(Py::readBytes(path)) : Json::object();
}

[[noreturn]] void raiseUndone()
{
    Py::raiseValueError(QStringLiteral("the server undid moving this Library's folders, and this computer had already followed; nothing is published until it moves them again"));
}

bool live(const std::optional<Json> &head)
{
    return head && !Py::truthy(Py::get(*head, QStringLiteral("deleted"), Json(false)));
}

Json baseOfHead(const Json &head)
{
    return Json::object({{QStringLiteral("revision"), Py::subscript(head, QStringLiteral("revision"))},
                         {QStringLiteral("sha256"), Py::subscript(head, QStringLiteral("sha256"))},
                         {QStringLiteral("object_sha256"), Py::subscript(head, QStringLiteral("object_sha256"))}});
}

QByteArray objectOf(SourceApi &api, const Json &version)
{
    const QByteArray content = api.download(Py::pythonStr(Py::subscript(version, QStringLiteral("object_sha256"))));
    if (Json(sha256Hex(content)) != Py::subscript(version, QStringLiteral("sha256"))) {
        Py::raiseValueError(QStringLiteral("a source base failed identity verification"));
    }
    return content;
}

// A version 5 configuration as the migration writes it: without its default folder, whose documents
// are in `folder` now, which comes first.
std::optional<QByteArray> inVersion6(const QByteArray &content, const QString &defaultId, const Json &folder)
{
    const std::optional<Json> parsed = Py::loads(content);
    if (!parsed || !parsed->isObject()) {
        return std::nullopt;
    }
    Json value = *parsed;
    value.insert(QStringLiteral("schema_version"), Json(6));
    value.remove(QStringLiteral("default_folder_id"));
    Json folders = Json::array();
    if (folder.isObject()) {
        folders.append(folder);
    }
    for (const Json &item : Py::iterate(Py::get(value, QStringLiteral("source_folders"), Json::array()))) {
        if (Py::get(item, QStringLiteral("folder_id")) != Json(defaultId)
            && !(folder.isObject() && Py::get(item, QStringLiteral("folder_id")) == Py::get(folder, QStringLiteral("folder_id")))) {
            folders.append(item);
        }
    }
    value.insert(QStringLiteral("source_folders"), folders);
    Json documents = Json::array();
    for (Json document : Py::iterate(Py::get(value, QStringLiteral("documents"), Json::array()))) {
        Json source = Py::get(document, QStringLiteral("source"));
        if (folder.isObject() && Py::get(source, QStringLiteral("folder_id")) == Json(defaultId)) {
            source.insert(QStringLiteral("folder_id"), Py::get(folder, QStringLiteral("folder_id")));
            document.insert(QStringLiteral("source"), source);
        }
        documents.append(document);
    }
    value.insert(QStringLiteral("documents"), documents);
    return Py::dumpsFile(value);
}

// The base of a configuration the server never had: only the documents it declares and the
// server's does not are new.
QByteArray withDocumentsOf(const QByteArray &content, const Json &known)
{
    Json value = Py::loadsBytes(content);
    QSet<QString> ids;
    for (const Json &document : Py::iterate(Py::get(known, QStringLiteral("documents"), Json::array()))) {
        ids.insert(Py::get(document, QStringLiteral("document_id")).toString());
    }
    Json documents = Json::array();
    for (const Json &document : Py::iterate(Py::get(value, QStringLiteral("documents"), Json::array()))) {
        if (ids.contains(Py::get(document, QStringLiteral("document_id")).toString())) {
            documents.append(document);
        }
    }
    value.insert(QStringLiteral("documents"), documents);
    for (const QString &field : {QStringLiteral("rendering"), QStringLiteral("document_names")}) {
        Json kept = Json::object();
        for (const auto &[id, entry] : Py::get(value, field, Json::object()).members()) {
            if (ids.contains(id)) {
                kept.insert(id, entry);
            }
        }
        value.insert(field, kept);
    }
    return Py::dumpsFile(value);
}
}

void requireFinishedFolderMoves(const Py::Path &statePath)
{
    const Json journal = journalOf(statePath);
    if (journal.contains(QStringLiteral("run"))) {
        Py::raiseValueError(QStringLiteral("moving the source folders on this computer is unfinished; Sync finishes it before publishing"));
    }
    if (Py::truthy(Py::get(journal, QStringLiteral("undone"), Json(false)))) {
        raiseUndone();
    }
}

void requireFollowedFolderMoves(const Py::Path &statePath, const Json &bases, const SourceHeads &heads)
{
    const auto projectOf = [](const QString &path) {
        return path.mid(SourceOwner::ProjectsPrefix.size(), SourceOwner::HashLength);
    };
    // The version 5 configuration decides: an older file can lie at the version 6 path.
    const auto versionFive = [&heads](const QString &project) {
        const auto manifest = [&](QLatin1StringView segment) {
            return heads.get(SourceOwner::defaultFolder(project, segment) + QStringLiteral("/thoughts-project.json"));
        };
        return live(manifest(SourceOwner::DefaultSegment)) || live(manifest(SourceOwner::LegacyDefaultSegment));
    };
    QSet<QString> known;
    for (const QString &path : bases.isObject() ? bases.keys() : QStringList()) {
        const QString project = projectOf(path);
        if (SourceOwner::isDefaultFolder(SourceOwner::of(path)) && !known.contains(project)) {
            known.insert(project);
            if (!versionFive(project) && live(heads.get(SourceOwner::projectManifest(project)))) {
                Py::raiseValueError(QStringLiteral("the server moved this Library's source folders; Sync the Library to follow, nothing was published"));
            }
        }
    }
    for (const Json &move : Py::iterate(Py::get(journalOf(statePath), QStringLiteral("applied"), Json::array()))) {
        if (versionFive(projectOf(Py::get(move, QStringLiteral("old")).toString()))) {
            raiseUndone();
        }
    }
}

QSet<QString> settleFolderMoves(SourcePublisher &publisher, const SourceHeads &heads, bool installing)
{
    QSet<QString> restored;
    Json leftovers = publisher.state.value(LeftoversKey);
    // An unanswered publication first: its paths are not settled yet.
    if (!leftovers.isObject() || publisher.state.contains(QStringLiteral("pending_publication"))) {
        return restored;
    }
    Json bases = Py::get(publisher.state, QStringLiteral("bases"), Json::object());
    const auto forgetReceipt = [&publisher](const QString &path) {
        Json receipts = publisher.state.value(QStringLiteral("materialized_sources"));
        if (receipts.isObject()) {
            receipts.remove(path);
            publisher.state.insert(QStringLiteral("materialized_sources"), receipts);
        }
    };

    for (const auto &[path, base] : Py::get(leftovers, QStringLiteral("deletions"), Json::object()).members()) {
        const std::optional<Json> head = heads.get(path);
        const Py::Path file = publisher.root / path;
        if (!live(head)) {
            bases.remove(path);
        } else if (!Py::isFile(file)) {
            if (Py::get(*head, QStringLiteral("sha256")) != Py::get(base, QStringLiteral("sha256"))) {
                publisher.report(QStringLiteral("%1 changed on the server after it was deleted here, so it is kept.").arg(path));
                Py::atomicWrite(file, objectOf(publisher.api, *head));
                publisher.recordSupersededBase(path, Py::get(base, QStringLiteral("sha256")).toString());
                restored.insert(path);
            }
            bases.insert(path, baseOfHead(*head));
            forgetReceipt(path);
        }
    }

    Json configurations = Json::object();
    for (const auto &[path, edit] : Py::get(leftovers, QStringLiteral("configurations"), Json::object()).members()) {
        const std::optional<Json> head = heads.get(path);
        const Py::Path file = publisher.root / path;
        const Py::Path copy(Py::get(edit, QStringLiteral("file")).toString());
        if (!live(head) || !Py::isFile(copy)) {
            continue;
        }
        const Json known = Py::get(bases, path);
        const Json local = Py::isFile(file) ? Json(sha256Hex(Py::readBytes(file))) : Json();
        if (local != Py::get(*head, QStringLiteral("sha256")) && !(known.isObject() && local == Py::get(known, QStringLiteral("sha256")))) {
            configurations.insert(path, edit); // the version 6 file has unsent changes: they go first
            continue;
        }
        const QByteArray current = objectOf(publisher.api, *head);
        const Json value = Py::loadsBytes(current);
        const Json newFolder = Py::get(edit, QStringLiteral("new"));
        Json folder;
        for (const Json &item : Py::iterate(Py::get(value, QStringLiteral("source_folders"), Json::array()))) {
            // Without one of its own, the Project's first folder takes the documents.
            if (!folder.isObject() && (!Py::truthy(newFolder) || Py::get(item, QStringLiteral("path")) == newFolder)) {
                folder = item;
            }
        }
        if (!folder.isObject() && !Py::truthy(newFolder)) {
            configurations.insert(path, edit); // the documents wait for the folder, as their files do
            continue;
        }
        const std::optional<Json> version5 = Py::loads(Py::readBytes(copy));
        const QString defaultId = version5 ? Py::get(*version5, QStringLiteral("default_folder_id")).toString() : QString();
        const Json base = Py::get(edit, QStringLiteral("base"));
        const std::optional<QByteArray> edited = inVersion6(Py::readBytes(copy), defaultId, folder);
        const std::optional<QByteArray> before = base.isObject() ? inVersion6(objectOf(publisher.api, base), defaultId, folder) : edited ? std::optional(withDocumentsOf(*edited, value)) : std::nullopt;
        const std::optional<QByteArray> merged = before && edited ? mergeManifest(path, *before, current, *edited) : std::nullopt;
        if (!merged) {
            publisher.report(QStringLiteral("The Project settings changed here (%1) could not be joined with the server's, which are used.").arg(copy.str()));
            continue;
        }
        if (*merged != current) {
            Py::atomicWrite(file, *merged);
            bases.insert(path, baseOfHead(*head));
            forgetReceipt(path);
        }
    }

    Json copies = Json::array();
    QSet<QString> taken;
    const Json conflicts = Py::get(publisher.state, QStringLiteral("conflicts"), Json::object());
    const Json applies = Py::get(publisher.state, QStringLiteral("pending_source_applies"), Json::object());
    for (const Json &entry : Py::iterate(Py::get(leftovers, QStringLiteral("copies"), Json::array()))) {
        const QString path = Py::get(entry, QStringLiteral("path")).toString();
        const Py::Path file = publisher.root / path;
        const Py::Path copy(Py::get(entry, QStringLiteral("file")).toString());
        const std::optional<Json> head = heads.get(path);
        const Json known = Py::get(bases, path);
        const Json headSha = live(head) ? Py::get(*head, QStringLiteral("sha256")) : Json();
        const Json local = Py::isFile(file) ? Json(sha256Hex(Py::readBytes(file))) : Json();
        const Json replaces = Py::get(entry, QStringLiteral("replaces"));
        if (installing && Py::isFile(copy) && replaces.isString() && local == Json(sha256Hex(Py::readBytes(copy)))) {
            taken.insert(path); // in place already: an earlier run stopped right after it
            continue;
        }
        // The other copy is with the server, and the file holds what came of it. Its base is this
        // copy's already if an earlier run stopped in between.
        const bool sent = installing && !taken.contains(path) && !conflicts.contains(path) && !applies.contains(path) && known.isObject() && local.isString() && local == headSha
            && (local == Py::get(known, QStringLiteral("sha256")) || local == replaces);
        if (!sent || !Py::isFile(copy)) {
            copies.append(entry);
            continue;
        }
        taken.insert(path);
        const QByteArray content = Py::readBytes(copy);
        if (Json(sha256Hex(content)) == headSha) {
            continue;
        }
        const Json base = Py::get(entry, QStringLiteral("base"));
        if (base.isObject()) {
            bases.insert(path, base);
        } else {
            bases.remove(path);
        }
        forgetReceipt(path);
        // Its base first: with the other one's, this copy would replace that one's changes.
        Json placing = entry;
        placing.insert(QStringLiteral("replaces"), headSha);
        Json all = Json::array();
        for (const Json &other : Py::iterate(Py::get(leftovers, QStringLiteral("copies"), Json::array()))) {
            all.append(other == entry ? placing : other);
        }
        leftovers.insert(QStringLiteral("copies"), all);
        publisher.state.insert(LeftoversKey, leftovers);
        publisher.state.insert(QStringLiteral("bases"), bases);
        publisher.writeState();
        Py::atomicWrite(file, content);
        publisher.report(QStringLiteral("The second edited copy of %1 is sent now.").arg(path));
    }

    publisher.state.insert(QStringLiteral("bases"), bases);
    if (copies.size() > 0 || configurations.size() > 0) {
        publisher.state.insert(LeftoversKey, Json::object({{QStringLiteral("copies"), copies}, {QStringLiteral("configurations"), configurations}, {QStringLiteral("deletions"), Json::object()}}));
    } else {
        publisher.state.remove(LeftoversKey);
    }
    publisher.writeState();
    return restored;
}

}
