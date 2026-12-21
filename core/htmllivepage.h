// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Live HTML pages and snapshots (thoughts-server protocol/html-live-pages.md, capability
// html_live_pages_v1). A folder's HTML page whose HTML is a small stub with
// <meta name="thoughts-live-page" content="<address>"> is *live*: readers load that address
// instead of the stub (with the user's consent per origin, and none of the page bridge). Take
// Snapshot turns it into an ordinary embedded page that remembers its address
// (thoughts-live-source); Go Live Again writes the stub back.
//
// Everything here is pure or file-level, so tests run it without a web view.
#include "htmlattachment.h"
#include "okularcore_export.h"

#include <QByteArray>
#include <QColor>
#include <QIcon>
#include <QDateTime>
#include <QString>
#include <QUrl>

#include <functional>

class QPalette;

namespace Thoughts::LivePage
{
// §1: a stub is at most 8 KiB; an address at most 2048 characters.
constexpr qint64 StubLimit = 8 * 1024;
constexpr int AddressLimit = 2048;
// §3: a snapshot follows the size limit of any embedded page.
constexpr qint64 PageLimit = 100000000;

// An address as §1 allows it: an absolute http or https URL of at most 2048 characters, with a
// host and no user name or password. Invalid (empty) otherwise; @p error says why.
OKULARCORE_EXPORT QUrl validAddress(const QString &text, QString *error = nullptr);
// The content of the first <meta name="@p name"> of @p html (outside comments, entities
// decoded); a null string when there is none. Only the first @p scanLimit bytes are read.
OKULARCORE_EXPORT QString metaContent(const QByteArray &html, const QString &name, qint64 scanLimit = 256 * 1024);
// The text of the page's first <title>, simplified; empty when there is none.
OKULARCORE_EXPORT QString title(const QByteArray &html, qint64 scanLimit = 256 * 1024);
// The address a live stub names (§1), or an invalid URL: then the page is an embedded page,
// also when the stub is malformed (a bad address, over 8 KiB, a <script>, not UTF-8).
OKULARCORE_EXPORT QUrl stubAddress(const QByteArray &html);
// The same for a page file (reads at most StubLimit + 1 bytes).
OKULARCORE_EXPORT QUrl stubAddressOfFile(const QString &file);
// A snapshot's thoughts-live-source (validated), for an embedded page only; invalid otherwise.
OKULARCORE_EXPORT QUrl snapshotSource(const QByteArray &html);
OKULARCORE_EXPORT QUrl snapshotSourceOfFile(const QString &file);
// The origin the reader asks about and remembers (§2): scheme://host[:port], the port only when
// it is not the scheme's default. Empty for an invalid address.
OKULARCORE_EXPORT QString origin(const QUrl &address);
// Whether a navigation of the live page at @p address to @p target stays in the page view
// (§2: "navigate within itself"): the main frame only within the page's origin (or to
// about:blank, or from http to https on the same host), frames inside it to any web address. Anything else is stopped; a web or mailto
// link is the system browser's (the caller asks).
OKULARCORE_EXPORT bool navigationStays(const QUrl &address, const QUrl &target, bool mainFrame);
// Whether a stopped navigation to @p target may go to the system browser at all.
OKULARCORE_EXPORT bool isBrowserLink(const QUrl &target);

// A web page a link opened in a reader tab (a web link of a PDF or of an agent note), shown as a
// live page that is not in the Library. Its page path is its address without the fragment, an http
// or https address, which no Library page path is; empty when the address is not one or is longer
// than a page path may be (1024). Feedback given in it names that path and webPageSha256 of it in
// anchor.html_attachment, as feedback in a live page names its stub.
OKULARCORE_EXPORT QString webPagePath(const QUrl &address);
OKULARCORE_EXPORT bool isWebPagePath(const QString &path);
OKULARCORE_EXPORT QString webPageSha256(const QString &path);

// The stub of §1 for @p address, titled @p title (the page's name in lists and tabs).
OKULARCORE_EXPORT QByteArray stubHtml(const QUrl &address, const QString &title);
// §3: the page the live page's serializer returned (@p serialized, the outer HTML of its root
// element, scripts already removed) as the snapshot file: a doctype and a UTF-8 charset, the two
// meta elements thoughts-live-source (@p address) and thoughts-snapshot-at (@p takenAt, RFC 3339
// UTC), the page's name @p title as its <title>, and the visible line "Snapshot of <address>,
// <@p shownTime>" at the top of the body. Any earlier thoughts-live-* or snapshot meta, <base>,
// charset or http-equiv meta and any <script> left are removed. Empty, with @p error, when the
// result is over the size limit.
OKULARCORE_EXPORT QByteArray finishSnapshot(const QString &serialized, const QUrl &address, const QString &title, const QDateTime &takenAt,
                                            const QString &shownTime, QString *error = nullptr);

// Ask once per origin (§2): the origins the user agreed to open on this device (QSettings).
OKULARCORE_EXPORT bool originAllowed(const QString &origin);
OKULARCORE_EXPORT void allowOrigin(const QString &origin);
OKULARCORE_EXPORT void forgetOrigins();

// What this device wrote over a page (a snapshot, or the stub again), shown instead of the
// version its PDF's source bundle carries until that bundle catches up (the PDFs rebuild after
// Sync publishes the page). Kept in <application data>/html-page-writes: a copy of the bytes by
// their SHA-256 and writes.json {path: sha256}.
OKULARCORE_EXPORT bool rememberWrite(const QString &path, const QByteArray &bytes, QString *error = nullptr);
// The written version of @p path when it should be shown instead of @p built: the Library's file
// <@p docsRoot>/<path> still has its bytes and @p built does not. A record the bundle caught up
// with, or that the Library file no longer matches, is forgotten. Invalid when there is none.
OKULARCORE_EXPORT HtmlAttachmentTarget writtenPage(const QString &path, const HtmlAttachmentTarget &built, const QString &docsRoot);
OKULARCORE_EXPORT void forgetWrites();
// Writes @p bytes as the Library's page file <@p docsRoot>/<@p path> (atomically), after
// checking that the page's docs folder is on this computer.
OKULARCORE_EXPORT bool writeLibraryPage(const QString &docsRoot, const QString &path, const QByteArray &bytes, QString *error = nullptr);

// Adding a live page to a Project from the Library (Add Live Page…). The stub is written into the
// folder's tex/support/html as a snapshot is; Sync then publishes it as a new page of the folder's
// list (html-pages.md §4, without base_sha256).
//
// What two addresses are compared by: the address without its fragment (a #section of a page is
// the same page), an empty path as "/" and the scheme's own port left out. Empty when invalid.
OKULARCORE_EXPORT QString sameAddressKey(const QUrl &address);
// The name a new live page gets unless the user gives another: the host (with a port that is not
// the scheme's own) and the path, without a trailing slash ("reports.example.org/weekly").
OKULARCORE_EXPORT QString defaultName(const QUrl &address);
// The live page of @p folders (source folders, relative to @p docsRoot) whose address is
// @p address, fragment aside: its page path; empty when there is none.
OKULARCORE_EXPORT QString findLivePage(const QString &docsRoot, const QStringList &folders, const QUrl &address);
// A free path for a new page named @p name in @p folder: <folder>/tex/support/html/<slug>.html, the
// slug made of the name (else of @p address's host), then -2, -3 … while a file of the folder or a
// page of the folder's list (tex/support/thoughts_html_attachments.txt: pages Sync has not brought
// here yet) has that name, case aside. Empty when @p folder is not a source folder.
OKULARCORE_EXPORT QString newPagePath(const QString &docsRoot, const QString &folder, const QString &name, const QUrl &address = {});
struct AddedLivePage {
    QString path; // the page written (relative to the docs root)
    QString existing; // a live page of the Project with the same address: nothing was written
    QString error; // a bad address or a failed write: nothing was written
};
// Adds the live page @p addressText (kept as typed, fragment included) named @p name (else
// defaultName()) to @p folder: checks the address (validAddress), looks for a live page with the
// same address in @p projectFolders (every folder of the Project), writes the stub
// (writeLibraryPage) and remembers it as written here (rememberWrite), so it opens before Sync.
OKULARCORE_EXPORT AddedLivePage addLivePage(const QString &docsRoot, const QString &folder, const QStringList &projectFolders, const QString &addressText,
                                            const QString &name);

// Removing a page from the Library (Remove Page…), a saved copy or a live page alike (11 Dec 2026).
//
// The notes of the page's folder (.tex, .md and .markdown files) that link @p page with
// thoughts-html:<page> (a #fragment aside), as paths relative to @p docsRoot, in name order: the
// links that stop working when the page goes.
OKULARCORE_EXPORT QStringList notesLinkingPage(const QString &docsRoot, const QString &page);
// The record of pages removed here that Sync has not settled yet: {"pages": {path: SHA-256 of the
// removed bytes}}, next to the publisher's agreed page versions (<application data>/thoughts-server/,
// the Sync state root). A page gone here whose server copy still has those bytes is deleted on the
// server even when no agreed version is recorded, so a stale copy is never installed again
// (tools/publisher/htmlpages.cpp reads it as html-page-removals.json beside its state).
OKULARCORE_EXPORT QString pageRemovalsFile();
// Moves the page file <@p docsRoot>/<@p page> to the Trash (the Recycle Bin on Windows), where it can
// be recovered, records the removal (pageRemovalsFile) and forgets a version written here
// (rememberWrite). Sync then deletes the page on the server and on the other devices.
OKULARCORE_EXPORT bool removeLibraryPage(const QString &docsRoot, const QString &page, QString *error = nullptr);
// Tests: what moves a removed page's file instead of the Trash (a test never fills the real Trash;
// in test mode a removal without one fails).
OKULARCORE_EXPORT void setTrashForTests(const std::function<bool(const QString &file)> &trash);

// What a page is, the same in the Library, on its tab and in its bar (11–12 Dec 2026): a saved copy
// opens without the network; a live page shows the site as it is now, with a dot that is green
// while the site answers, grey when it does not, an empty ring until it was asked; Web is a globe
// alone (the Library's group of pages).
enum class PageKind { Saved, Web, Live, LiveAnswering, LiveSilent };
// A saved copy is a sheet with a folded corner and a globe at its corner; the others a globe.
// Drawn in @p palette's text colour, so it stays legible in light and dark.
OKULARCORE_EXPORT QIcon pageKindIcon(PageKind kind, const QPalette &palette);
// The green of a live page that answers on @p palette's background (@p text: for words in it).
OKULARCORE_EXPORT QColor answeringColor(const QPalette &palette, bool text);
}
