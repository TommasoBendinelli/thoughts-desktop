// SPDX-License-Identifier: GPL-2.0-or-later
// What the app does with an answer of GET or POST /v1/library/projects, for
// tools/publisher/tests/folder_moves_server.py:
//   foldermovescheck <docs> <state> <data> <answer.json> [<acknowledged operation>]
//   foldermovescheck <docs> create|import <project id> <name or PDF>
//   foldermovescheck <docs> refused <operation>
#include "../part/foldermovemigration.h"
#include "../part/libraryprojectstore.h"
#include "../part/sourcefoldermigration.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QStandardPaths>

#include <cstdio>

using namespace Thoughts;

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QStringList arguments = application.arguments();
    const LibraryProjectStore store(arguments.at(1));
    QJsonObject result;
    if (arguments.at(2) == QLatin1String("refused")) {
        result.insert(QStringLiteral("error"), store.dropPending(arguments.at(3)));
    } else if (arguments.at(2) == QLatin1String("create") || arguments.at(2) == QLatin1String("import")) {
        const QJsonObject project{{QStringLiteral("id"), arguments.at(3)}, {QStringLiteral("revision"), 0}};
        result.insert(QStringLiteral("error"), arguments.at(2) == QLatin1String("create") ? store.enqueue(QStringLiteral("create"), project, {{QStringLiteral("name"), arguments.at(4)}})
                                                                                         : store.importPdf(project, arguments.at(4), QStringLiteral("paper")));
    } else {
        QFile answer(arguments.at(4));
        const QJsonObject snapshot = answer.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(answer.readAll()).object() : QJsonObject();
        FolderMoveMigration migration({arguments.at(1), arguments.at(2), arguments.at(3), arguments.at(3)});
        const auto check = migration.check(snapshot);
        result.insert(QStringLiteral("check"), check == FolderMoveMigration::Check::Follow ? QStringLiteral("follow") : check == FolderMoveMigration::Check::Undone ? QStringLiteral("undone") : QStringLiteral("nothing"));
        if (check == FolderMoveMigration::Check::Undone) {
            result.insert(QStringLiteral("unsent"), QJsonArray::fromStringList(migration.unsentEdits()));
        } else {
            const auto run = migration.run(snapshot);
            result.insert(QStringLiteral("error"), run.success ? QString() : run.error + QLatin1Char(' ') + run.details);
            result.insert(QStringLiteral("backup"), run.backup);
            QString error = run.success ? store.receive(snapshot, arguments.value(5)) : QString();
            if (error.isEmpty() && run.success) {
                error = store.placeWaitingFiles();
            }
            if (!error.isEmpty()) {
                result.insert(QStringLiteral("error"), error);
            }
            result.insert(QStringLiteral("left"), migration.leftForPublisher());
        }
    }
    result.insert(QStringLiteral("pending"), store.pending());
    std::puts(QJsonDocument(result).toJson().constData());
    return result.value(QStringLiteral("error")).toString().isEmpty() ? 0 : 1;
}
