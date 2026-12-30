// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QString>

namespace Thoughts
{
// A native, absolute path for a Windows file call: from MAX_PATH on it needs the \\?\ prefix (Qt adds it by itself).
inline QString extendedLengthPath(const QString &path)
{
    const bool share = path.startsWith(QLatin1String("\\\\"));
    const bool drive = path.size() > 2 && path.at(1) == QLatin1Char(':') && path.at(2) == QLatin1Char('\\');
    // Folders have the lower limit: MAX_PATH less an 8.3 name.
    if (path.size() < 248 || !(share || drive) || path.startsWith(QLatin1String("\\\\?\\")) || path.startsWith(QLatin1String("\\\\.\\"))) {
        return path;
    }
    return (share ? QStringLiteral("\\\\?\\UNC\\") : QStringLiteral("\\\\?\\")) + path.mid(share ? 2 : 0);
}
}
