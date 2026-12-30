// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "pyfs.h"
#include "pyjson.h"

#include <QSet>
#include <QString>

// The publisher's part of the migration to one kind of folder (part/foldermovemigration.h): the
// app moves the files and rewrites the state; what needs the server is settled here.
namespace Thoughts::Publisher
{
class SourceHeads;
class SourcePublisher;

// Raises while the app has not finished moving this computer's files, and after the server took
// back a move this computer has followed.
void requireFinishedFolderMoves(const Py::Path &statePath);

// The same, seen from the server's source tree: it moved the files of a Project whose bases here
// still name the old folder, or it moved files back.
void requireFollowedFolderMoves(const Py::Path &statePath, const Py::Json &bases, const SourceHeads &heads);

// state["folder_move_leftovers"]: a deletion made before the move goes to the new path if the file
// has not changed there, else the file comes back; a change of a version 5 configuration is made
// again on version 6; of a file edited in both folders the second copy takes the file's place, with
// its own base, once the first one is with the server. Only when installing, which merges the two:
// a publication takes the server's merge for the file's base. Returns the paths that came back.
QSet<QString> settleFolderMoves(SourcePublisher &publisher, const SourceHeads &heads, bool installing);

}
