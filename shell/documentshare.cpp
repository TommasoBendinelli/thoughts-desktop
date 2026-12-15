// SPDX-License-Identifier: GPL-2.0-or-later
#include "documentshare.h"

#include "developerlog.h"
#include "serverlink.h"
#include "../part/thoughtsserveraddress.h"

#ifdef Q_OS_WIN
#include "documentsharewin.h"
#endif

#include <KLocalizedString>

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QPushButton>
#include <QThreadPool>
#include <QVBoxLayout>
#include <QWidget>

namespace Thoughts::DocumentShare
{

namespace
{

FileSharer &fileSharerOverride()
{
    static FileSharer sharer;
    return sharer;
}

struct TestServer {
    QUrl baseUrl;
    QByteArray token;
};
TestServer &testServer()
{
    static TestServer server;
    return server;
}

// A message over @p parent that does not wait for its OK (the reader goes on meanwhile).
void inform(QWidget *parent, QMessageBox::Icon icon, const QString &title, const QString &text, const QString &objectName)
{
    auto *box = new QMessageBox(icon, title, text, QMessageBox::Ok, parent);
    box->setObjectName(objectName);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

void showLinkFailure(QWidget *parent, const QString &text)
{
    inform(parent, QMessageBox::Warning, i18n("Thoughts Link"), text, QStringLiteral("thoughtsLinkError"));
}

QString notReachedText()
{
    return i18n("Could not reach the Thoughts server. Check the connection and try again.");
}

QString tokenRefusedText()
{
    return i18n("The server no longer accepts this computer's token. Sign in again.");
}

QString detailOf(const QByteArray &body)
{
    return QJsonDocument::fromJson(body).object().value(QLatin1String("detail")).toString();
}

// The server and this computer's token. Reading the token runs the Keychain's tool (or Windows'
// Credential Manager), so it is read on a worker thread; @p next runs on the GUI thread, with
// nothing when this computer has no token for the server.
void withServer(QObject *context, std::function<void(std::optional<ServerLink>)> next)
{
    ServerLink link;
    if (!testServer().baseUrl.isEmpty()) link.setServer(testServer().baseUrl, testServer().token);
    const QPointer<QObject> guard(context);
    QThreadPool::globalInstance()->start([guard, link, next = std::move(next)]() mutable {
        const bool ok = link.ensure();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [guard, link, ok, next = std::move(next)] {
                if (guard) next(ok ? std::optional<ServerLink>(link) : std::nullopt);
            },
            Qt::QueuedConnection);
    });
}

QNetworkAccessManager *network()
{
    static QPointer<QNetworkAccessManager> manager;
    if (!manager) manager = new QNetworkAccessManager(QCoreApplication::instance());
    return manager;
}

// One request with the token; @p answer runs once in @p context with the status (0: no answer)
// and the body.
void send(const ServerLink &link, const QByteArray &method, const QString &path, const QJsonObject *body, QObject *context,
          std::function<void(int status, const QByteArray &answer)> answer)
{
    QNetworkRequest request = link.request(path, 30000, "thoughts-desktop-document-shares/1");
    request.setRawHeader("Accept", "application/json");
    QNetworkReply *reply = nullptr;
    if (body) {
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        reply = network()->sendCustomRequest(request, method, QJsonDocument(*body).toJson(QJsonDocument::Compact));
    } else {
        reply = network()->sendCustomRequest(request, method);
    }
    QObject::connect(reply, &QNetworkReply::finished, context, [reply, answer = std::move(answer)] {
        answer(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), reply->readAll());
    });
    QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
}

QString configuredHost()
{
    return QUrl(ServerAddress::normalized(ServerAddress::configured())).host();
}

}

// ---------------------------------------------------------------- As PDF…

void setFileSharerForTesting(FileSharer sharer)
{
    fileSharerOverride() = std::move(sharer);
}

QString copiedFileMessage()
{
    return i18n("PDF copied. Paste it into an email, chat or folder.");
}

void copyFileToClipboard(const QString &path)
{
    auto *data = new QMimeData;
    data->setUrls({QUrl::fromLocalFile(path)});
    QApplication::clipboard()->setMimeData(data);
}

FileShared shareFile(QWidget *window, const QString &path, const QString &title, const QRect &anchor)
{
    if (path.isEmpty() || !QFileInfo(path).isFile()) return FileShared::Failed;
    if (fileSharerOverride()) return fileSharerOverride()(window, path, title, anchor);
    Q_UNUSED(title)
    Q_UNUSED(anchor)
#ifdef Q_OS_MACOS
    if (showMacSharingPicker(window, path, anchor)) return FileShared::Shown;
#elif defined(Q_OS_WIN)
    if (window
        && Thoughts::WindowsShare::shareFile(reinterpret_cast<HWND>(window->window()->winId()), QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()).toStdWString(),
                                             title.toStdWString())) {
        return FileShared::Shown;
    }
