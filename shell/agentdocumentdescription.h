// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../part/projectconfiguration.h"
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QPair>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>
#include <QSysInfo>
#include <QUrl>

namespace Thoughts
{
// The Library project and document whose PDF (or attachment) is @p filename; empty if none.
inline QPair<QJsonObject, QJsonObject> agentProjectDocument(const QJsonArray &projects, const QString &filename)
{
    for (const auto &projectValue : projects) {
        const auto candidate = projectValue.toObject();
        for (const auto &documentValue : candidate.value(QStringLiteral("documents")).toArray()) {
            const auto entry = documentValue.toObject();
            if (entry.value(QStringLiteral("filename")).toString() == filename
                || entry.value(QStringLiteral("attachment_filename")).toString() == filename)
                return {candidate, entry};
        }
    }
    return {};
}

// "LaTeX" or "Markdown" for a source path, else empty.
inline QString agentSourceFormat(const QString &source)
{
    const QString suffix = QFileInfo(source).suffix().toLower();
    return suffix == QLatin1String("tex") ? QStringLiteral("LaTeX")
        : (suffix == QLatin1String("md") || suffix == QLatin1String("markdown")) ? QStringLiteral("Markdown") : QString();
}

// The document's placeholders for the review card prompts (agentprompts.h): document_name,
// project, source, source_name, source_format, pdf, project_file, document_id. The same
// values the lines of agentDocumentDescription below show.
inline QHash<QString, QString> agentDocumentFields(const QString &docsRoot, const QJsonArray &projects, const QString &pdfPath, const QString &documentName)
{
    const QString filename = QFileInfo(pdfPath).fileName();
    const auto [project, document] = agentProjectDocument(projects, filename);
    QHash<QString, QString> fields;
    fields.insert(QStringLiteral("document_name"), documentName.isEmpty() ? filename : documentName);
    fields.insert(QStringLiteral("project"), project.value(QStringLiteral("name")).toString().trimmed());
    const QString source = document.value(QStringLiteral("source_file")).toString();
    if (!source.isEmpty()) {
        fields.insert(QStringLiteral("source"), QDir(docsRoot).filePath(source));
        fields.insert(QStringLiteral("source_name"), QFileInfo(source).fileName());
        const QString format = agentSourceFormat(source);
        // Another kind of source still names its format, so its Source line stays.
        fields.insert(QStringLiteral("source_format"), format.isEmpty() ? QFileInfo(source).suffix() : format);
    }
    fields.insert(QStringLiteral("pdf"), pdfPath);
    const QString projectId = project.value(QStringLiteral("id")).toString();
    if (!projectId.isEmpty()) {
        const QString configuration = ProjectConfiguration::path(docsRoot, projectId);
        if (QFileInfo::exists(configuration)) fields.insert(QStringLiteral("project_file"), configuration);
    }
    fields.insert(QStringLiteral("document_id"), document.value(QStringLiteral("document_id")).toString());
    return fields;
}

// "Copy for agent": what a coding agent needs to find the document a reader
// tab shows, as plain text to paste into Codex or Claude.
inline QString agentDocumentDescription(const QString &docsRoot, const QJsonArray &projects, const QString &pdfPath, const QString &documentName,
                                        const QString &selectedText)
{
    const QString filename = QFileInfo(pdfPath).fileName();
    const auto [project, document] = agentProjectDocument(projects, filename);

    QStringList lines {QStringLiteral("Thoughts document: \"%1\"").arg(documentName.isEmpty() ? filename : documentName)};
    const QString projectName = project.value(QStringLiteral("name")).toString().trimmed();
    if (!projectName.isEmpty()) lines.append(QStringLiteral("Project: %1").arg(projectName));
    const QString source = document.value(QStringLiteral("source_file")).toString();
    if (!source.isEmpty()) {
        const QString format = agentSourceFormat(source);
        lines.append(QStringLiteral("Source: %1%2").arg(QDir(docsRoot).filePath(source), format.isEmpty() ? QString() : QStringLiteral("  (%1)").arg(format)));
        // Proposals let the user accept or reject each change in Thoughts.
        lines.append(QStringLiteral("To change the text, create proposals with the Thoughts create_proposals tool (several edits at once) or "
                                    "`thoughtsctl create-proposals`; don't edit the source directly unless asked, and never edit the PDF."));
    }
    // The page on screen is left out: the user asked for the text without it (12 Nov).
    lines.append(QStringLiteral("Built PDF: %1").arg(pdfPath));
    const QString projectId = project.value(QStringLiteral("id")).toString();
    if (!projectId.isEmpty()) {
        const QString configuration = ProjectConfiguration::path(docsRoot, projectId);
        if (QFileInfo::exists(configuration)) lines.append(QStringLiteral("Project file: %1").arg(configuration));
    }
    const QString documentId = document.value(QStringLiteral("document_id")).toString();
    if (!documentId.isEmpty()) lines.append(QStringLiteral("Document ID: %1").arg(documentId));
    QString selection = selectedText;
    selection.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    selection = selection.trimmed();
    if (!selection.isEmpty()) lines.append(QStringLiteral("Selected text: \"%1\"").arg(selection));
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

// Ask Agent (a question on a passage; questions are asked, never kept, since 27 Nov 2026): after
// the document's description (and an HTML page's), the passage, the question as typed and what to
// do with it. @p page is the PDF page of the passage (0: an HTML page's passage). A long passage
// is cut to its first 600 characters.
inline QString agentQuestionText(const QString &description, int page, const QString &quote, const QString &question)
{
    QString passage = quote;
    passage.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    passage = passage.trimmed();
    if (passage.size() > 600) passage = passage.left(600).trimmed() + QStringLiteral("…");
    QStringList lines;
    lines.append(page > 0 ? QStringLiteral("My question (page %1) about \"%2\":").arg(page).arg(passage) : QStringLiteral("My question about \"%1\":").arg(passage));
    lines.append(question.trimmed());
    lines.append(QStringLiteral("Answer my question with an agent note on this document. It is a question, not a change request: make no proposals unless I ask."));
    return description + lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

// Where a live page's site runs, as far as its address tells (15 Dec 2026), and how to find the
// folder that serves it there: a machine of the tailnet (<machine>.<tailnet>.ts.net), the computer
// the text was copied on (localhost), or another host. The Library keeps only the address.
inline QString agentLivePageSiteLocation(const QUrl &address)
{
    const QString host = address.host().toLower();
    const int port = address.port(address.scheme() == QLatin1String("https") ? 443 : 80);
    if (host.endsWith(QLatin1String(".ts.net"))) {
        const QString machine = host.section(QLatin1Char('.'), 0, 0);
        return QStringLiteral("Where the site runs: the tailnet machine \"%1\", port %2. Its files are on that machine: `tailscale serve status` there names the "
                              "local port behind port %2, `ss -ltnp 'sport = :<local port>'` the process serving it, and that process's command line "
                              "(/proc/<pid>/cmdline) or working directory is the site's folder. If that process is a tunnel (ssh -L), follow it to the machine and "
                              "port it forwards to.")
            .arg(machine)
            .arg(port);
    }
    if (host == QLatin1String("localhost") || host == QLatin1String("127.0.0.1") || host == QLatin1String("::1")) {
        return QStringLiteral("Where the site runs: the computer this was copied on (%1), port %2: `lsof -nP -iTCP:%2 -sTCP:LISTEN` there names the process "
                              "serving it, and its command line or working directory is the site's folder.")
            .arg(QSysInfo::machineHostName())
            .arg(port);
    }
    return QStringLiteral("Where the site runs: %1, port %2. Find the process that serves this address on that machine: its command line or working "
                          "directory is the site's folder.")
        .arg(host)
        .arg(port);
}

// Copy > For agent on a live page (15 Dec 2026): what the page is and where its site runs, then
// the rules for changing it: build on the site as it is, keep it at its address, never overwrite
// another agent's work. @p stubPath is the page's file in the Library, which only names the address.
inline QString agentLivePageWorkBrief(const QString &title, const QUrl &address, const QString &thoughtsLink, const QString &stubPath, const QString &projectName)
{
    const QString shown = address.toString(QUrl::FullyEncoded);
    QStringList lines{QStringLiteral("Live web page in my Thoughts Library: \"%1\"").arg(title.isEmpty() ? address.host() : title)};
    if (!projectName.isEmpty()) lines.append(QStringLiteral("Project: %1").arg(projectName));
    lines.append(QStringLiteral("Address: %1").arg(shown));
    if (!thoughtsLink.isEmpty()) lines.append(QStringLiteral("In Thoughts Web: %1").arg(thoughtsLink));
    if (!stubPath.isEmpty())
        lines.append(QStringLiteral("Library entry: %1 (a stub that only names the address; what the page shows comes from the site)").arg(stubPath));
    lines.append(agentLivePageSiteLocation(address));
    lines.append(QString());
    lines.append(QStringLiteral("Working on this page:"));
    lines.append(QStringLiteral("- Build on the site as it is now: change the files that serve this address. Don't start a new site, port or address for it, "
                                "and keep everything it shows today working."));
    lines.append(QStringLiteral("- Other agents may be changing the same site. Before you edit, look for changes you did not make (git status and git log "
                                "if the folder is a repository, else the files' modification times) and keep them. Read a file again right before you "
                                "write it and change only the parts you need; never rewrite a whole file from an older copy."));
    lines.append(QStringLiteral("- Never overwrite, revert or delete work you did not make. If another change is half done in a file you need, ask me first."));
    lines.append(QStringLiteral("- If the folder is a git repository, commit each change you make, and only yours, with a message saying what changed."));
    lines.append(QStringLiteral("- Keep it served at this address: the Thoughts page points there. If the server has to restart, start it again the way it "
                                "runs now (same command, same port)."));
    lines.append(QStringLiteral("- Don't make the Library page a snapshot or an embedded page (Take Snapshot, add_html_page with replace) unless I ask: "
                                "that ends the live page."));
    lines.append(QStringLiteral("- After a change, load the address and check that it answers and shows the change, then tell me what changed."));
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

// "Copy for agent" on a web tab, after the description of the document whose link opened it: the
// web page (its title, its address now) and the text selected in it. Its feedback names its
// address as its page path.
inline QString agentWebPageDescription(const QString &title, const QString &address, const QString &selectedText)
{
    QStringList lines{QStringLiteral("Web page: \"%1\"").arg(title.isEmpty() ? QUrl(address).host() : title)};
    lines.append(QStringLiteral("Address: %1 (a link of the document opened it in Thoughts; loaded from the network on this device, not kept in the Library)").arg(address));
    QString selection = selectedText;
    selection.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    selection = selection.trimmed();
    if (!selection.isEmpty()) lines.append(QStringLiteral("Selected text: \"%1\"").arg(selection));
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

// "Copy for agent" on an HTML page's tab, after its document's description: the page (its title,
// its source in the Library, the part of it on screen) and the text selected in it. A live page
// (thoughts-server protocol/html-live-pages.md, @p liveAddress) says so and gives its address: what
// it shows comes from there, and its source is only the stub that names it.
inline QString agentHtmlPageDescription(const QString &docsRoot, const QString &path, const QString &title, const QString &hash, const QString &selectedText,
                                        const QString &liveAddress = QString())
{
    QStringList lines{QStringLiteral("HTML page: \"%1\"").arg(title.isEmpty() ? QFileInfo(path).fileName() : title)};
    if (!liveAddress.isEmpty()) {
        lines.append(QStringLiteral("Live page: it shows %1 as that address serves it now (loaded from the network on this device), not HTML kept in the Library.")
                         .arg(liveAddress));
    }
    const QString source = QDir(docsRoot).filePath(path);
    lines.append(QStringLiteral("Page source: %1%2").arg(QFileInfo::exists(source) ? source : path,
                                                         liveAddress.isEmpty() ? QString() : QStringLiteral("  (the live page's stub; a snapshot or add_html_page with replace makes it an embedded page)")));
    if (!hash.isEmpty() && hash != QLatin1String("#")) lines.append(QStringLiteral("Part of the page on screen: %1").arg(hash));
    QString selection = selectedText;
    selection.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    selection = selection.trimmed();
    if (!selection.isEmpty()) lines.append(QStringLiteral("Selected text: \"%1\"").arg(selection));
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}
}
