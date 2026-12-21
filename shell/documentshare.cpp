// SPDX-License-Identifier: GPL-2.0-or-later
#include "documentshare.h"

#include "developerlog.h"
#include "serverlink.h"
#include "../part/thoughtsserveraddress.h"

#ifdef Q_OS_WIN
#include "documentsharewin.h"
#endif

#include <KLocalizedString>
#include <QAbstractButton>

#include <QApplication>
#include <QClipboard>
#include <QCommandLinkButton>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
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

#include <algorithm>
#include <memory>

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
    const QString headingText = link.heading.isEmpty() ? i18n("Thoughts Link Copied") : link.heading;
    setWindowTitle(headingText);
    auto *layout = new QVBoxLayout(this);
    auto *heading = new QLabel(headingText, this);
    QFont bold = heading->font();
    bold.setBold(true);
    heading->setFont(bold);
    layout->addWidget(heading);
    m_text = new QLabel(link.sentence.isEmpty() ? linkSentence(serverHost, link.title) : link.sentence, this);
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
        const QString path = !self->m_link.stopPath.isEmpty() ? self->m_link.stopPath
                                                              : QStringLiteral("/v1/document-shares/") + QString::fromLatin1(QUrl::toPercentEncoding(self->m_link.shareId));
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

// ---------------------------------------------------------------- Page links

QString pageAudienceThoughts()
{
    return QStringLiteral("thoughts");
}

QString pageAudienceAnyone()
{
    return QStringLiteral("anyone");
}

QString pageAudienceName(const QString &audience)
{
    return audience == pageAudienceAnyone() ? i18n("Anyone with the link") : i18n("People on Thoughts");
}

QJsonObject pageLinkRequestBody(const QString &path, const QString &audience, const QString &title)
{
    QJsonObject body {{QStringLiteral("path"), path}, {QStringLiteral("audience"), audience}};
    // The server takes at most 512 characters.
    if (!title.trimmed().isEmpty()) body.insert(QStringLiteral("title"), title.trimmed().left(512));
    return body;
}

namespace
{
std::optional<PageLink> pageLinkFromJson(const QJsonObject &answer)
{
    PageLink link;
    link.shareId = answer.value(QLatin1String("share_id")).toString();
    link.link = answer.value(QLatin1String("link")).toString();
    link.path = answer.value(QLatin1String("path")).toString();
    link.audience = answer.value(QLatin1String("audience")).toString();
    link.title = answer.value(QLatin1String("title")).toString();
    const QUrl url(link.link, QUrl::StrictMode);
    if (link.shareId.isEmpty() || !url.isValid() || (url.scheme() != QLatin1String("https") && url.scheme() != QLatin1String("http")) || url.host().isEmpty()) {
        return std::nullopt;
    }
    return link;
}
}

std::optional<PageLink> pageLinkFromAnswer(const QByteArray &body)
{
    return pageLinkFromJson(QJsonDocument::fromJson(body).object());
}

QList<PageLink> pageLinksFromAnswer(const QByteArray &body)
{
    QList<PageLink> links;
    for (const QJsonValue &value : QJsonDocument::fromJson(body).object().value(QLatin1String("shares")).toArray()) {
        if (const auto link = pageLinkFromJson(value.toObject())) links.append(*link);
    }
    return links;
}

QString pageLinkFailureText(int status, const QByteArray &body)
{
    const QString detail = detailOf(body);
    const QString code = QJsonDocument::fromJson(body).object().value(QLatin1String("error_code")).toString();
    if (status == 0) return notReachedText();
    if (status == 401) return tokenRefusedText();
    if (code == QLatin1String("not_a_library_page")) return i18n("The server does not have this page yet. Sync, then try again.");
    // A server without the routes: the framework's own 404 or 405.
    if ((status == 404 && code.isEmpty() && (detail.isEmpty() || detail == QLatin1String("Not Found"))) || status == 405) {
        return i18n("The Thoughts server cannot share pages yet: it needs its update.");
    }
    if (!detail.isEmpty()) return detail;
    return i18n("The Thoughts server could not share the page (HTTP %1). Try again later.", status);
}

QString pageLinkSentence(const QString &audience, const QString &serverHost, const QString &title, bool live)
{
    if (audience == pageAudienceAnyone()) {
        const QString sentence = i18n("Anyone with this link can look at “%1”, without an account. Send it only to the people it is for.", title);
        // protocol/page-shares.md §3: the server fetches a live page itself, for everyone with the link.
        return live ? sentence + QLatin1Char(' ') + i18n("The server shows them the page's whole site, not only this page, even at a private address.") : sentence;
    }
    return i18n("People who sign in to Thoughts on %1 can look at “%2” with this link.", serverHost, title);
}