#endif
    // Linux, or a Windows without its share panel: the file to paste.
    copyFileToClipboard(path);
    inform(window, QMessageBox::Information, i18n("Share"), copiedFileMessage(), QStringLiteral("pdfCopiedMessage"));
    return FileShared::Copied;
}

// ---------------------------------------------------------------- As Thoughts Link

QJsonObject linkRequestBody(const QString &filename, const QString &title)
{
    QJsonObject body {{QStringLiteral("filename"), filename}};
    // The server takes at most 512 characters.
    if (!title.trimmed().isEmpty()) body.insert(QStringLiteral("title"), title.trimmed().left(512));
    return body;
}

std::optional<Link> linkFromAnswer(const QByteArray &body)
{
    const QJsonObject answer = QJsonDocument::fromJson(body).object();
    Link link;
    link.shareId = answer.value(QLatin1String("share_id")).toString();
    link.link = answer.value(QLatin1String("link")).toString();
    link.title = answer.value(QLatin1String("title")).toString();
    link.filename = answer.value(QLatin1String("filename")).toString();
    const QUrl url(link.link, QUrl::StrictMode);
    if (link.shareId.isEmpty() || !url.isValid() || (url.scheme() != QLatin1String("https") && url.scheme() != QLatin1String("http")) || url.host().isEmpty()) {
        return std::nullopt;
    }
    return link;
}

QString linkFailureText(int status, const QByteArray &body)
{
    const QString detail = detailOf(body);
    if (status == 0) return notReachedText();
    if (status == 401) return tokenRefusedText();
    if (status == 404 && detail == QLatin1String("This PDF is not in the Library")) {
        return i18n("This PDF is not on the Thoughts server yet. Sync, then try again.");
    }
    // A server without the routes: the framework's own 404 or 405.
    if ((status == 404 && (detail.isEmpty() || detail == QLatin1String("Not Found"))) || status == 405) {
        return i18n("The Thoughts server is too old for Thoughts links. Ask the person who runs it to update it.");
    }
    if (!detail.isEmpty()) return detail;
    return i18n("The Thoughts server could not make the link (HTTP %1). Try again later.", status);
}

bool stoppedFromAnswer(int status, const QByteArray &body, QString *error)
{
    const QString detail = detailOf(body);
    // 404: no such link that is not stopped, so it opens nothing either.
    if (status == 204 || status == 200 || (status == 404 && !detail.isEmpty() && detail != QLatin1String("Not Found"))) return true;
    if (error) {
        if (status == 0) *error = notReachedText();
        else if (status == 401) *error = tokenRefusedText();
        else if (!detail.isEmpty()) *error = detail;
        else *error = i18n("The Thoughts server could not stop the link (HTTP %1). Try again later.", status);
    }
    return false;
}

QString linkSentence(const QString &serverHost, const QString &title)
{
    return i18n("People with an account on %1 can open “%2” with this link. It always shows the newest version.", serverHost, title);
}

QString stoppedSentence()
{
    return i18n("This link no longer opens anything.");
}

void setServerForTesting(const QUrl &baseUrl, const QByteArray &token)
{
    testServer() = {baseUrl, token};
}

void shareAsThoughtsLink(QWidget *parent, const QString &filename, const QString &title)
{
    const QPointer<QWidget> owner(parent);
    withServer(parent, [owner, filename, title](std::optional<ServerLink> link) {
        if (!owner) return;
        if (!link) {
            showLinkFailure(owner, ServerAddress::notSignedInMessage() + QLatin1Char(' ') + i18n("Sign in (Server…), then try again."));
            return;
        }
        const QJsonObject body = linkRequestBody(filename, title);
        send(*link, "POST", QStringLiteral("/v1/document-shares"), &body, owner, [owner, title](int status, const QByteArray &answer) {
            if (!owner) return;
            std::optional<Link> made = status == 200 ? linkFromAnswer(answer) : std::nullopt;
            if (!made) {
                // The status only: never the link (it opens the document) or the token.
                DeveloperLog::record(QStringLiteral("document_share.failed"), {{QStringLiteral("status"), status}});
                showLinkFailure(owner, status == 200 ? i18n("The Thoughts server answered without a link. Try again later.") : linkFailureText(status, answer));
                return;
            }
            if (made->title.isEmpty()) made->title = title;
            QApplication::clipboard()->setText(made->link);
            const QString host = configuredHost();
            auto *dialog = new LinkDialog(*made, host.isEmpty() ? QUrl(made->link).host() : host, owner);
            dialog->open();
        });
    });
}

