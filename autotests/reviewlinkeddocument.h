/* SPDX-License-Identifier: GPL-2.0-or-later */
// A source-linked PDF for review tests (reviewstoretest, reviewcardeditortest).
#pragma once

#include "../shell/reviewdocumenttools.h"
#include <KZip>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>

namespace ReviewTestFixtures
{
inline bool writeFixtureObject(const QString &path, const QJsonObject &object)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(object).toJson(QJsonDocument::Compact)) > 0;
}

// A built TeX document as Sync installs it: a PDF whose pages show the given lines, its source,
// and a verified source bundle whose reverse-SyncTeX lookup maps each drawn line to its source
// line (0: drawn content that maps to no authored line, such as a generated table).
struct LinkedDocument {
    struct Line { QString text; int sourceLine = 0; double baseline = 0; };
    QString root, pdfPath, bundle, sourceId, sourcePath, pdfSha;
    // More rows for a page's reverse-SyncTeX lookup (1-based page), "%SOURCE%" standing for the source:
    // the marks TeX records between words ("x"), which the line boxes alone do not give.
    QMap<int, QString> extraLookupRows;
    QByteArray source;
    QVariantMap document;
    bool build(const QString &directory, const QByteArray &sourceText, const QList<QList<Line>> &pages,
               const QList<QPair<int, QRectF>> &drawings = {}, const QByteArray &builtSource = {})
    {
        root = directory;
        pdfPath = QDir(root).filePath(QStringLiteral("current_pdfs/paper.pdf"));
        bundle = QDir(root).filePath(QStringLiteral("bundle"));
        sourceId = QStringLiteral("docs-test/tex/source/main.tex");
        sourcePath = QDir(root).filePath(sourceId);
        source = sourceText;
        if (!QDir().mkpath(QFileInfo(pdfPath).absolutePath())) return false;
        {
            QPdfWriter writer(pdfPath);
            writer.setResolution(72);
            writer.setPageSize(QPageSize(QPageSize::A4));
            writer.setPageMargins(QMarginsF(0, 0, 0, 0));
            QPainter painter(&writer);
            for (int page = 0; page < pages.size(); ++page) {
                if (page) writer.newPage();
                for (const auto &line : pages[page]) painter.drawText(QPointF(30, line.baseline), line.text);
                for (const auto &drawing : drawings)
                    if (drawing.first == page + 1) painter.drawRect(drawing.second);
            }
        }
        const auto put = [](const QString &path, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        };
        const auto digest = [](const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); };
        if (!put(sourcePath, source)) return false;
        const QByteArray built = builtSource.isEmpty() ? source : builtSource;
        const QString sourceSha = digest(built);
        const QString lookupPath = QDir(root).filePath(QStringLiteral("lookup.zip"));
        {
            KZip zip(lookupPath);
            if (!zip.open(QIODevice::WriteOnly)) return false;
            zip.writeFile(QStringLiteral("format.json"), QByteArrayLiteral("{\"schema_version\":1,\"format\":\"thoughts-reverse-synctex\"}"));
            for (int page = 0; page < pages.size(); ++page) {
                QString entries;
                for (const auto &line : pages[page]) {
                    if (line.sourceLine > 0)
                        entries += QStringLiteral("h\t%1\t%2\t0\t%3\t600\t14\t4\n").arg(sourceId).arg(line.sourceLine).arg(line.baseline);
                }
                entries += QString(extraLookupRows.value(page + 1)).replace(QStringLiteral("%SOURCE%"), sourceId);
                zip.writeFile(QStringLiteral("pages/%1.tsv").arg(page + 1), entries.toUtf8());
            }
            if (!zip.close()) return false;
        }
        QFile lookup(lookupPath);
        if (!lookup.open(QIODevice::ReadOnly)) return false;
        const auto lookupBytes = lookup.readAll();
        const auto lookupSha = digest(lookupBytes);
        QFile pdf(pdfPath);
        if (!pdf.open(QIODevice::ReadOnly)) return false;
        pdfSha = digest(pdf.readAll());
        if (!put(bundle + QStringLiteral("/objects/") + sourceSha, built) || !put(bundle + QStringLiteral("/objects/") + lookupSha, lookupBytes)) return false;
        const QJsonObject segment {{QStringLiteral("start_page"), 1}, {QStringLiteral("page_count"), int(pages.size())},
            {QStringLiteral("source_available"), true}, {QStringLiteral("lookup_format"), QStringLiteral("thoughts-reverse-synctex-v1")},
            {QStringLiteral("lookup_object"), lookupSha}, {QStringLiteral("lookup_sha256"), lookupSha},
            {QStringLiteral("inputs"), QJsonArray{QJsonObject{{QStringLiteral("synctex_path"), sourceId}, {QStringLiteral("source_file"), sourceId}, {QStringLiteral("source_sha256"), sourceSha}}}}};
        const QJsonObject manifest {{QStringLiteral("schema_version"), 1}, {QStringLiteral("kind"), QStringLiteral("thoughts-document-source-artifact")},
            {QStringLiteral("filename"), QStringLiteral("paper.pdf")},
            {QStringLiteral("pdf"), QJsonObject{{QStringLiteral("filename"), QStringLiteral("paper.pdf")}, {QStringLiteral("pdf_sha256"), pdfSha},
                {QStringLiteral("page_count"), int(pages.size())}, {QStringLiteral("project"), QStringLiteral("docs-test")}, {QStringLiteral("segments"), QJsonArray{segment}}}},
            {QStringLiteral("sources"), QJsonArray{QJsonObject{{QStringLiteral("path"), sourceId}, {QStringLiteral("sha256"), sourceSha}, {QStringLiteral("object"), sourceSha}}}}};
        const auto artifact = QJsonDocument(manifest).toJson();
        const auto artifactSha = digest(artifact);
        if (!put(bundle + QStringLiteral("/objects/") + artifactSha, artifact)) return false;
        if (!writeFixtureObject(bundle + QStringLiteral("/documents/paper.pdf.json"), {{QStringLiteral("artifact_sha256"), artifactSha}, {QStringLiteral("schema_version"), 1},
                {QStringLiteral("kind"), QStringLiteral("thoughts-document-source-artifact-pointer")}, {QStringLiteral("filename"), QStringLiteral("paper.pdf")},
                {QStringLiteral("pdf_sha256"), pdfSha}})) return false;
        document = Thoughts::prepareBasicReviewCards(pdfPath);
        document.insert(QStringLiteral("source_bundle_root"), bundle);
        return document.value(QStringLiteral("pdf_sha256")).toString() == pdfSha;
    }
    // A band around the line drawn at @p baseline, normalized to an A4 page.
    static QRectF band(double baseline, double left = 0.0, double right = 1.0)
    {
        return QRectF(QPointF(left, (baseline - 18) / 842.0), QPointF(right, (baseline + 8) / 842.0));
    }
    QByteArray current() const
    {
        QFile f(sourcePath);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }
};
}