PageShareDialog::PageShareDialog(const QString &path, const QString &title, bool live, QWidget *parent)
    : QDialog(parent)
    , m_path(path)
    , m_title(title)
    , m_live(live)
{
    setObjectName(QStringLiteral("sharePageDialog"));
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(i18n("Share “%1”", title));
    auto *layout = new QVBoxLayout(this);
    auto *heading = new QLabel(i18n("Share “%1”", title), this);
    QFont bold = heading->font();
    bold.setBold(true);
    heading->setFont(bold);
    heading->setWordWrap(true);
    layout->addWidget(heading);
    m_thoughts = new QCommandLinkButton(this);
    m_thoughts->setObjectName(QStringLiteral("sharePageThoughtsButton"));
    m_thoughts->setDescription(i18n("They sign in to Thoughts to open it"));
    layout->addWidget(m_thoughts);
    m_anyone = new QCommandLinkButton(this);
    m_anyone->setObjectName(QStringLiteral("sharePageAnyoneButton"));
    m_anyone->setDescription(live ? i18n("A secret link, no account needed; they can only look, at the page's whole site")
                                  : i18n("A secret link, no account needed; they can only look"));
    layout->addWidget(m_anyone);
    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("sharePageStatus"));
    m_status->setWordWrap(true);
    m_status->setVisible(false);
    layout->addWidget(m_status);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    m_stop = buttons->addButton(i18n("Stop Sharing…"), QDialogButtonBox::ResetRole);
    m_stop->setObjectName(QStringLiteral("stopSharingPageButton"));
    m_stop->setVisible(false);
    connect(m_thoughts, &QPushButton::clicked, this, [this] { share(pageAudienceThoughts()); });
    connect(m_anyone, &QPushButton::clicked, this, [this] { share(pageAudienceAnyone()); });
    connect(m_stop, &QPushButton::clicked, this, &PageShareDialog::chooseStop);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    showLinks();
    refresh();
}

void PageShareDialog::showLinks()
{
    const auto has = [this](const QString &audience) {
        return std::any_of(m_links.cbegin(), m_links.cend(), [&audience](const PageLink &link) { return link.audience == audience; });
    };
    const QString shared = QStringLiteral(" · ") + i18nc("a page that has a link for this audience", "shared");
    m_thoughts->setText(pageAudienceName(pageAudienceThoughts()) + (has(pageAudienceThoughts()) ? shared : QString()));
    m_anyone->setText(pageAudienceName(pageAudienceAnyone()) + (has(pageAudienceAnyone()) ? shared : QString()));
    m_stop->setVisible(!m_links.isEmpty());
}

void PageShareDialog::showError(const QString &text)
{
    m_status->setText(text);
    m_status->setVisible(!text.isEmpty());
}

void PageShareDialog::refresh()
{
    const QPointer<PageShareDialog> self(this);
    withServer(this, [self](std::optional<ServerLink> link) {
        if (!self) return;
        if (!link) {
            self->showError(ServerAddress::notSignedInMessage() + QLatin1Char(' ') + i18n("Sign in (Server…), then try again."));
            return;
        }
        const QString path = QStringLiteral("/v1/page-shares?path=") + QString::fromLatin1(QUrl::toPercentEncoding(self->m_path));
        send(*link, "GET", path, nullptr, self, [self](int status, const QByteArray &answer) {
            if (!self) return;
            if (status != 200) {
                DeveloperLog::record(QStringLiteral("page_share.list_failed"), {{QStringLiteral("status"), status}});
                self->showError(pageLinkFailureText(status, answer));
                return;
            }
            self->m_links.clear();
            for (const PageLink &made : pageLinksFromAnswer(answer))
                if (made.path.isEmpty() || made.path == self->m_path) self->m_links.append(made);
            self->showLinks();
        });
    });
}