// ---------------------------------------------------------------- LinkDialog

LinkDialog::LinkDialog(const Link &link, const QString &serverHost, QWidget *parent)
    : QDialog(parent)
    , m_link(link)
{
    setObjectName(QStringLiteral("thoughtsLinkDialog"));
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(i18n("Thoughts Link Copied"));
    auto *layout = new QVBoxLayout(this);
    auto *heading = new QLabel(i18n("Thoughts Link Copied"), this);
    QFont bold = heading->font();
    bold.setBold(true);
    heading->setFont(bold);
    layout->addWidget(heading);
    m_text = new QLabel(linkSentence(serverHost, link.title), this);
    m_text->setObjectName(QStringLiteral("thoughtsLinkText"));
    m_text->setWordWrap(true);
    layout->addWidget(m_text);
    m_field = new QLineEdit(link.link, this);
    m_field->setObjectName(QStringLiteral("thoughtsLinkField"));
    m_field->setReadOnly(true);
    m_field->setMinimumWidth(m_field->fontMetrics().horizontalAdvance(QLatin1Char('m')) * 36);
    m_field->setCursorPosition(0);
    layout->addWidget(m_field);
    m_error = new QLabel(this);
    m_error->setObjectName(QStringLiteral("thoughtsLinkStopError"));
    m_error->setWordWrap(true);
    m_error->setVisible(false);
    layout->addWidget(m_error);

    auto *buttons = new QDialogButtonBox(this);
    m_copy = buttons->addButton(i18n("Copy Link"), QDialogButtonBox::ActionRole);
    m_copy->setObjectName(QStringLiteral("copyThoughtsLinkButton"));
    m_stop = buttons->addButton(i18n("Stop Sharing…"), QDialogButtonBox::ResetRole);
    m_stop->setObjectName(QStringLiteral("stopSharingButton"));
    QPushButton *done = buttons->addButton(i18n("Done"), QDialogButtonBox::AcceptRole);
    done->setObjectName(QStringLiteral("thoughtsLinkDoneButton"));
    done->setDefault(true);
    connect(m_copy, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_link.link); });
    connect(m_stop, &QPushButton::clicked, this, &LinkDialog::confirmStop);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    layout->addWidget(buttons);
}

void LinkDialog::confirmStop()
{
    auto *box = new QMessageBox(QMessageBox::Question, i18n("Stop Sharing?"),
                                i18n("Nobody can open “%1” with this link any more, including people who already have it. Sharing it again makes a new link.", m_link.title),
                                QMessageBox::Cancel, this);
    box->setObjectName(QStringLiteral("stopSharingConfirmation"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    QPushButton *stop = box->addButton(i18n("Stop Sharing"), QMessageBox::DestructiveRole);
    stop->setObjectName(QStringLiteral("confirmStopSharingButton"));
    box->setDefaultButton(QMessageBox::Cancel);
    connect(box, &QMessageBox::buttonClicked, this, [this, stop](QAbstractButton *clicked) {
        if (clicked == stop) this->stop();
    });
    box->open();
}

void LinkDialog::stop()
{
    m_stop->setEnabled(false);
    m_error->setVisible(false);
    const QPointer<LinkDialog> self(this);
    withServer(this, [self](std::optional<ServerLink> link) {
        if (!self) return;
        if (!link) {
            self->m_error->setText(ServerAddress::notSignedInMessage());
            self->m_error->setVisible(true);
            self->m_stop->setEnabled(true);
            return;
        }
        const QString path = QStringLiteral("/v1/document-shares/") + QString::fromLatin1(QUrl::toPercentEncoding(self->m_link.shareId));
        send(*link, "DELETE", path, nullptr, self, [self](int status, const QByteArray &answer) {
            if (!self) return;
            QString error;
            if (!stoppedFromAnswer(status, answer, &error)) {
                DeveloperLog::record(QStringLiteral("document_share.stop_failed"), {{QStringLiteral("status"), status}});
                self->m_error->setText(error);
                self->m_error->setVisible(true);
                self->m_stop->setEnabled(true);
                return;
            }
            self->m_text->setText(stoppedSentence());
            self->m_field->setEnabled(false);
            self->m_copy->setEnabled(false);
            self->m_stop->setVisible(false);
            // The link on the clipboard opens nothing now.
            if (QApplication::clipboard()->text() == self->m_link.link) QApplication::clipboard()->clear();
        });
    });
}

}
