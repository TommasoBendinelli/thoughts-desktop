// SPDX-License-Identifier: GPL-2.0-or-later
// The reader's tab menu › Share (15 Dec 2026): the PDF itself through the system's share UI (As
// PDF…), or a Thoughts link to a Library PDF that opens its newest version for anyone with an
// account on the server (As Thoughts Link; thoughts-server protocol/document-shares.md).
#pragma once

#include <QByteArray>
#include <QDialog>
#include <QRect>
#include <QString>
#include <QUrl>

#include <functional>
#include <optional>

class QJsonObject;
class QLabel;
class QLineEdit;
class QPushButton;
class QWidget;

namespace Thoughts::DocumentShare
{

// ---- As PDF…

// What happened to a file given to the system.
enum class FileShared {
    // The system's share UI shows it.
    Shown,
    // On the clipboard as a file, with copiedFileMessage() shown.
    Copied,
    Failed,
};
// The system's call: @p anchor is where the share UI points to, in @p window's coordinates.
using FileSharer = std::function<FileShared(QWidget *window, const QString &path, const QString &title, const QRect &anchor)>;
// Replaces the system's call (tests: the Mac's picker cannot be driven offscreen); an empty
// function brings it back.
void setFileSharerForTesting(FileSharer sharer);
// Shares the file at @p path: the Mac's sharing picker (AirDrop, Mail, Messages…), Windows'
// share panel, elsewhere (or when the panel cannot be shown) the clipboard.
FileShared shareFile(QWidget *window, const QString &path, const QString &title, const QRect &anchor);
// The file on the clipboard as a file (its URL): pasted into a mail, a chat or a folder, it comes
// as an attachment or a copy.
void copyFileToClipboard(const QString &path);
QString copiedFileMessage();
#ifdef Q_OS_MACOS
// documentsharemac.mm: NSSharingServicePicker at @p anchor of @p window's view.
bool showMacSharingPicker(QWidget *window, const QString &path, const QRect &anchor);
#endif

// ---- As Thoughts Link

// A link as POST /v1/document-shares answers it.
struct Link {
    QString shareId;
    QString link;
    QString title;
    QString filename;
};
// {"filename": …, "title": …}; no title when @p title is empty.
QJsonObject linkRequestBody(const QString &filename, const QString &title);
// The link of a 200 answer; nothing without a share_id or an http(s) link.
std::optional<Link> linkFromAnswer(const QByteArray &body);
// What to say when the server made no link (status 0: no answer).
QString linkFailureText(int status, const QByteArray &body);
// Whether DELETE /v1/document-shares/{id} left the link opening nothing (204, or a 404 of a
// link already stopped), else what to say in *error.
bool stoppedFromAnswer(int status, const QByteArray &body, QString *error);
// "People with an account on <host> can open “<title>” with this link. …"
QString linkSentence(const QString &serverHost, const QString &title);
QString stoppedSentence();

// Where the link's requests go in tests: a server and a token instead of this computer's own
// (an empty URL brings those back).
void setServerForTesting(const QUrl &baseUrl, const QByteArray &token);

// Asks the server for the link of the Library PDF @p filename, shown as @p title, without
// waiting: once it answers, the link is on the clipboard and LinkDialog shows it over @p parent;
// a failure says why in a message box. The token and the link are never logged.
void shareAsThoughtsLink(QWidget *parent, const QString &filename, const QString &title);

// "Thoughts Link Copied": the link in a field, Copy Link, Stop Sharing… and Done. Not modal: the
// reader stays usable while it is open; it deletes itself when closed.
class LinkDialog : public QDialog
{
    Q_OBJECT
public:
    LinkDialog(const Link &link, const QString &serverHost, QWidget *parent = nullptr);

private:
    void confirmStop();
    void stop();

    Link m_link;
    QLabel *m_text = nullptr;
    QLabel *m_error = nullptr;
    QLineEdit *m_field = nullptr;
    QPushButton *m_copy = nullptr;
    QPushButton *m_stop = nullptr;
};

}
