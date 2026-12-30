// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "pyfs.h"
#include "pyjson.h"

#include <QList>
#include <QSet>
#include <QString>

#include <optional>

// Project configurations (thoughts_server.project_configuration): one
// thoughts-project.json per Project under .thoughts/projects, binding docs-*
// folders and documents by UUID. A version 5 one lives in the Project's default
// folder; a version 6 Project has none, and its manifest lies in no folder.
namespace Thoughts::Publisher
{

using Py::Json;
using Py::Path;

// A Project's default folder is .thoughts/projects/<sha256(id)>/default, or
// .../documents before the 2026-10-17 rename; either spelling is valid.
bool isDefaultFolderOf(const QString &location, const QString &projectId);
bool isOneFolderKind(const Json &value);
// Where a validated configuration lives: version 5 inside its default folder.
QString manifestPathOf(const Json &value);
bool isManifestPath(const QString &path);
// Whether content is a Project manifest of the version that does not live at path.
bool holdsOtherVersion(const QString &path, const QByteArray &content);

// The configurations under root, sorted as pathlib sorts them (or in
// directory order, as an unsorted glob yields them). A Project with a version
// 5 and a version 6 configuration raises ValueError.
QList<Path> configurationPaths(const Path &root, bool sorted = true);
// validate(value): raises ValueError with Python's message.
void validateConfiguration(const Json &value);
// read(path): symlink and location checks, then validate.
Json readConfiguration(const Path &path);

struct Configuration {
    Path path;
    Json value;
};
// find(root, owner): the configuration that lists owner as a source folder.
std::optional<Configuration> findConfiguration(const Path &root, const QString &owner);
// project_manifest.location(project)
std::optional<Path> configurationLocation(const Path &project);
// selected_source_folders(value): folders with selected LaTeX or Markdown documents.
QStringList selectedSourceFolders(const Json &value);
// The PDFs imported into the version 6 Project that owns a folder, as docs-root
// paths (docs-<name>/<file>.pdf); empty for version 5. Only the manifest tells
// them from other PDFs there.
QSet<QString> folderPdfs(const Path &project);
// projection(value, owner): the per-folder v4 view.
Json projection(const Json &value, const QString &owner);

}