void PageShareDialog::share(const QString &audience)
{
    m_thoughts->setEnabled(false);
    m_anyone->setEnabled(false);
    showError(QString());
    const QPointer<PageShareDialog> self(this);
    withServer(this, [self, audience](std::optional<ServerLink> link) {
        if (!self) return;
        const auto enable = [self] {
            self->m_thoughts->setEnabled(true);
            self->m_anyone->setEnabled(true);
        };
        if (!link) {
            enable();
            self->showError(ServerAddress::notSignedInMessage() + QLatin1Char(' ') + i18n("Sign in (Server…), then try again."));
            return;
        }
        const QJsonObject body = pageLinkRequestBody(self->m_path, audience, self->m_title);
        send(*link, "POST", QStringLiteral("/v1/page-shares"), &body, self, [self, audience, enable](int status, const QByteArray &answer) {
            if (!self) return;
            std::optional<PageLink> made = status == 200 ? pageLinkFromAnswer(answer) : std::nullopt;
            if (!made) {
                // The status only: never the link (it opens the page) or the token.
                DeveloperLog::record(QStringLiteral("page_share.failed"), {{QStringLiteral("status"), status}});
                enable();
                self->showError(status == 200 ? i18n("The Thoughts server answered without a link. Try again later.") : pageLinkFailureText(status, answer));
                return;
            }
            QApplication::clipboard()->setText(made->link);
            const QString host = configuredHost();
            Link shown;
            shown.shareId = made->shareId;
            shown.link = made->link;
            shown.title = made->title.isEmpty() ? self->m_title : made->title;
            shown.heading = i18n("Link Copied");
            shown.sentence = pageLinkSentence(audience, host.isEmpty() ? QUrl(made->link).host() : host, shown.title, self->m_live);
            shown.stopPath = QStringLiteral("/v1/page-shares/") + QString::fromLatin1(QUrl::toPercentEncoding(made->shareId));
            auto *dialog = new LinkDialog(shown, host, self->parentWidget());
            self->close();
            dialog->open();
        });
    });
}

void PageShareDialog::chooseStop()
{
    if (m_links.isEmpty()) return;
    auto *box = new QMessageBox(QMessageBox::Question, i18n("Stop Sharing?"), QString(), QMessageBox::Cancel, this);
    box->setObjectName(QStringLiteral("stopSharingPageConfirmation"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    QHash<QAbstractButton *, QList<PageLink>> choices;
    if (m_links.size() == 1) {
        box->setText(i18n("The link for %1 stops opening “%2” at once, also for people who already have it. Sharing again makes a new link.",
                          pageAudienceName(m_links.first().audience), m_title));
        QPushButton *stop = box->addButton(i18n("Stop Sharing"), QMessageBox::DestructiveRole);
        stop->setObjectName(QStringLiteral("confirmStopSharingPageButton"));
        choices.insert(stop, m_links);
    } else {
        box->setText(i18n("Which link stops opening “%1”? It stops at once, also for people who already have it. Sharing again makes a new link.", m_title));
        for (const PageLink &link : std::as_const(m_links)) {
            QPushButton *one = box->addButton(i18n("Stop: %1", pageAudienceName(link.audience)), QMessageBox::DestructiveRole);
            one->setObjectName(link.audience == pageAudienceAnyone() ? QStringLiteral("stopAnyonePageLinkButton") : QStringLiteral("stopThoughtsPageLinkButton"));
            choices.insert(one, {link});
        }
        QPushButton *both = box->addButton(i18n("Stop Both Links"), QMessageBox::DestructiveRole);
        both->setObjectName(QStringLiteral("stopBothPageLinksButton"));
        choices.insert(both, m_links);
    }
    box->setDefaultButton(QMessageBox::Cancel);
    connect(box, &QMessageBox::buttonClicked, this, [this, choices](QAbstractButton *clicked) {
        if (choices.contains(clicked)) stop(choices.value(clicked));
    });
    box->open();
}

void PageShareDialog::stop(const QList<PageLink> &links)
{
    m_stop->setEnabled(false);
    showError(QString());
    const QPointer<PageShareDialog> self(this);
    withServer(this, [self, links](std::optional<ServerLink> link) {
        if (!self) return;
        if (!link) {
            self->m_stop->setEnabled(true);
            self->showError(ServerAddress::notSignedInMessage());
            return;
        }
        auto remaining = std::make_shared<int>(links.size());
        auto failure = std::make_shared<QString>();
        for (const PageLink &one : links) {
            const QString path = QStringLiteral("/v1/page-shares/") + QString::fromLatin1(QUrl::toPercentEncoding(one.shareId));
            send(*link, "DELETE", path, nullptr, self, [self, one, remaining, failure](int status, const QByteArray &answer) {
                if (!self) return;
                QString error;
                if (stoppedFromAnswer(status, answer, &error)) {
                    self->m_links.erase(std::remove_if(self->m_links.begin(), self->m_links.end(), [&one](const PageLink &link) { return link.shareId == one.shareId; }),
                                        self->m_links.end());
                    // A stopped link on the clipboard opens nothing now.
                    if (QApplication::clipboard()->text() == one.link) QApplication::clipboard()->clear();
                } else {
                    DeveloperLog::record(QStringLiteral("page_share.stop_failed"), {{QStringLiteral("status"), status}});
                    *failure = error;
                }
                if (--*remaining > 0) return;
                self->m_stop->setEnabled(true);
                self->showLinks();
                self->showError(failure->isEmpty() ? i18n("Sharing stopped.") : *failure);
            });
        }
    });
}

void sharePage(QWidget *parent, const QString &path, const QString &title, bool live)
{
    auto *dialog = new PageShareDialog(path, title, live, parent);
    dialog->open();
}

}
