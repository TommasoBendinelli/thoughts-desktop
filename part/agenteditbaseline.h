// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace Thoughts
{
// Local-only hint for the next Send to Agent. Never store source text or put
// this in the synchronization journal. Call after every file was committed,
// with the source locks held. Failure must not change the review outcome.
inline void rememberAcceptedLines(const QString &root, const QString &path, const QByteArray &after)
{
    const auto sha = [](const QByteArray &data) {
        return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    };
    const auto relative = QDir(QFileInfo(root).canonicalFilePath()).relativeFilePath(QFileInfo(path).canonicalFilePath());
    const auto folder = QDir(root).filePath(QStringLiteral(".runtime/agent-baselines"));
    if (relative.isEmpty() || relative.startsWith(QStringLiteral("../")) || QDir::isAbsolutePath(relative)
        || !QDir().mkpath(folder)) return;
    const auto target = QDir(folder).filePath(sha(relative.toUtf8()) + QStringLiteral(".json"));
    if (after.size() > 4 * 1024 * 1024 || after.count('\n') >= 50000) {
        QFile::remove(target);
        return;
    }
    QJsonArray lines;
    for (auto line : after.split('\n')) {
        if (line.endsWith('\r')) line.chop(1);
        lines.append(sha(line));
    }
    const auto data = QJsonDocument(QJsonObject{
        {QStringLiteral("v"), 1}, {QStringLiteral("accepted_at"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {QStringLiteral("sha256"), sha(after)}, {QStringLiteral("lines"), lines}
    }).toJson(QJsonDocument::Compact);
    QSaveFile file(target);
    if (file.open(QIODevice::WriteOnly) && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
        && file.write(data) == data.size() && file.commit()) return;
    QFile::remove(target);
}
} // namespace Thoughts
