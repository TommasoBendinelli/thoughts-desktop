// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>

namespace Thoughts
{
// What Thoughts tells the server it understands (docs/one-folder-kind.md of the
// server, "Device report"): sent by every SyncClient and by the publisher. The
// server keeps the last list of each device, so all of them send this one.
inline QByteArray clientCapabilities()
{
    return QByteArrayLiteral("project_manifest_v6,project_manifest_v6_migration");
}
}
