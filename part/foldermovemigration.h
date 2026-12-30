// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "sourcefoldermigration.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <functional>

namespace Thoughts
{
// One entry of the server's `default_folder_moves` (GET library/projects): the files of a version 5
// Project's default folder moved into one of its docs-* folders, and the Project became version 6.
// A folder can have two entries: the first without a new folder, a later one with it.
struct FolderMove {
    QString migrationId; // empty: a Project made here while offline, which the server made version 6
    QString projectId;
    QString folderId; // the version 5 default_folder_id
    QString oldFolder; // .thoughts/projects/<hash>/default
    QString newFolder; // docs-<slug>-<hex>, or empty: only a configuration was there
};

// This computer's side of the migration to one kind of folder (docs/one-folder-kind.md of the server,
// "What a client does"). Unlike SourceFolderMigration it moves files into a folder that has files of
// its own. For each entry not applied yet, before any source is read or sent:
//
//  1. a copy of every file it changes goes to <state root>/folder-move-backups/<time>, and the journal
//     (default-folder-moves.json in the state directory) records the entries and that copy;
//  2. the files move, both spellings of the old folder; of a file in both folders the copy with
//     unsent edits stays, with the base they were made on. With edits in both, the old folder's
//     waits in the state directory until the publisher has sent the other one;
//  3. the server's version 6 configuration replaces the version 5 one, and the queued Project
//     changes are made again on it;
//  4. rule P rewrites every stored path (SourceFolderMigration::rewriteState);
//  5. the entries are recorded as applied, by migration_id and old folder together.
//
// A Project made on this computer before it knew of the migration has no entry: the server's answer
// to its creation is a version 6 Project without folders. It is followed the same way.
//
// Every step can be repeated: an interrupted run continues from its journal, and the publisher
// refuses to run meanwhile. What needs the server (a queued deletion, an edited version 5
// configuration, a second edited copy) is left to the publisher: SourcePublisher::settleFolderMoves.
class FolderMoveMigration
{
public:
    using Paths = SourceFolderMigration::Paths;
    struct Result {
        bool success = true;
        bool migrated = false;
        QString error;
        QString details;
        QString backup; // the folder with this computer's copy from before
        SourceFolderRenames renames;
    };
    enum class Check {
        Nothing,
        Follow, // entries to apply
        Undone, // the server took back entries this computer has applied, or moved the folder elsewhere
    };

    explicit FolderMoveMigration(Paths paths);

    static QList<FolderMove> movesFrom(const QJsonObject &librarySnapshot);
    QString journalPath() const;
    QJsonObject journal() const;
    bool interrupted() const;
    // Some entry was applied: each library-projects answer must still have it.
    bool followed() const;
    bool undone() const;
    // Undone, and the server has since moved a folder elsewhere than this computer's files went:
    // they cannot be told apart from the other files there, so only a fresh copy helps.
    bool movedElsewhere() const;
    // The publisher has something left to settle: the installer runs also when no source changed.
    bool leftForPublisher() const;
    // Sources with changes the server does not have; to be saved before a fresh copy of the Library.
    QStringList unsentEdits() const;
    // For every library-projects answer, before anything of it is used. Records Undone for the publisher.
    Check check(const QJsonObject &librarySnapshot);
    // Applies the entries of librarySnapshot that check() found, or finishes an interrupted run.
    Result run(const QJsonObject &librarySnapshot = {});

    // For tests: called before each step; false stops there, as a crash would.
    std::function<bool(const QString &step)> checkpoint;
    // For tests: whether a program has the file open so that Windows could not move it.
    std::function<bool(const QString &path)> inUse;

private:
    QList<FolderMove> pending(const QJsonObject &librarySnapshot) const;
    bool writeJournal(const QJsonObject &value) const;

    Paths m_paths;
};

}
