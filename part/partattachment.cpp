// SPDX-License-Identifier: GPL-2.0-or-later
// The Part's HTML attachments (thoughts-html-attachment-cards-SPEC.md, "Desktop"): a thoughts-html:
// link of the PDF (or of its HTML edition) shows the page inside the reader. In the app the page
// opens in a tab of its own next to the document (a second Part of the same PDF that shows the
// page alone, with Close and Open in Browser; the document stays where it was), as do a page's
// card or feedback opened from elsewhere; a Part alone shows it in place of the document, with
// Back. A selection in the page can become a review card (when the server has
// html_attachment_cards_v1); the owner's cards of the page are highlighted; reviews of such cards
// open the page in the document's own tab, restore its #hash, mask the text, or say it is not found.
#include "part.h"

#include "core/document.h"
#include "core/htmlattachment.h"
#include "core/htmllivepage.h"
#include "documentfeedback.h"
#include "documentfeedbackoverlay.h"
#include "documentidentity.h"
#include "fedorarepository.h"
#include "feedbackversion.h"
#include "htmlattachmentreader.h"
#include "htmldocumentview.h"
#include "htmledition.h"
#include "htmllivewebview.h"
#include "htmlreader.h"
#include "pageview.h"
#include "reviewcardfeedback.h"
#include "reviewfeedbackeditor.h"
#include "reviewfeedbackoverlay.h"
#include "settings.h"
#include "side_reviews.h"
#include "thoughtsplatform.h"

#include <KDirWatch>
#include <KLocalizedString>
#include <KMessageBox>
#include <KStandardGuiItem>

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QCursor>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QMenu>
#include <QMetaMethod>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTextDocumentFragment>
#include <QTimer>

#include <algorithm>
#include <limits>

namespace
{
QString str(const QJsonObject &object, const QString &key)
{
    return object.value(key).toString();
}

const QString AttachmentCardsCapability = QStringLiteral("html_attachment_cards_v1");

bool s_withoutWebViewForTesting = false;
int s_livePageAnswerForTesting = -1;
QImage s_livePagePictureForTesting;

const QString LiveConsent = QStringLiteral("consent");
const QString LiveLoading = QStringLiteral("loading");
const QString LiveLoaded = QStringLiteral("loaded");
const QString LiveUnreachable = QStringLiteral("unreachable");
const QString LiveUnavailable = QStringLiteral("unavailable");

// The page at @p path: the version the PDF's source bundle carries, or what this computer wrote
// over it since (a snapshot, a stub), until the bundle has that.
Thoughts::HtmlAttachmentTarget resolvedPage(const QString &path, const QString &pdfPath, const QString &docsRoot, QString *error)
{
    QString builtError;
    const auto built = Thoughts::resolveHtmlAttachment(path, pdfPath, &builtError);
    const auto written = Thoughts::isHtmlSourcePath(path) ? Thoughts::LivePage::writtenPage(path, built, docsRoot) : Thoughts::HtmlAttachmentTarget();
    if (written.isValid()) {
        if (error) error->clear();
        return written;
    }
    if (error) *error = builtError;
    return built;
}

QByteArray readPage(const QString &file, qint64 limit)
{
    QFile page(file);
    return page.open(QIODevice::ReadOnly) ? page.read(limit) : QByteArray();
}

// When a saved copy was taken or last changed, as the bar says it: "12 Dec 16:02" this year.
QString pageKindDate(const QDateTime &at)
{
    if (!at.isValid()) return QString();
    const QDateTime local = at.toLocalTime();
    return QLocale().toString(local, local.date().year() == QDate::currentDate().year() ? QStringLiteral("d MMM HH:mm") : QStringLiteral("d MMM yyyy"));
}

// What a page's tab is called: the page's <title>, else its file name without .html.
QString attachmentTitle(const Thoughts::HtmlAttachmentTarget &target)
{
    QFile file(target.file);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression title(QStringLiteral("<title[^>]*>([^<]*)</title>"), QRegularExpression::CaseInsensitiveOption);
        const auto match = title.match(QString::fromUtf8(file.read(256 * 1024)));
        const QString text = match.hasMatch() ? QTextDocumentFragment::fromHtml(match.captured(1)).toPlainText().simplified() : QString();
        if (!text.isEmpty()) return text;
    }
    return QFileInfo(target.path).completeBaseName();
}
}

namespace Okular
{
void Part::setupHtmlAttachmentView()
{
    m_attachmentView = new Thoughts::HtmlDocumentView(m_documentStack);
    m_attachmentView->setObjectName(QStringLiteral("thoughtsHtmlAttachmentView"));
    m_attachmentView->setAttachmentBar(i18n("Back"), i18n("Back to the document"));
    m_attachmentView->setSelectionAction(i18n("New Review Card…"), true, false);
    m_documentStack->addWidget(m_attachmentView);
    m_attachmentReader = new Thoughts::HtmlAttachmentReader(m_attachmentView, this);

    // Back, or Close in a page's tab.
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::showPdfRequested, this, [this] {
        if (m_attachmentTab) Q_EMIT requestCloseHtmlAttachmentTab();
        else hideHtmlAttachment();
    });
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::openInBrowserRequested, this, &Part::openAttachmentInBrowser);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::selectionActionClicked, this, &Part::requestAttachmentCard);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::externalLinkRequested, this, &Part::openAttachmentLink);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::pageLinkRequested, this, &Part::openAttachmentPageLink);
    // A live page: its bar (Reload, Take Snapshot), its load, and the questions in its place.
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::reloadRequested, this, &Part::reloadLivePage);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::takeSnapshotRequested, this, &Part::takeLiveSnapshot);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::liveLoaded, this, [this](const QUrl &loaded) {
        if (!m_attachmentReader->isLive()) return;
        // A new document: what was drawn on the one before went with it.
        if (m_pageDrawing.active) endPageDrawing(i18n("The page changed: the drawing was not saved."));
        m_liveState = LiveLoaded;
        m_liveError.clear();
        // A web tab follows the page (a link within the site) and names itself after it.
        if (m_webTab) {
            if (loaded.isValid()) m_webTabShown = loaded;
            readWebPageTitle();
        }
        // Each load (opening, Reload, a navigation of the page) is a version of the live page: the
        // feedback given on the previous one is now from an earlier version (html-live-pages.md §2.1).
        m_liveLoadedAt = Thoughts::ReviewCardFeedback::timestamp(QDateTime::currentDateTimeUtc());
        m_attachmentVersions.clear();
        refreshDocumentFeedback();
        updateLivePageBar();
        // Back and Forward may now go through the page's own history.
        updateViewActions();
        // A drawing of this page whose row was opened.
        showPendingPageDrawing();
        installPageDrawingStandby();
    });
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::liveLoadFailed, this, [this](const QString &error) {
        if (!m_attachmentReader->isLive()) return;
        qWarning().noquote() << "Live page" << m_attachmentReader->liveAddress().toDisplayString() << "could not be loaded:" << error;
        m_liveState = LiveUnreachable;
        m_liveError = error;
        showLiveMessage();
        updateLivePageBar();
    });
    // Its selection's menu is the reader's (html-live-pages.md 2.1).
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::liveSelectionMenuRequested, this, &Part::requestLiveSelectionMenu);
    // The live page's own menu of selected text (one menu, 23 Nov 2026): its items, then the selection is read.
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::liveSelectionChoice, this, &Part::chooseLiveSelection);
    m_attachmentView->setLiveSelectionFeedbackProvider([this] { return liveSelectionFeedbackOffered(); });
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::messageActionClicked, this, &Part::liveMessageAction);
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::messageCancelClicked, this, &Part::liveMessageCancel);
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::ready, this, [this] {
        // A new document (the page reloaded itself): what was drawn on the one before went with it.
        if (m_pageDrawing.active && m_pageDrawing.ready) endPageDrawing(i18n("The page changed: the drawing was not saved."));
        showPendingPageDrawing();
        installPageDrawingStandby();
    });
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::selectionChanged, this, &Part::updateAttachmentSelectionAction);
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::reviewMaskChanged, this, &Part::updateAttachmentSelectionAction);
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::itemTapped, this, [this](const QJsonObject &message) {
        const QString id = str(message, QStringLiteral("id"));
        if (!m_attachmentReader->reviewCardId().isEmpty() || id.isEmpty()) return;
        if (str(message, QStringLiteral("kind")) == QLatin1String("feedback")) m_pageView->openDocumentFeedbackEditor(id, QRect(attachmentClick(message), QSize(1, 1)));
        else Q_EMIT requestOpenReviewCard(id);
    });
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::contextMenuRequested, this, &Part::showAttachmentContextMenu);
    // The page view's Undo banner is behind this page: its notice bar offers Undo instead.
    m_attachmentFeedbackUndoTimer = new QTimer(this);
    m_attachmentFeedbackUndoTimer->setSingleShot(true);
    m_attachmentFeedbackUndoTimer->setInterval(5000);
    const auto endUndo = [this] {
        m_attachmentFeedbackUndo = {};
        m_attachmentFeedbackUndoTimer->stop();
        m_attachmentView->setNotice(QString(), QString());
        // A newer version that waits is offered again.
        updateNewerPageNotice();
    };
    connect(m_attachmentFeedbackUndoTimer, &QTimer::timeout, this, endUndo);
    connect(m_pageView.data(), &PageView::feedbackUndoOffered, this, [this](const std::function<bool(QString *error)> &undo, bool *taken) {
        if (!m_attachmentShown) return;
        *taken = true;
        m_attachmentFeedbackUndo = undo;
        m_attachmentView->setNotice(i18n("Feedback deleted"), i18n("Undo"));
        m_attachmentFeedbackUndoTimer->start();
    });
    connect(m_attachmentView, &Thoughts::HtmlDocumentView::noticeClicked, this, [this, endUndo] {
        const auto undo = m_attachmentFeedbackUndo;
        if (!undo) {
            showNewestPageVersion();
            return;
        }
        endUndo();
        QString error;
        if (!undo(&error)) displayInfoMessage(i18n("The feedback could not be restored: %1", error), KMessageWidget::Warning, 5000);
    });
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::answerNotFound, this, [this](const QString &cardId) {
        if (str(m_reviewCardRecord, QStringLiteral("card_id")) != cardId || !m_attachmentReviewShown) return;
        // Nothing is lost: the review panel shows the stored answer text instead of a mask.
        m_attachmentView->setNotice(i18n("Answer not found in the current page."), QString());
        Q_EMIT reviewAnswerNotFound(cardId);
    });
    // The review's Skip (S) and Escape reach the app unless the page uses them itself (the viewer
    // asks after the page's own key listeners). Read Aloud stays the edition's: its bar lives there.
    m_attachmentReader->setForwardedKeysProvider([this] { return attachmentForwardedKeys(); });
    connect(m_attachmentReader, &Thoughts::HtmlAttachmentReader::keyForwarded, this, [this](const QJsonObject &message) {
        if (m_attachmentShown) handleHtmlKey(message);
    });
    // Links of the PDF (core) open the page here instead of the browser.
    Thoughts::setHtmlAttachmentHandler(m_document, this, [this](const QUrl &link) { openHtmlAttachmentLink(link); });
    // The pencil on the page draws on it, where it is shown (document-feedback.md 10.1).
    m_pageView->setHtmlPagePencil([this] { drawOnAttachmentPage(); });
    // A newer version of the shown page (Sync): shown in its place, once the writes settled.
    m_attachmentWatcher = new KDirWatch(this);
    m_attachmentFollowTimer = new QTimer(this);
    m_attachmentFollowTimer->setSingleShot(true);
    m_attachmentFollowTimer->setInterval(750);
    connect(m_attachmentFollowTimer, &QTimer::timeout, this, &Part::followHtmlAttachmentSource);
    for (const auto signal : {&KDirWatch::dirty, &KDirWatch::created, &KDirWatch::deleted})
        connect(m_attachmentWatcher, signal, m_attachmentFollowTimer, qOverload<>(&QTimer::start));
}

void Part::watchHtmlAttachmentSource()
{
    if (!m_attachmentWatcher) return;
    // The pointers of this PDF's source bundles, which say which version of the page it links.
    QStringList files;
    if (m_attachmentReader->isOpen() && url().isLocalFile() && !m_webTab) {
        const QString pointer = QStringLiteral("documents/") + QFileInfo(localFilePath()).fileName() + QStringLiteral(".json");
        for (const QString &root : Thoughts::htmlAttachmentBundleRoots(localFilePath())) files.append(QDir::cleanPath(QDir(root).filePath(pointer)));
    }
    if (files == m_attachmentWatchedFiles) return;
    for (const QString &file : std::as_const(m_attachmentWatchedFiles)) m_attachmentWatcher->removeFile(file);
    m_attachmentWatchedFiles = files;
    for (const QString &file : std::as_const(m_attachmentWatchedFiles)) m_attachmentWatcher->addFile(file);
    if (files.isEmpty()) {
        m_attachmentFollowTimer->stop();
        m_attachmentFollowPending = false;
    }
}

void Part::followHtmlAttachmentSource()
{
    if (!m_attachmentReader || !m_attachmentShown || !m_attachmentReader->isOpen()) return;
    // A card presented on the page keeps it until the review moves on (clearReviewMask).
    // So does a drawing under way, until it is saved or cancelled.
    if (m_attachmentReviewShown || !m_attachmentReader->reviewCardId().isEmpty() || m_pageDrawing.active) {
        m_attachmentFollowPending = true;
        return;
    }
    m_attachmentFollowPending = false;
    const auto shown = m_attachmentReader->target();
    QString error;
    const auto newest = resolveHtmlPage(shown.path, &error);
    // No longer in the bundle (it stays as it is), or the version shown (also from another copy).
    if (!newest.isValid() || (newest.sha256.isEmpty() ? newest.file == shown.file : newest.sha256 == shown.sha256)) {
        setNewerPageVersion(nullptr);
        return;
    }
    // A live page shows its address, not a version to read: it follows at once.
    if (m_attachmentReader->isLive() || Thoughts::LivePage::stubAddressOfFile(newest.file).isValid()) {
        replaceShownPage(newest, true);
        return;
    }
    // As a PDF: the version on screen stays, its tab is marked, the bar offers the newest.
    setNewerPageVersion(&newest);
}

void Part::replaceShownPage(const Thoughts::HtmlAttachmentTarget &newest, bool announce)
{
    const int generation = ++m_attachmentFollowGeneration;
    QPointer<Part> self(this);
    const auto replace = [self, generation, newest, announce](const QJsonObject &position) {
        if (!self || generation != self->m_attachmentFollowGeneration || !self->m_attachmentShown || !self->m_attachmentReader->isOpen()) return;
        self->m_attachmentVersions.remove(newest.path);
        QString error;
        if (!self->showHtmlAttachment(newest, self->m_attachmentForReview, &error)) {
            qWarning().noquote() << "HTML page" << newest.path << "could not show its newest version:" << error;
            return;
        }
        if (!self->m_attachmentReader->isLive()) self->m_attachmentReader->restorePosition(position);
        if (!announce) return;
        const QString notice = i18n("This page was updated to its newest version.");
        self->m_attachmentView->setNotice(notice, QString());
        QTimer::singleShot(5000, self, [self, notice] {
            if (self && self->m_attachmentView->notice() == notice) self->m_attachmentView->setNotice(QString(), QString());
        });
    };
    // Where the reader is in the page now (a live page, or one not loaded yet, starts at its top).
    if (m_attachmentReader->isLive() || !m_attachmentReader->isReady()) {
        replace({});
        return;
    }
    m_attachmentView->call(QStringLiteral("getPosition"), {}, [replace](bool ok, const QJsonValue &result, const QString &) {
        replace(ok ? result.toObject() : QJsonObject());
    });
}

void Part::setNewerPageVersion(const Thoughts::HtmlAttachmentTarget *newest)
{
    const bool before = !m_newerPageFile.isEmpty();
    m_newerPagePath = newest ? newest->path : QString();
    m_newerPageFile = newest ? newest->file : QString();
    m_newerPageSha256 = newest ? newest->sha256 : QString();
    updateNewerPageNotice();
    if (before != !m_newerPageFile.isEmpty()) Q_EMIT keptVersionChanged(!m_newerPageFile.isEmpty());
}

void Part::updateNewerPageNotice()
{
    if (!m_attachmentView) return;
    const QString notice = i18n("A newer version of this page is ready.");
    // The Undo of a deleted feedback and a review's notices come first.
    if (m_attachmentFeedbackUndo || m_attachmentReviewShown) return;
    if (!m_newerPageFile.isEmpty() && m_attachmentShown) {
        m_attachmentView->setNotice(notice, i18n("Show Newest Version"));
    } else if (m_attachmentView->notice() == notice) {
        m_attachmentView->setNotice(QString(), QString());
    }
}

bool Part::keepsEarlierPageVersion() const
{
    return m_attachmentShown && !m_newerPageFile.isEmpty();
}

bool Part::showNewestPageVersion()
{
    if (!keepsEarlierPageVersion()) return false;
    Thoughts::HtmlAttachmentTarget newest;
    newest.path = m_newerPagePath;
    newest.file = m_newerPageFile;
    newest.sha256 = m_newerPageSha256;
    // The newest again: another Sync may have brought a later one since.
    QString error;
    const auto latest = resolveHtmlPage(newest.path, &error);
    replaceShownPage(latest.isValid() ? latest : newest, false);
    return true;
}

namespace
{
Thoughts::HtmlAttachmentReader::Owner attachmentOwner(const QString &pdfPath, const QString &docsRoot)
{
    Thoughts::HtmlAttachmentReader::Owner owner;
    owner.pdfPath = pdfPath;
    owner.pdfStem = QFileInfo(pdfPath).completeBaseName();
    // The Library's PDF (the generation the link is in), not the bytes of a locally annotated copy.
    const auto info = Thoughts::HtmlEdition::libraryInfo(pdfPath);
    owner.pdfSha256 = info.pdfSha256.toLower();
    owner.documentId = info.documentId;
    if (owner.documentId.isEmpty()) owner.documentId = Thoughts::DocumentIdentityStore(docsRoot).forFile(pdfPath).value(QStringLiteral("document_id")).toString();
    if (!Thoughts::HtmlEdition::isSha256(owner.pdfSha256)) {
        QFile file(pdfPath);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (file.open(QIODevice::ReadOnly) && hash.addData(&file)) owner.pdfSha256 = QString::fromLatin1(hash.result().toHex());
    }
    return owner;
}
}

bool Part::webTabsAvailable() const
{
    return Thoughts::HtmlLiveWebView::available() || s_withoutWebViewForTesting;
}

void Part::setHtmlAttachmentsWithoutWebViewForTesting(bool inside)
{
    s_withoutWebViewForTesting = inside;
}

void Part::setLivePageAnswerForTesting(int answer)
{
    s_livePageAnswerForTesting = answer;
}

void Part::setLivePagePictureForTesting(const QImage &picture)
{
    s_livePagePictureForTesting = picture;
}

Thoughts::HtmlAttachmentTarget Part::resolveHtmlPage(const QString &path, QString *error) const
{
    return resolvedPage(path, localFilePath(), m_docsRenderRoot, error);
}

bool Part::wantsHtmlAttachmentTab(const QString &path) const
{
    // The app (the shell takes the request): a tab of its own. A page's tab shows its own page;
    // another page of the document gets a tab of its own too.
    return m_attachmentReader && (!m_attachmentTab || path != m_attachmentTabPath)
        && isSignalConnected(QMetaMethod::fromSignal(&Part::requestHtmlAttachmentTab));
}

bool Part::openHtmlAttachmentLink(const QUrl &link)
{
    const QString path = Thoughts::htmlAttachmentPath(link);
    if (path.isEmpty()) {
        displayInfoMessage(i18n("This HTML attachment link is invalid."), KMessageWidget::Warning, 5000);
        return false;
    }
    QString error;
    const bool webView = Thoughts::HtmlDocumentView::webViewAvailable() || s_withoutWebViewForTesting;
    // A live page needs only a web view of its own (HtmlLiveWebView): Windows has that without Qt WebView.
    const auto live = m_attachmentReader && !webView && Thoughts::HtmlLiveWebView::available() ? resolveHtmlPage(path, &error) : Thoughts::HtmlAttachmentTarget();
    const bool liveOnly = live.isValid() && Thoughts::LivePage::stubAddressOfFile(live.file).isValid();
    if ((!webView && !liveOnly) || !m_attachmentReader) {
        // No web view in this build: the browser, as before.
        if (!Thoughts::openHtmlAttachment(link, QUrl::fromLocalFile(localFilePath()), &error)) {
            displayInfoMessage(error, KMessageWidget::Warning, 6000);
            return false;
        }
        return true;
    }
    const auto target = liveOnly ? live : resolveHtmlPage(path, &error);
    if (!target.isValid()) {
        displayInfoMessage(error, KMessageWidget::Warning, 6000);
        return false;
    }
    // In the app the page gets a tab of its own; the document stays where it was in this one.
    if (wantsHtmlAttachmentTab(target.path)) {
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), target.path}});
        return true;
    }
    if (!showHtmlAttachment(target, false, &error)) {
        displayInfoMessage(error, KMessageWidget::Warning, 6000);
        return false;
    }
    return true;
}

bool Part::openHtmlAttachmentTab(const QUrl &pdf, const QJsonObject &request)
{
    const QString path = str(request, QStringLiteral("path"));
    if (!m_attachmentReader || m_document->isOpened() || path.isEmpty()) return false;
    // A web tab: a web address a link opened, of the document the link was in (an agent note's
    // link has none).
    const bool web = Thoughts::LivePage::isWebPagePath(path);
    if (web && !webTabsAvailable()) return false;
    // Before the PDF opens: a page's tab never loads the document's HTML edition.
    m_attachmentTab = true;
    m_webTab = web;
    m_webTabBack.clear();
    m_webTabForward.clear();
    m_attachmentTabPath = path;
    m_attachmentView->setAttachmentBar(i18n("Close"), web ? i18n("Close this web page") : i18n("Close this page and go back to the document"));
    if (((!web || !pdf.isEmpty()) && !openUrl(pdf)) || !showInHtmlAttachmentTab(request)) {
        leaveHtmlAttachmentTab();
        return false;
    }
    return true;
}

bool Part::showInHtmlAttachmentTab(const QJsonObject &request)
{
    if (!m_attachmentTab || (!m_document->isOpened() && !m_webTab)) return false;
    if (m_webTab) {
        // The address asked for (a text fragment too), else the page's own.
        QUrl address(str(request, QStringLiteral("address")));
        if (Thoughts::LivePage::webPagePath(address) != str(request, QStringLiteral("path"))) address = QUrl(str(request, QStringLiteral("path")));
        QString error;
        if (!showWebPage(address, &error)) {
            displayInfoMessage(error, KMessageWidget::Warning, 6000);
            return false;
        }
        const QString feedbackId = str(request, QStringLiteral("feedback_id"));
        if (!feedbackId.isEmpty()) {
            if (m_pageView->documentFeedback()->record(feedbackId).isEmpty()) refreshDocumentFeedback();
            if (!m_pageView->documentFeedback()->record(feedbackId).isEmpty()) showFeedback(feedbackId, request.value(QStringLiteral("edit")).toBool());
        }
        return true;
    }
    const QJsonObject card = request.value(QStringLiteral("card")).toObject();
    if (!card.isEmpty()) return showHtmlAttachmentCard(card);
    const QString feedbackId = str(request, QStringLiteral("feedback_id"));
    if (!feedbackId.isEmpty()) {
        // A tab just opened reads its document's feedback a moment later (openFile).
        if (m_pageView->documentFeedback()->record(feedbackId).isEmpty()) refreshDocumentFeedback();
        if (!m_pageView->documentFeedback()->record(feedbackId).isEmpty()) {
            showFeedback(feedbackId, request.value(QStringLiteral("edit")).toBool());
            return m_attachmentShown;
        }
    }
    QString error;
    const auto target = resolveHtmlPage(str(request, QStringLiteral("path")), &error);
    // A link of another page may name a page state of this one ("#slide=3").
    if (!target.isValid() || !showHtmlAttachment(target, false, &error, str(request, QStringLiteral("hash")))) {
        displayInfoMessage(error, KMessageWidget::Warning, 6000);
        return false;
    }
    return true;
}

void Part::leaveHtmlAttachmentTab()
{
    if (!m_attachmentTab) return;
    m_attachmentTab = false;
    m_attachmentTabPath.clear();
    m_webTab = false;
    m_webTabShown.clear();
    m_webTabBack.clear();
    m_webTabForward.clear();
    m_attachmentView->setAttachmentBar(i18n("Back"), i18n("Back to the document"));
    closeHtmlAttachment();
    if (m_htmlReader && m_document->isOpened() && url().isLocalFile()) m_htmlReader->setDocument(localFilePath());
}

void Part::openHtmlAttachmentInBrowser()
{
    openAttachmentInBrowser();
}

Thoughts::HtmlAttachmentTarget Part::webPageTarget(const QUrl &address, QString *error) const
{
    Thoughts::HtmlAttachmentTarget target;
    const QString path = Thoughts::LivePage::webPagePath(address);
    const QByteArray stub = path.isEmpty() ? QByteArray() : Thoughts::LivePage::stubHtml(address, address.host());
    if (stub.isEmpty()) {
        if (error) *error = i18n("Thoughts cannot show %1 in a tab.", address.toDisplayString());
        return target;
    }
    // The stub a Library live page of this address would have, in the cache (never in the Library):
    // it names the address, a text fragment too.
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/web-pages");
    const QString file = folder + QLatin1Char('/') + QString::fromLatin1(QCryptographicHash::hash(stub, QCryptographicHash::Sha256).toHex()) + QStringLiteral(".html");
    if (!QFileInfo::exists(file)) {
        QDir().mkpath(folder);
        QSaveFile out(file);
        if (!out.open(QIODevice::WriteOnly) || out.write(stub) != stub.size() || !out.commit()) {
            if (error) *error = i18n("The web page could not be prepared: %1", out.errorString());
            return target;
        }
    }
    target.path = path;
    target.file = file;
    // Its page version is its address (each load a version of it, as for live pages).
    target.sha256 = Thoughts::LivePage::webPageSha256(path);
    return target;
}

bool Part::showWebPage(const QUrl &address, QString *error)
{
    if (!m_webTab) return false;
    const auto target = webPageTarget(address, error);
    if (!target.isValid()) return false;
    const QString before = m_attachmentTabPath;
    const QString title = m_attachmentTitle;
    if (!showHtmlAttachment(target, false, error)) return false;
    // The same page keeps the title it learnt.
    if (before == target.path && !title.isEmpty()) m_attachmentTitle = title;
    m_webTabShown = address;
    m_attachmentTabPath = target.path;
    // The tab is this page's now (a link followed in it): the shell finds it, and reopens it, by it.
    if (!property("thoughtsHtmlAttachmentTab").toString().isEmpty()) setProperty("thoughtsHtmlAttachmentTab", target.path);
    updateLivePageBar();
    if (before != target.path || m_attachmentTitle.isEmpty()) Q_EMIT htmlAttachmentTitleChanged();
    return true;
}

bool Part::stepWebTabSites(bool forward)
{
    QList<QUrl> &from = forward ? m_webTabForward : m_webTabBack;
    QList<QUrl> &to = forward ? m_webTabBack : m_webTabForward;
    if (!m_webTab || from.isEmpty()) return false;
    const QUrl current = m_webTabShown;
    const QUrl target = from.takeLast();
    QString error;
    if (!showWebPage(target, &error)) {
        displayInfoMessage(error, KMessageWidget::Warning, 6000);
        updateViewActions();
        return true;
    }
    if (current.isValid()) to.append(current);
    updateViewActions();
    return true;
}

void Part::readWebPageTitle()
{
    if (!m_webTab || !m_attachmentReader->isLive()) return;
    const QString path = m_attachmentReader->target().path;
    QPointer<Part> self(this);
    m_attachmentView->callLive(QStringLiteral("return document.title || '';"), {}, [self, path](bool ok, const QString &result, const QString &) {
        if (!self || !self->m_webTab || self->m_attachmentReader->target().path != path) return;
        const QString shown = self->m_webTabShown.isValid() ? self->m_webTabShown.host() : QUrl(path).host();
        const QString title = ok ? result.simplified().left(200) : QString();
        const QString name = title.isEmpty() ? shown : title;
        if (name == self->m_attachmentTitle) return;
        self->m_attachmentTitle = name;
        Q_EMIT self->htmlAttachmentTitleChanged();
    });
}

bool Part::showHtmlAttachment(const Thoughts::HtmlAttachmentTarget &target, bool forReview, QString *error, const QString &hash)
{
    if (!m_attachmentReader || !m_documentStack) return false;
    // Another page, or another version of it: a drawing under way stops (Save first to keep it).
    if (m_pageDrawing.active && (target.path != m_pageDrawing.path || target.sha256 != m_pageDrawing.sha256)) endPageDrawing(i18n("The page changed: the drawing was not saved."));
    if (target.path != m_attachmentReader->target().path) m_pendingPageDrawing.clear();
    const auto owner = attachmentOwner(localFilePath(), m_docsRenderRoot);
    // A live page's stub: its address instead, once the user agreed to its origin on this computer.
    const QUrl live = target.isValid() ? Thoughts::LivePage::stubAddressOfFile(target.file) : QUrl();
    if (live.isValid()) {
        const bool canShow = Thoughts::HtmlLiveWebView::available() || s_withoutWebViewForTesting;
        // A web page a link opened: the reader's click was the consent.
        const bool allowed = (m_webTab && Thoughts::LivePage::isWebPagePath(target.path)) || Thoughts::LivePage::originAllowed(Thoughts::LivePage::origin(live));
        const bool same = m_attachmentReader->isLive() && m_attachmentReader->target().path == target.path && m_attachmentReader->liveAddress() == live;
        // Before the view loads: a load that fails at once reports it.
        if (!same || (m_liveState == LiveConsent && allowed)) m_liveState = !canShow ? LiveUnavailable : allowed ? LiveLoading : LiveConsent;
        if (!m_attachmentReader->openLive(target, owner, live, canShow && allowed)) {
            if (error) *error = i18n("This live page could not be opened.");
            return false;
        }
        if (m_liveState == LiveConsent || m_liveState == LiveUnavailable) showLiveMessage();
    } else {
        if (!m_attachmentReader->open(target, owner, error, hash)) return false;
        m_liveState.clear();
    }
    m_attachmentTitle = attachmentTitle(target);
    m_attachmentReader->setCards(m_sidebarCardRecords);
    m_attachmentReader->setFeedback(m_pageView->documentFeedback()->records());
    if (!m_attachmentShown) {
        m_attachmentShown = true;
        m_attachmentForReview = forReview;
        m_documentStack->setCurrentWidget(m_attachmentView);
        // The review panel floats over a native web view (see htmlViewActiveChanged); a live page's
        // is one too.
        widget()->setProperty("thoughtsNativeDocumentView", Thoughts::HtmlDocumentView::webViewAvailable() || (live.isValid() && Thoughts::HtmlLiveWebView::available()));
        if (QWidget *container = widget()->findChild<QWidget *>(QStringLiteral("thoughtsPageSplitter"))) container->parentWidget()->setFocusProxy(m_attachmentView);
    } else if (!forReview) {
        // Opened by the user: it stays when the review ends.
        m_attachmentForReview = false;
    }
    // The version shown now is the newest there is (or another page).
    setNewerPageVersion(nullptr);
    if (!m_attachmentReviewShown) m_attachmentView->setNotice(QString(), QString());
    updateToolsForShownView();
    // New cards only where the server keeps them (asked once per run, last answer offline).
    if (m_fedoraRepository) {
        m_attachmentCardsSupported = m_fedoraRepository->knownServerCapabilities().contains(AttachmentCardsCapability);
        QPointer<Part> self(this);
        m_fedoraRepository->queryServerCapabilities(this, [self](const QStringList &capabilities) {
            if (!self) return;
            self->m_attachmentCardsSupported = capabilities.contains(AttachmentCardsCapability);
            self->updateAttachmentSelectionAction();
        });
    }
    updateAttachmentSelectionAction();
    updateLivePageBar();
    watchHtmlAttachmentSource();
    return true;
}

void Part::showLiveMessage()
{
    if (!m_attachmentReader->isLive()) return;
    const QUrl address = m_attachmentReader->liveAddress();
    if (m_liveState == LiveConsent) {
        // Ask once per origin (html-live-pages.md §2); Open is remembered for it on this computer.
        m_attachmentView->showMessage(i18n("This page loads %1 from the network. Open it?", QUrl(Thoughts::LivePage::origin(address)).toDisplayString()), i18n("Open"),
                                      i18n("Cancel"));
    } else if (m_liveState == LiveUnreachable) {
        // What the web view said (refused, timed out, no such host…), under it.
        const QString why = m_liveError.isEmpty() ? QString() : QLatin1Char('\n') + m_liveError;
        m_attachmentView->showMessage(m_webTab ? i18n("%1 could not be loaded.", address.toDisplayString()) + why
                                               : i18n("This live page is at %1, which this device cannot reach.", address.toDisplayString()) + why,
                                      i18n("Retry"));
    } else if (m_liveState == LiveUnavailable) {
        m_attachmentView->showMessage(i18n("This live page is at %1. Thoughts cannot show live pages on this computer.", address.toDisplayString()), i18n("Open in Browser"));
    }
}

void Part::liveMessageAction()
{
    if (!m_attachmentReader || !m_attachmentReader->isLive()) return;
    if (m_liveState == LiveConsent) {
        Thoughts::LivePage::allowOrigin(Thoughts::LivePage::origin(m_attachmentReader->liveAddress()));
        m_liveState = LiveLoading;
        updateLivePageBar();
        m_attachmentReader->loadLiveNow();
    } else if (m_liveState == LiveUnreachable) {
        reloadLivePage();
    } else if (m_liveState == LiveUnavailable) {
        openAttachmentInBrowser();
    }
}

void Part::liveMessageCancel()
{
    // Not opened: the page's tab closes, a page in place of the document goes back to it.
    if (!m_attachmentReader || !m_attachmentReader->isLive() || m_liveState != LiveConsent) return;
    if (m_attachmentTab) Q_EMIT requestCloseHtmlAttachmentTab();
    else hideHtmlAttachment();
}

void Part::reloadLivePage()
{
    if (!m_attachmentReader || !m_attachmentReader->isLive() || m_liveState == LiveConsent) return;
    if (m_liveState == LiveUnavailable) {
        showLiveMessage();
        return;
    }
    m_liveState = LiveLoading;
    m_liveError.clear();
    updateLivePageBar();
    m_attachmentView->reloadLive();
}

int Part::htmlAttachmentKind() const
{
    using Thoughts::LivePage::PageKind;
    if (!m_attachmentReader || !m_attachmentReader->isOpen()) return -1;
    if (!m_attachmentReader->isLive()) return int(PageKind::Saved);
    if (m_liveState == LiveLoaded) return int(PageKind::LiveAnswering);
    if (m_liveState == LiveUnreachable) return int(PageKind::LiveSilent);
    return int(PageKind::Live);
}

void Part::updatePageKind()
{
    using Thoughts::LivePage::PageKind;
    const int kind = htmlAttachmentKind();
    QIcon icon;
    QString saved;
    QString tip;
    if (kind >= 0) {
        icon = Thoughts::LivePage::pageKindIcon(PageKind(kind), m_attachmentView->palette());
        if (kind == int(PageKind::Saved)) {
            // A snapshot of a live page says where and when it was taken; any other saved page
            // when it last changed, as the Library's date: its Library file, while it is the
            // version shown (the same size), else the version shown.
            const auto target = m_attachmentReader->target();
            const QByteArray head = readPage(target.file, 256 * 1024);
            const QUrl source = Thoughts::LivePage::snapshotSource(head);
            QDateTime at = QDateTime::fromString(Thoughts::LivePage::metaContent(head, QStringLiteral("thoughts-snapshot-at")), Qt::ISODate);
            if (!at.isValid()) {
                const QFileInfo library(QDir(m_docsRenderRoot).filePath(target.path));
                const QFileInfo shown(target.file);
                at = !m_docsRenderRoot.isEmpty() && library.isFile() && library.size() == shown.size() ? library.lastModified() : shown.lastModified();
            }
            const QString when = pageKindDate(at);
            if (source.isValid()) {
                saved = when.isEmpty() ? i18nc("@info the bar of a saved HTML page: where it was taken from", "Saved copy of %1", source.host())
                                       : i18nc("@info the bar of a saved HTML page: where it was taken from, when", "Saved copy of %1 \u00b7 %2", source.host(), when);
                tip = i18n("A saved copy of %1: it opens without the network and stays as it was taken.", source.toDisplayString());
            } else {
                saved = when.isEmpty() ? i18nc("@info the bar of a saved HTML page", "Saved copy")
                                       : i18nc("@info the bar of a saved HTML page: when it last changed", "Saved copy \u00b7 %1", when);
                tip = i18n("A saved copy: it opens without the network.");
            }
        } else {
            tip = kind == int(PageKind::LiveAnswering) ? i18n("A live page: the site as it is now (it answers).")
                : kind == int(PageKind::LiveSilent)    ? i18n("A live page: the site as it is now (it does not answer).")
                                                       : i18n("A live page: the site as it is now.");
        }
    }
    m_attachmentView->setPageKind(icon, saved, tip);
    if (kind == m_shownPageKind) return;
    m_shownPageKind = kind;
    Q_EMIT htmlAttachmentKindChanged();
}

void Part::updateLivePageBar()
{
    if (!m_attachmentView) return;
    updatePageKind();
    const bool live = m_attachmentReader && m_attachmentReader->isLive();
    // A web tab: the address it shows, Reload; no Library page to replace with a snapshot.
    if (live && m_webTab) {
        const QUrl shown = m_webTabShown.isValid() ? m_webTabShown : m_attachmentReader->liveAddress();
        m_attachmentView->setLiveBar(shown.toDisplayString(QUrl::RemoveFragment), false);
        m_attachmentView->setTakeSnapshotAction(false, QString());
        return;
    }
    m_attachmentView->setLiveBar(live ? i18nc("@info the bar of a live HTML page", "Live \u00b7 %1", m_attachmentReader->liveAddress().toDisplayString()) : QString());
    if (!live) return;
    // Saved as the page's file in its folder, which Sync publishes: only where that folder is.
    const QString folder = Thoughts::htmlSourceFolder(m_attachmentReader->target().path);
    const bool here = !folder.isEmpty() && QFileInfo(QDir(m_docsRenderRoot).filePath(folder)).isDir();
    const bool loaded = m_liveState == LiveLoaded;
    const QString tip = m_liveSnapshotBusy ? i18n("Taking a snapshot\u2026")
        : !loaded                          ? i18n("Works once the page is shown.")
        : !here                            ? i18n("This page's folder is not on this computer.")
                                           : i18n("Replace the live page with a snapshot of what it shows now (an embedded page)");
    m_attachmentView->setTakeSnapshotAction(loaded && here && !m_liveSnapshotBusy, tip);
}

void Part::hideHtmlAttachment()
{
    // A page's tab shows its page alone (Close closes the tab).
    if (!m_attachmentShown || !m_documentStack || m_attachmentTab) return;
    endPageDrawing();
    m_pendingPageDrawing.clear();
    m_attachmentShown = false;
    m_attachmentForReview = false;
    const bool html = m_htmlReader && m_htmlReader->isActive();
    m_documentStack->setCurrentWidget(html ? static_cast<QWidget *>(m_htmlView) : static_cast<QWidget *>(m_pageView.data()));
    widget()->setProperty("thoughtsNativeDocumentView", html && Thoughts::HtmlDocumentView::webViewAvailable());
    if (QWidget *container = widget()->findChild<QWidget *>(QStringLiteral("thoughtsPageSplitter")))
        container->parentWidget()->setFocusProxy(html ? static_cast<QWidget *>(m_htmlView) : static_cast<QWidget *>(m_pageView.data()));
    updateToolsForShownView();
}

void Part::updateToolsForShownView()
{
    if (!m_pageView) return;
    m_pageView->setShownInstead(m_attachmentShown ? PageView::ShownInstead::HtmlPage
                                    : htmlViewActive() ? PageView::ShownInstead::HtmlEdition
                                                       : PageView::ShownInstead::Nothing);
    // The newer-version bar is about the PDF: it shows over the page view only.
    updateNewerVersionBar();
}

void Part::closeHtmlAttachment()
{
    if (!m_attachmentReader) return;
    endPageDrawing();
    m_pendingPageDrawing.clear();
    hideHtmlAttachment();
    m_attachmentReviewShown = false;
    setNewerPageVersion(nullptr);
    m_attachmentReader->close();
    m_liveState.clear();
    updateLivePageBar();
    watchHtmlAttachmentSource();
}

void Part::updateAttachmentSelectionAction()
{
    if (!m_attachmentView || !m_attachmentReader) return;
    // A live page has none of the page bridge: cards need an embedded page (its feedback is the
    // reader's own menu, requestLiveSelectionMenu).
    if (m_attachmentReader->isLive()) {
        m_attachmentView->setSelectionAction(i18n("New Review Card…"), true, false, i18n("Works on embedded pages"));
        return;
    }
    const QJsonObject quote = m_attachmentReader->lastSelection().value(QStringLiteral("text_quote")).toObject();
    const bool selected = !str(quote, QStringLiteral("exact")).trimmed().isEmpty();
    const bool reviewing = !m_attachmentReader->reviewCardId().isEmpty();
    const QString tip = !m_attachmentCardsSupported ? i18n("The server does not keep review cards made in HTML pages yet.")
        : reviewing                                 ? i18n("Not during a review.")
        : !selected                                 ? i18n("Select the answer text in the page first.")
                                                    : i18n("Make a review card whose answer is the selected text.");
    m_attachmentView->setSelectionAction(i18n("New Review Card…"), true, m_attachmentCardsSupported && selected && !reviewing, tip);
}

void Part::requestAttachmentCard()
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || m_attachmentReader->isLive() || !m_attachmentCardsSupported || !m_attachmentReader->reviewCardId().isEmpty()) return;
    // The page's current selection (the last message is only a hint and may be stale).
    QPointer<Part> self(this);
    m_attachmentView->call(QStringLiteral("getSelection"), {}, [self](bool ok, const QJsonValue &result, const QString &) {
        if (!self || !self->m_attachmentReader->isOpen()) return;
        const QJsonObject selection = ok && result.isObject() ? result.toObject() : self->m_attachmentReader->lastSelection();
        const QJsonObject fields = Thoughts::HtmlAttachmentReader::newCardFields(selection, self->m_attachmentReader->target());
        if (fields.isEmpty()) {
            self->displayInfoMessage(i18n("Select the answer text in the page first."), KMessageWidget::Information, 3000);
            return;
        }
        const auto owner = self->m_attachmentReader->owner();
        QVariantMap map = fields.toVariantMap();
        map.insert(QStringLiteral("pdf_path"), owner.pdfPath);
        map.insert(QStringLiteral("pdf_stem"), owner.pdfStem);
        map.insert(QStringLiteral("pdf_sha256"), owner.pdfSha256);
        map.insert(QStringLiteral("document_id"), owner.documentId);
        map.insert(QStringLiteral("selected_text"), fields.value(QStringLiteral("text_quote")).toObject().value(QStringLiteral("exact")).toString());
        self->m_attachmentView->call(QStringLiteral("clearSelection"));
        Q_EMIT self->requestHtmlReviewCard(owner.pdfPath, map);
    });
}

void Part::openAttachmentLink(const QUrl &url, bool userGesture)
{
    // An attachment is a page an agent wrote. A link the reader clicked opens in the browser;
    // an address the page went to by itself does not, or the page could send what it shows to
    // any site just by being opened.
    if (userGesture) {
        // This computer's server's page of a Library document opens the document here.
        if (openServerPageLink(url)) return;
        // A web tab is a browser's tab: another site's page in it, mail outside.
        const QString scheme = url.scheme().toLower();
        if (m_webTab && (scheme == QLatin1String("http") || scheme == QLatin1String("https"))) {
            const QUrl from = m_webTabShown;
            QString error;
            if (!showWebPage(url, &error)) {
                displayInfoMessage(error, KMessageWidget::Warning, 6000);
                return;
            }
            // Back comes here again (the new site's web view starts without history).
            if (from.isValid() && from != url) {
                m_webTabBack.append(from);
                if (m_webTabBack.size() > 50) m_webTabBack.removeFirst();
                m_webTabForward.clear();
            }
            updateViewActions();
            return;
        }
        QDesktopServices::openUrl(url);
        return;
    }
    if (attachmentClicksSeen()) {
        displayInfoMessage(i18n("The page tried to open %1 by itself. It was not opened.", url.toDisplayString(QUrl::RemoveQuery | QUrl::RemoveFragment)), KMessageWidget::Warning, 5000);
        return;
    }
#ifndef Q_OS_MACOS
    // Thoughts cannot see the page's clicks here: the reader decides, one question at a time.
    if (m_attachmentLinkQuestion) {
        return;
    }
    m_attachmentLinkQuestion = true;
    const auto answer = KMessageBox::questionTwoActions(widget(), i18n("The page wants to open this address in your browser:\n%1", url.toDisplayString()), i18n("Open Link"),
                                                        KGuiItem(i18n("Open")), KStandardGuiItem::cancel());
    m_attachmentLinkQuestion = false;
    if (answer == KMessageBox::PrimaryAction) {
        QDesktopServices::openUrl(url);
    }
#endif
}

bool Part::attachmentClicksSeen() const
{
#ifdef Q_OS_MACOS
    return true;
#elif defined(THOUGHTS_HAVE_WEBVIEW2)
    // WebView2 says which links the reader clicked, in embedded pages as in live ones.
    return Thoughts::HtmlDocumentView::webViewAvailable();
#else
    // A live page's own web view sees them too.
    return m_attachmentReader && m_attachmentReader->isLive() && Thoughts::HtmlLiveWebView::available();
#endif
}

void Part::openAttachmentPageLink(const QUrl &link, bool userGesture)
{
    // Only from the embedded page shown now (a live page is no page of the Library's folder).
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || m_attachmentReader->isLive()) return;
    const auto page = Thoughts::htmlPageLink(link, m_attachmentReader->target().path);
    if (!page.isValid()) {
        displayInfoMessage(i18n("This HTML attachment link is invalid."), KMessageWidget::Warning, 5000);
        return;
    }
    // As a web link: the reader's click opens the page, the page's own script does not (it could
    // open the folder's pages in tab after tab).
    const QString name = QFileInfo(page.path).fileName();
    if (!userGesture) {
        if (attachmentClicksSeen()) {
            displayInfoMessage(i18n("The page tried to open %1 by itself. It was not opened.", name), KMessageWidget::Warning, 5000);
            return;
        }
        // Thoughts cannot see the page's clicks here: the reader decides, one question at a time.
        if (m_attachmentLinkQuestion) return;
        m_attachmentLinkQuestion = true;
        const auto answer = KMessageBox::questionTwoActions(widget(), i18n("The page wants to open the page %1.", name), i18n("Open Page"), KGuiItem(i18n("Open")),
                                                            KStandardGuiItem::cancel());
        m_attachmentLinkQuestion = false;
        if (answer != KMessageBox::PrimaryAction) return;
    }
    // Then as a link of the PDF opens it: a page this document's Sync brought, in a tab of its own.
    QString error;
    const auto target = resolveHtmlPage(page.path, &error);
    if (!target.isValid()) {
        displayInfoMessage(error, KMessageWidget::Warning, 6000);
        return;
    }
    if (wantsHtmlAttachmentTab(target.path)) {
        QJsonObject request{{QStringLiteral("path"), target.path}};
        if (!page.hash.isEmpty()) request.insert(QStringLiteral("hash"), page.hash);
        Q_EMIT requestHtmlAttachmentTab(request);
        return;
    }
    // Its own page in its tab (a place of it), or the page in place of the document (no shell).
    if (!showHtmlAttachment(target, false, &error, page.hash)) displayInfoMessage(error, KMessageWidget::Warning, 6000);
}

void Part::openAttachmentInBrowser()
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen()) return;
    // A live page is at its address.
    if (m_attachmentReader->isLive()) {
        const QUrl address = m_webTab && m_webTabShown.isValid() ? m_webTabShown : m_attachmentReader->liveAddress();
        if (!QDesktopServices::openUrl(address)) displayInfoMessage(i18n("Could not open the default browser."), KMessageWidget::Warning, 5000);
        return;
    }
    QUrl url = Thoughts::serveHtmlAttachmentFile(m_attachmentReader->target().file);
    // The tab shown here (the page's #hash), when it has one.
    const QString hash = str(m_attachmentReader->pageState(), QStringLiteral("hash"));
    if (url.isValid() && hash.startsWith(QLatin1Char('#')) && hash.size() > 1) url.setFragment(hash.mid(1));
    if (!url.isValid() || !QDesktopServices::openUrl(url)) displayInfoMessage(i18n("Could not open the default browser."), KMessageWidget::Warning, 5000);
}

namespace
{
// The attachment of a card or feedback: the current version at its path, else the version it was
// made on. Also that version when the page is live now: cards and feedback need an embedded page.
Thoughts::HtmlAttachmentTarget namedAttachment(const QJsonObject &ref, const QString &pdfPath, const QString &docsRoot, QString *error)
{
    const QString path = str(ref, QStringLiteral("path"));
    auto target = resolvedPage(path, pdfPath, docsRoot, error);
    const QString sha = str(ref, QStringLiteral("sha256"));
    const bool liveNow = target.isValid() && target.sha256 != sha && Thoughts::LivePage::stubAddressOfFile(target.file).isValid();
    if ((!target.isValid() || liveNow) && Thoughts::isHtmlSourcePath(path)) {
        const QString file = Thoughts::htmlAttachmentObject(sha, pdfPath);
        if (!file.isEmpty()) target = {path, file, sha};
    }
    return target;
}

Thoughts::HtmlAttachmentTarget cardAttachment(const QJsonObject &card, const QString &pdfPath, const QString &docsRoot, QString *error)
{
    return namedAttachment(card.value(QStringLiteral("primary")).toObject().value(QStringLiteral("html_attachment")).toObject(), pdfPath, docsRoot, error);
}
}

void Part::addAttachmentMenuActions(QMenu *menu, const QJsonObject &message)
{
    const QJsonObject quote = message.value(QStringLiteral("selection")).toObject().value(QStringLiteral("text_quote")).toObject();
    const bool reviewing = !m_attachmentReader->reviewCardId().isEmpty();
    if (!str(quote, QStringLiteral("exact")).trimmed().isEmpty()) {
        if (!reviewing && m_pageView->documentFeedback()->hasDocument()) {
            const QString liked = Thoughts::ReviewCardFeedback::positive();
            const QString disliked = Thoughts::ReviewCardFeedback::negative();
            menu->addAction(i18n("Like"), this, [this, liked] { giveAttachmentFeedback(liked, false); })->setObjectName(QStringLiteral("attachmentFeedbackLike"));
            menu->addAction(i18n("Dislike"), this, [this, disliked] { giveAttachmentFeedback(disliked, false); })->setObjectName(QStringLiteral("attachmentFeedbackDislike"));
            menu->addAction(i18n("Comment…"), this, [this, liked] { giveAttachmentFeedback(liked, true, Thoughts::DocumentFeedback::other()); })->setObjectName(QStringLiteral("attachmentFeedbackComment"));
            menu->addSeparator();
        }
        if (!reviewing && m_attachmentCardsSupported) {
            menu->addAction(i18n("New Review Card…"), this, &Part::requestAttachmentCard)->setObjectName(QStringLiteral("attachmentNewCard"));
        }
        menu->addAction(QIcon::fromTheme(QStringLiteral("edit-copy")), i18n("Copy"), this, [this] {
            m_attachmentView->call(QStringLiteral("copySelection"), {}, [](bool ok, const QJsonValue &result, const QString &) {
                if (ok && !result.toString().isEmpty()) QGuiApplication::clipboard()->setText(result.toString());
            });
        })->setObjectName(QStringLiteral("attachmentCopy"));
    }
    if (reviewing) return;
    QSet<QString> seen;
    const QJsonArray items = message.value(QStringLiteral("items")).toArray();
    for (const QJsonValue &value : items) {
        const QString id = str(value.toObject(), QStringLiteral("id"));
        if (str(value.toObject(), QStringLiteral("kind")) != QLatin1String("feedback") || seen.contains(id)) continue;
        seen.insert(id);
        if (seen.size() == 1 && !menu->isEmpty()) menu->addSeparator();
        const QPoint at = attachmentClick(message);
        menu->addAction(i18n("Edit Feedback…"), this, [this, id, at] { m_pageView->openDocumentFeedbackEditor(id, QRect(at, QSize(1, 1))); })
            ->setObjectName(QStringLiteral("attachmentEditFeedback"));
    }
}

void Part::showAttachmentContextMenu(const QJsonObject &message)
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen()) return;
    QMenu menu(widget());
    addAttachmentMenuActions(&menu, message);
    if (!menu.isEmpty()) menu.exec(attachmentClick(message));
}

QPoint Part::attachmentClick(const QJsonObject &message) const
{
    // At the click (viewport CSS px = Qt logical px of the web view), else at the cursor.
    const QJsonArray point = message.value(QStringLiteral("point")).toArray();
    if (point.size() != 2 || !m_attachmentView->webContainer()) return QCursor::pos();
    return m_attachmentView->webContainer()->mapToGlobal(QPoint(point.at(0).toInt(), point.at(1).toInt()));
}

void Part::giveAttachmentFeedback(const QString &polarity, bool withComment, const QString &kind)
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || !m_attachmentReader->reviewCardId().isEmpty()) return;
    // The page's current selection (the last message is only a hint and may be stale).
    QPointer<Part> self(this);
    m_attachmentView->call(QStringLiteral("getSelection"), {}, [self, polarity, withComment, kind](bool ok, const QJsonValue &result, const QString &) {
        if (!self || !self->m_attachmentReader->isOpen()) return;
        self->saveAttachmentFeedback(polarity, ok && result.isObject() ? result.toObject() : self->m_attachmentReader->lastSelection(), withComment, kind);
    });
}

void Part::saveAttachmentFeedback(const QString &polarity, const QJsonObject &selection, bool withComment, const QString &kind, const QJsonArray &pictures)
{
    auto *overlay = m_pageView->documentFeedback();
    QJsonObject fields = Thoughts::HtmlAttachmentReader::newCardFields(selection, m_attachmentReader->target());
    // A live page's load (saveLiveFeedback), which the anchor keeps (html-live-pages.md §2.1).
    if (!fields.isEmpty() && selection.value(QStringLiteral("live")).isObject()) fields.insert(QStringLiteral("live"), selection.value(QStringLiteral("live")));
    if (fields.isEmpty() || !overlay->hasDocument()) {
        displayInfoMessage(fields.isEmpty() ? i18n("Select the text in the page first.") : i18n("Feedback needs a Library document."), KMessageWidget::Information, 3000);
        return;
    }
    const QJsonObject anchor = Thoughts::DocumentFeedback::attachmentAnchor(fields, overlay->documentId(), overlay->pdfSha256());
    auto make = [anchor, overlay](const QString &chosenPolarity, const QString &comment) {
        QJsonObject record = Thoughts::FeedbackVersion::stamped(Thoughts::DocumentFeedback::create(chosenPolarity, comment, anchor, Thoughts::Platform::reviewOriginId()),
                                                                overlay->reviewVersion());
        record.insert(QStringLiteral("view"), Thoughts::DocumentFeedback::attachmentView());
        return record;
    };
    auto save = [this, overlay](const QJsonObject &record) {
        QString error = Thoughts::DocumentFeedback::validationError(record);
        if (!error.isEmpty() || !overlay->write(record, &error)) {
            displayInfoMessage(i18n("The feedback could not be saved: %1", error), KMessageWidget::Error, 5000);
            return;
        }
        clearAttachmentSelection();
        if (showAnnotationsForNewEntry()) m_reviewsWidget->selectFeedback(str(record, QStringLiteral("feedback_id")));
    };
    if (!withComment) {
        save(Thoughts::DocumentFeedback::withPictures(make(polarity, QString()), pictures));
        return;
    }
    // Nothing is saved until Save; the pictures are in the editor, to keep or remove.
    QJsonObject draft = Thoughts::DocumentFeedback::withPictures(Thoughts::DocumentFeedback::withKind(make(polarity, QString()), kind), pictures);
    draft.insert(QStringLiteral("feedback_id"), QString());
    // A question is asked, never kept (27 Nov 2026); one closed without asking comes back here.
    if (kind == Thoughts::DocumentFeedback::question() && !m_pageView->unsentQuestion().isEmpty()) draft.insert(QStringLiteral("comment"), m_pageView->unsentQuestion());
    auto *editor = new Thoughts::ReviewFeedbackEditor(draft, true, widget(), true);
    editor->setAttribute(Qt::WA_DeleteOnClose);
    editor->enablePictures(m_pageView->feedbackPictureStore());
    editor->enableStar();
    editor->setAskAvailable(true);
    const QString quote = selection.value(QStringLiteral("text_quote")).toObject().value(QStringLiteral("exact")).toString();
    connect(editor, &Thoughts::ReviewFeedbackEditor::askRequested, this, [this, quote](const QString &question) {
        m_pageView->setUnsentQuestion(QString());
        clearAttachmentSelection();
        askDocumentQuestion(PageView::questionRequest(question, quote, {}, true));
    });
    connect(editor, &Thoughts::ReviewFeedbackEditor::unsentQuestion, this, [this](const QString &text) { m_pageView->setUnsentQuestion(text); });
    connect(editor, &Thoughts::ReviewFeedbackEditor::saveRequested, this, [make, save, editor](const QString &chosen, const QString &comment) {
        save(Thoughts::DocumentFeedback::withStar(
            Thoughts::DocumentFeedback::withPictures(
                Thoughts::DocumentFeedback::withKind(make(editor->kind().isEmpty() ? chosen : Thoughts::ReviewCardFeedback::positive(), Thoughts::ReviewCardFeedback::cleanComment(comment)), editor->kind()),
                editor->pictures()),
            editor->starred()));
        editor->close();
    });
    editor->popupAt(QRect(QCursor::pos(), QSize(1, 1)));
}

void Part::clearAttachmentSelection()
{
    if (!m_attachmentReader->isLive()) {
        m_attachmentView->call(QStringLiteral("clearSelection"));
        return;
    }
    // As the reader's click elsewhere would (the page sees only that its selection went).
    m_attachmentView->callLive(QStringLiteral("const selection = window.getSelection(); if (selection) selection.removeAllRanges(); return '';"), {},
                               [](bool, const QString &, const QString &) {});
}

bool Part::showsLivePage(const Thoughts::HtmlAttachmentTarget &target, const QUrl &address) const
{
    return m_attachmentShown && m_attachmentReader->isLive() && m_attachmentReader->liveAddress() == address && m_attachmentReader->target().path == target.path
        && m_attachmentReader->target().sha256 == target.sha256;
}

void Part::requestLiveSelectionMenu()
{
    if (!m_attachmentReader || !m_attachmentReader->isLive() || !m_attachmentShown) return;
    // Where the reader clicked: the menu waits for the selection, a moment.
    const QPoint at = QCursor::pos();
    const auto target = m_attachmentReader->target();
    const QUrl address = m_attachmentReader->liveAddress();
    QPointer<Part> self(this);
    m_attachmentReader->readLiveSelection([self, at, target, address](const QJsonObject &selection) {
        if (!self || !self->showsLivePage(target, address)) return;
        QMenu menu(self->widget());
        self->addLiveSelectionMenuActions(&menu, selection);
        menu.exec(at);
    });
}

bool Part::liveSelectionFeedbackOffered() const
{
    // As on an embedded page: feedback needs a Library document, and none during a review.
    return m_attachmentReader && m_attachmentReader->isLive() && m_attachmentShown && m_attachmentReader->reviewCardId().isEmpty()
        && m_pageView->documentFeedback()->hasDocument();
}

void Part::chooseLiveSelection(const QString &choice)
{
    if (!liveSelectionFeedbackOffered()) return;
    const auto target = m_attachmentReader->target();
    const QUrl address = m_attachmentReader->liveAddress();
    QPointer<Part> self(this);
    m_attachmentReader->readLiveSelection([self, choice, target, address](const QJsonObject &selection) {
        if (!self || !self->showsLivePage(target, address)) return;
        const QJsonObject quote = selection.value(QStringLiteral("text_quote")).toObject();
        if (str(quote, QStringLiteral("exact")).trimmed().isEmpty()) {
            self->m_attachmentView->setNotice(i18n("The selected text could not be read. Select it again."), QString());
            return;
        }
        const QString liked = Thoughts::ReviewCardFeedback::positive();
        if (choice == QLatin1String("like")) self->giveLiveFeedback(liked, false, QString(), selection);
        else if (choice == QLatin1String("dislike")) self->giveLiveFeedback(Thoughts::ReviewCardFeedback::negative(), false, QString(), selection);
        else if (choice == QLatin1String("question")) self->giveLiveFeedback(liked, true, Thoughts::DocumentFeedback::question(), selection);
        else if (choice == QLatin1String("comment")) self->giveLiveFeedback(liked, true, Thoughts::DocumentFeedback::other(), selection);
    });
}

void Part::addLiveSelectionMenuActions(QMenu *menu, const QJsonObject &selection)
{
    const QJsonObject quote = selection.value(QStringLiteral("text_quote")).toObject();
    // As on an embedded page: feedback needs a Library document, and none during a review. A
    // selection that cannot be read (a form field, a frame) has Copy alone.
    if (!str(quote, QStringLiteral("exact")).trimmed().isEmpty() && m_attachmentReader->reviewCardId().isEmpty() && m_pageView->documentFeedback()->hasDocument()) {
        const QString liked = Thoughts::ReviewCardFeedback::positive();
        const QString disliked = Thoughts::ReviewCardFeedback::negative();
        menu->addAction(i18n("Like"), this, [this, liked, selection] { giveLiveFeedback(liked, false, QString(), selection); })
            ->setObjectName(QStringLiteral("attachmentFeedbackLike"));
        menu->addAction(i18n("Dislike"), this, [this, disliked, selection] { giveLiveFeedback(disliked, false, QString(), selection); })
            ->setObjectName(QStringLiteral("attachmentFeedbackDislike"));
        menu->addAction(i18n("Comment…"), this, [this, liked, selection] { giveLiveFeedback(liked, true, Thoughts::DocumentFeedback::other(), selection); })
            ->setObjectName(QStringLiteral("attachmentFeedbackComment"));
        menu->addSeparator();
    }
    // The web view's own Copy, as its menu had it.
    menu->addAction(QIcon::fromTheme(QStringLiteral("edit-copy")), i18n("Copy"), this, [this] { m_attachmentView->copyLiveSelection(); })
        ->setObjectName(QStringLiteral("attachmentCopy"));
}

void Part::giveLiveFeedback(const QString &polarity, bool withComment, const QString &kind, const QJsonObject &selection)
{
    if (!m_attachmentReader || !m_attachmentReader->isLive() || !m_attachmentReader->reviewCardId().isEmpty()) return;
    const auto target = m_attachmentReader->target();
    const QUrl address = m_attachmentReader->liveAddress();
    QPointer<Part> self(this);
    const auto save = [self, polarity, withComment, kind, selection, target, address](const QImage &shown) {
        if (!self || !self->showsLivePage(target, address)) return;
        self->saveLiveFeedback(polarity, selection, withComment, kind, shown);
    };
    // The view as it is now, the passage still selected (html-live-pages.md 2.1): a live page
    // changes. Not taken where the server keeps no pictures.
    if (!livePagePicturesSupported()) save(QImage());
    else if (!s_livePagePictureForTesting.isNull()) save(s_livePagePictureForTesting);
    else m_attachmentView->snapshotPage(save);
}

void Part::saveLiveFeedback(const QString &polarity, const QJsonObject &selection, bool withComment, const QString &kind, const QImage &shown)
{
    if (!m_attachmentReader || !m_attachmentReader->isLive() || !m_attachmentReader->reviewCardId().isEmpty()) return;
    QJsonArray pictures;
    if (livePagePicturesSupported()) {
        QString error = i18n("The web view gave no picture.");
        const QJsonObject picture = shown.isNull() ? QJsonObject() : keepLivePagePicture(shown, &error);
        // The feedback is kept anyway, without its picture.
        if (picture.isEmpty()) qWarning().noquote() << "Live page feedback without its picture:" << error;
        else pictures.append(picture);
    }
    // The load it was given on: after a Reload it is from an earlier version (html-live-pages.md §2.1).
    QJsonObject placed = selection;
    if (!m_liveLoadedAt.isEmpty())
        placed.insert(QStringLiteral("live"), QJsonObject{{QStringLiteral("address"), m_attachmentReader->liveAddress().toString()},
                                                         {QStringLiteral("loaded_at"), m_liveLoadedAt}});
    saveAttachmentFeedback(polarity, placed, withComment, kind, pictures);
}

bool Part::livePagePicturesSupported() const
{
    // The server's last answer (showHtmlAttachment asks it again); without it the record goes without.
    return m_fedoraRepository && m_fedoraRepository->knownServerCapabilities().contains(Thoughts::DocumentFeedback::picturesCapability());
}

QJsonObject Part::keepLivePagePicture(const QImage &shown, QString *error)
{
    // Opaque as on screen (JPEG has no transparency), in the snapshot's own pixels.
    QImage source = shown;
    source.setDevicePixelRatio(1.0);
    QImage flat(source.size(), QImage::Format_RGB32);
    flat.fill(Qt::white);
    {
        QPainter painter(&flat);
        painter.drawImage(0, 0, source);
    }
    QString mediaType;
    const QByteArray bytes = Thoughts::ReviewFeedbackEditor::encodedPicture(flat, false, &mediaType);
    QImage kept;
    kept.loadFromData(bytes);
    if (bytes.isEmpty() || kept.isNull()) {
        if (error) *error = i18n("The picture could not be written.");
        return {};
    }
    const auto store = m_pageView->feedbackPictureStore();
    const QString sha256 = store.keep ? store.keep(bytes, error) : QString();
    if (sha256.isEmpty()) return {};
    return Thoughts::DocumentFeedback::snapshotJson(sha256, mediaType, kept.width(), kept.height());
}

bool Part::requestHtmlAttachmentPicture(const QString &requestId)
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || !m_attachmentShown) return false;
    QPointer<Part> self(this);
    const auto give = [self, requestId](const QImage &picture) {
        if (self) Q_EMIT self->htmlAttachmentPictureReady(requestId, picture);
    };
    // Tests (no web view): the picture they chose, given later as the web view's is.
    if (!s_livePagePictureForTesting.isNull()) {
        QTimer::singleShot(0, this, [give] { give(s_livePagePictureForTesting); });
        return true;
    }
    if (m_attachmentReader->isLive() ? m_liveState != LiveLoaded : !m_attachmentReader->isReady()) return false;
    m_attachmentView->snapshotPage(give);
    return true;
}

void Part::drawOnAttachmentPage()
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || !m_attachmentShown) return;
    // The pencil again: the drawing is done; saved if it changed, else it just stops.
    if (m_pageDrawing.active) {
        m_pageView->setHtmlPageDrawing(true);
        if (!m_pageDrawing.ready || m_pageDrawing.saving) return;
        QPointer<Part> self(this);
        const QString sha256 = m_pageDrawing.sha256;
        m_attachmentView->drawingCall(QStringLiteral("state"), {}, [self, sha256](const QJsonObject &state) {
            if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256 || self->m_pageDrawing.saving) return;
            if (!state.value(QStringLiteral("ok")).toBool()) self->endPageDrawing(i18n("The page changed: the drawing was not saved."));
            else if (state.value(QStringLiteral("count")).toInt() > 0 && state.value(QStringLiteral("changed")).toBool()) self->savePageDrawing();
            else self->endPageDrawing();
        });
        return;
    }
    if (!m_pageView->documentFeedback()->hasDocument()) {
        displayInfoMessage(i18n("Drawings are kept with Library documents, and this page's PDF is not one."), KMessageWidget::Information, 4000);
        return;
    }
    if (!m_attachmentReader->reviewCardId().isEmpty()) {
        displayInfoMessage(i18n("Not during a review."), KMessageWidget::Information, 3000);
        return;
    }
    const bool live = m_attachmentReader->isLive();
    if (live ? m_liveState != LiveLoaded : !m_attachmentReader->isReady()) {
        displayInfoMessage(live && m_liveState != LiveLoading ? i18n("The live page is not shown.") : i18n("The page is still loading."), KMessageWidget::Information, 3000);
        return;
    }
    QPointer<Part> self(this);
    const QString sha256 = m_attachmentReader->target().sha256;
    const auto start = [self, sha256](const QJsonObject &state) {
        if (!self || !self->m_attachmentShown || self->m_attachmentReader->target().sha256 != sha256 || self->m_pageDrawing.active) return;
        self->m_pageDrawing = {};
        self->m_pageDrawing.pageState = state;
        self->startPageDrawing(QString(), {{QStringLiteral("strokes"), QJsonArray()}}, QRectF(), false);
    };
    // A live page has no viewer to ask for its state (its own address is its place).
    if (live) {
        start(QJsonObject());
        return;
    }
    // The page state now (its tab): the drawing belongs to it.
    m_attachmentView->call(QStringLiteral("getPageState"), {}, [self, start](bool ok, const QJsonValue &result, const QString &) {
        if (self) start(ok && result.isObject() ? result.toObject() : self->m_attachmentReader->pageState());
    });
}

QJsonObject Part::pageDrawingPen() const
{
    const QString colour = Thoughts::DocumentFeedback::strokeColour(Okular::Settings::pencilColor());
    // The pencil's own blue as on a light page: pages are drawn as their authors made them.
    const QString shown = colour.isEmpty() ? Thoughts::ReviewFeedbackOverlay::colour(Thoughts::ReviewCardFeedback::neutral(), false).name() : colour;
    return {{QStringLiteral("colour"), colour}, {QStringLiteral("shown"), shown}, {QStringLiteral("eraser"), m_pageDrawing.eraser}};
}

void Part::installPageDrawingStandby()
{
    // Where the pencil may draw: a Library document's page shown, not during a review.
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || !m_attachmentShown || !m_pageView->documentFeedback()->hasDocument()
        || !m_attachmentReader->reviewCardId().isEmpty())
        return;
    QJsonObject pen = pageDrawingPen();
    pen.remove(QStringLiteral("eraser"));
    m_attachmentView->drawingCall(QStringLiteral("standby"),
                                  {{QStringLiteral("pen"), pen},
                                   {QStringLiteral("maximumStrokes"), Thoughts::DocumentFeedback::maximumStrokes},
                                   {QStringLiteral("maximumPoints"), Thoughts::DocumentFeedback::maximumStrokePoints}},
                                  [](const QJsonObject &) { });
    if (!m_pageDrawingWatch) {
        m_pageDrawingWatch = new QTimer(this);
        m_pageDrawingWatch->setInterval(150);
        connect(m_pageDrawingWatch, &QTimer::timeout, this, &Part::watchPageDrawing);
    }
    m_pageDrawingWatch->start();
}

void Part::watchPageDrawing()
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || !m_attachmentShown) {
        m_pageDrawingWatch->stop();
        return;
    }
    if (m_pageDrawing.active || m_pageDrawingPeeking || QGuiApplication::applicationState() != Qt::ApplicationActive) return;
    // Every look while Shift is down and for a while after (a stroke may end after it is let go);
    // else every half second, for a web view whose keys this app does not see.
    if (QGuiApplication::queryKeyboardModifiers() & Qt::ShiftModifier) m_shiftSeen.start();
    const bool recent = m_shiftSeen.isValid() && m_shiftSeen.elapsed() < 2000;
    if (!recent && ++m_pageDrawingWatchTicks % 3) return;
    peekPageDrawing();
}

void Part::peekPageDrawing()
{
    if (m_pageDrawing.active || m_pageDrawingPeeking || !m_attachmentReader || !m_attachmentShown) return;
    m_pageDrawingPeeking = true;
    QPointer<Part> self(this);
    const QString sha256 = m_attachmentReader->target().sha256;
    m_attachmentView->drawingCall(QStringLiteral("peek"), {}, [self, sha256](const QJsonObject &state) {
        if (!self) return;
        self->m_pageDrawingPeeking = false;
        if (!state.value(QStringLiteral("ok")).toBool() || !state.value(QStringLiteral("layer")).toBool() || !state.value(QStringLiteral("held")).toBool()
            || state.value(QStringLiteral("count")).toInt() <= 0)
            return;
        if (self->m_pageDrawing.active || !self->m_attachmentShown || self->m_attachmentReader->target().sha256 != sha256) return;
        self->adoptShiftDrawing();
    });
}

void Part::adoptShiftDrawing()
{
    // A drawing Shift began on the page: this drawing, saved once Shift is let go. Where drawings
    // are not kept (any more), it goes.
    if (!m_pageView->documentFeedback()->hasDocument() || !m_attachmentReader->reviewCardId().isEmpty()) {
        m_attachmentView->drawingCall(QStringLiteral("stop"), {}, [](const QJsonObject &) { });
        return;
    }
    QPointer<Part> self(this);
    const QString sha256 = m_attachmentReader->target().sha256;
    const auto start = [self, sha256](const QJsonObject &state) {
        if (!self || !self->m_attachmentShown || self->m_attachmentReader->target().sha256 != sha256 || self->m_pageDrawing.active) return;
        self->m_pageDrawing = {};
        self->m_pageDrawing.pageState = state;
        self->startPageDrawing(QString(), {{QStringLiteral("keep"), true}}, QRectF(), false);
    };
    if (m_attachmentReader->isLive()) {
        start(QJsonObject());
        return;
    }
    // The page state now (its tab), as for the pencil; no other look meanwhile.
    m_pageDrawingPeeking = true;
    m_attachmentView->call(QStringLiteral("getPageState"), {}, [self, start](bool ok, const QJsonValue &result, const QString &) {
        if (!self) return;
        self->m_pageDrawingPeeking = false;
        start(ok && result.isObject() ? result.toObject() : self->m_attachmentReader->pageState());
    });
}

void Part::startPageDrawing(const QString &feedbackId, const QJsonObject &args, const QRectF &placed, bool onPicture)
{
    if (!m_attachmentReader || !m_attachmentShown) return;
    if (!m_pageDrawingPoll) {
        m_pageDrawingPoll = new QTimer(this);
        m_pageDrawingPoll->setInterval(250);
        connect(m_pageDrawingPoll, &QTimer::timeout, this, &Part::pollPageDrawing);
        connect(m_attachmentView, &Thoughts::HtmlDocumentView::drawingPenChosen, this, &Part::choosePageDrawingPen);
        connect(m_attachmentView, &Thoughts::HtmlDocumentView::drawingSaveRequested, this, &Part::savePageDrawing);
        connect(m_attachmentView, &Thoughts::HtmlDocumentView::drawingCancelRequested, this, [this] { endPageDrawing(); });
        connect(m_attachmentView, &Thoughts::HtmlDocumentView::drawingDeleteRequested, this, [this] {
            const QString id = m_pageDrawing.feedbackId;
            if (id.isEmpty() || m_pageDrawing.saving) return;
            // As other feedback is deleted: the tombstone, and Undo for a few seconds.
            if (m_pageView->deleteDocumentFeedback(id)) endPageDrawing();
        });
        for (const auto &[signal, name] : {std::pair{&Thoughts::HtmlDocumentView::drawingUndoRequested, QStringLiteral("undo")},
                                           std::pair{&Thoughts::HtmlDocumentView::drawingClearRequested, QStringLiteral("clear")}}) {
            connect(m_attachmentView, signal, this, [this, name = name] {
                if (!m_pageDrawing.active || !m_pageDrawing.ready || m_pageDrawing.saving) return;
                QPointer<Part> self(this);
                m_attachmentView->drawingCall(name, {}, [self](const QJsonObject &) {
                    if (self) self->pollPageDrawing();
                });
            });
        }
    }
    const QString path = m_attachmentReader->target().path;
    const QString sha256 = m_attachmentReader->target().sha256;
    const QJsonObject pageState = m_pageDrawing.pageState;
    m_pageDrawing = {};
    m_pageDrawing.active = true;
    m_pageDrawing.feedbackId = feedbackId;
    m_pageDrawing.path = path;
    m_pageDrawing.sha256 = sha256;
    m_pageDrawing.pageState = pageState;
    m_pageDrawing.placed = placed;
    m_pageDrawing.onPicture = onPicture;
    m_pageDrawing.held = args.value(QStringLiteral("keep")).toBool();
    QJsonObject start = args;
    start.insert(QStringLiteral("pen"), pageDrawingPen());
    start.insert(QStringLiteral("maximumStrokes"), Thoughts::DocumentFeedback::maximumStrokes);
    start.insert(QStringLiteral("maximumPoints"), Thoughts::DocumentFeedback::maximumStrokePoints);
    // What Shift draws needs no pencil and no bar: it is saved when Shift is let go.
    if (!m_pageDrawing.held) m_pageView->setHtmlPageDrawing(true);
    QPointer<Part> self(this);
    m_attachmentView->drawingCall(QStringLiteral("start"), start, [self, sha256](const QJsonObject &answer) {
        if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256) return;
        if (!answer.value(QStringLiteral("ok")).toBool()) {
            // What Shift drew went meanwhile (Escape).
            if (self->m_pageDrawing.held) self->endPageDrawing();
            else self->endPageDrawing(i18n("Could not draw on this page: %1", str(answer, QStringLiteral("error"))));
            return;
        }
        auto &drawing = self->m_pageDrawing;
        drawing.ready = true;
        if (drawing.held) {
            self->m_shiftUpSeen.invalidate();
            self->m_pageDrawingPoll->start(150);
            self->pollPageDrawing();
            return;
        }
        self->showPageDrawingBar();
        self->pollPageDrawing();
    });
}

void Part::showPageDrawingBar()
{
    const auto &drawing = m_pageDrawing;
    const QString text = drawing.onPicture ? i18n("This drawing was made on an earlier version of the page: it shows on its picture.")
        : drawing.feedbackId.isEmpty()     ? i18n("Draw anywhere on the page; it scrolls as usual.")
                                           : i18n("Add to the drawing, erase strokes, or delete it.");
    m_attachmentView->setDrawingBar(true, !drawing.feedbackId.isEmpty(), text);
    m_attachmentView->setDrawingPen(Thoughts::DocumentFeedback::strokeColour(Okular::Settings::pencilColor()), drawing.eraser);
    m_attachmentView->setDrawingButtons(false, false, false, false);
    m_pageDrawingPoll->start(250);
}

void Part::choosePageDrawingPen(const QString &colour, bool eraser)
{
    if (!m_pageDrawing.active) return;
    // A colour chosen here is the pencil's everywhere, as in the menu of its button; the eraser is
    // this drawing's.
    if (!eraser) {
        Okular::Settings::setPencilColor(colour);
        Okular::Settings::setPencilEraser(false);
        Okular::Settings::self()->save();
    }
    m_pageDrawing.eraser = eraser;
    m_attachmentView->drawingCall(QStringLiteral("pen"), pageDrawingPen(), [](const QJsonObject &) { });
}

void Part::pollPageDrawing()
{
    if (!m_pageDrawing.active || !m_pageDrawing.ready || m_pageDrawing.saving) return;
    QPointer<Part> self(this);
    const QString sha256 = m_pageDrawing.sha256;
    m_attachmentView->drawingCall(QStringLiteral("state"), {}, [self, sha256](const QJsonObject &state) {
        if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256 || self->m_pageDrawing.saving) return;
        auto &drawing = self->m_pageDrawing;
        const bool ok = state.value(QStringLiteral("ok")).toBool();
        // No layer: Escape dropped what Shift drew, or the page went (it reloaded or left), and so
        // did what was drawn on it.
        if (ok && !state.value(QStringLiteral("layer")).toBool(true)) {
            if (drawing.held) self->endPageDrawing();
            else self->endPageDrawing(i18n("The page changed: the drawing was not saved."));
            return;
        }
        if (!ok) {
            if (str(state, QStringLiteral("error")) == QLatin1String("no drawing in this page") || ++drawing.failures >= 8)
                self->endPageDrawing(i18n("The page changed: the drawing was not saved."));
            return;
        }
        drawing.failures = 0;
        const int count = state.value(QStringLiteral("count")).toInt();
        if (drawing.held) {
            // Shift let go, nothing under way: saved. As the page heard it (its keys, or a move without
            // Shift), else as this app has seen it for a second (keys that went elsewhere; a web view's
            // keys may not show here at once).
            bool letGo = !state.value(QStringLiteral("shift")).toBool();
            if (letGo || (QGuiApplication::queryKeyboardModifiers() & Qt::ShiftModifier)) self->m_shiftUpSeen.invalidate();
            else if (!self->m_shiftUpSeen.isValid()) self->m_shiftUpSeen.start();
            else letGo = self->m_shiftUpSeen.elapsed() >= 1000;
            if (count > 0 && letGo && !state.value(QStringLiteral("busy")).toBool()) self->savePageDrawing();
            return;
        }
        self->m_attachmentView->setDrawingButtons(state.value(QStringLiteral("undo")).toBool(), count > 0, count > 0 && state.value(QStringLiteral("changed")).toBool(),
                                                  state.value(QStringLiteral("full")).toBool());
    });
}

void Part::endPageDrawing(const QString &message)
{
    if (!m_pageDrawing.active) return;
    const bool ready = m_pageDrawing.ready;
    m_pageDrawing = {};
    if (m_pageDrawingPoll) m_pageDrawingPoll->stop();
    m_attachmentView->setDrawingBar(false);
    m_pageView->setHtmlPageDrawing(false);
    if (ready) m_attachmentView->drawingCall(QStringLiteral("stop"), {}, [](const QJsonObject &) { });
    if (!message.isEmpty()) displayInfoMessage(message, KMessageWidget::Warning, 5000);
    // A newer version that came meanwhile.
    if (m_attachmentFollowPending && m_attachmentFollowTimer) m_attachmentFollowTimer->start();
}

QRectF Part::pageDrawingRegion(const QRectF &strokes, const QSizeF &page, const QRectF &view)
{
    const double pageWidth = std::max({page.width(), view.width(), strokes.right(), 1.0});
    const double pageHeight = std::max({page.height(), view.height(), strokes.bottom(), 1.0});
    const double screen = view.height() > 0.0 ? view.height() : 800.0;
    // Across: the page's width, or a screen's width around the strokes on a page much wider.
    double left = 0.0;
    double right = pageWidth;
    if (view.width() > 0.0 && pageWidth > view.width() * 1.5) {
        left = std::max(0.0, strokes.center().x() - std::max(view.width(), strokes.width() + 48.0) / 2.0);
        right = std::min(pageWidth, left + std::max(view.width(), strokes.width() + 48.0));
        left = std::max(0.0, right - std::max(view.width(), strokes.width() + 48.0));
    }
    // Down: all of a short page; else the strokes with half a screen above and below them.
    double top = 0.0;
    double bottom = pageHeight;
    if (pageHeight > screen * 2.0) {
        top = std::max(0.0, strokes.top() - screen / 2.0);
        bottom = std::min(pageHeight, strokes.bottom() + screen / 2.0);
    }
    return QRectF(QPointF(left, top), QPointF(right, bottom));
}

void Part::savePageDrawing()
{
    if (!m_pageDrawing.active || !m_pageDrawing.ready || m_pageDrawing.saving) return;
    m_pageDrawing.saving = true;
    m_attachmentView->setDrawingButtons(false, false, false, false);
    QPointer<Part> self(this);
    const QString sha256 = m_pageDrawing.sha256;
    // What Shift drew takes no more strokes while it is saved (a drawing of its own comes next).
    if (m_pageDrawing.held) m_attachmentView->drawingCall(QStringLiteral("seal"), {{QStringLiteral("sealed"), true}}, [](const QJsonObject &) { });
    const auto failed = [self](const QString &error) {
        if (!self) return;
        self->m_pageDrawing.saving = false;
        self->displayInfoMessage(i18n("The drawing could not be saved: %1", error), KMessageWidget::Error, 5000);
        // What Shift drew stays, as the pencil's drawing: its bar's Save tries again.
        if (self->m_pageDrawing.held) {
            self->m_pageDrawing.held = false;
            self->m_attachmentView->drawingCall(QStringLiteral("seal"), {{QStringLiteral("sealed"), false}, {QStringLiteral("held"), false}}, [](const QJsonObject &) { });
            self->m_pageView->setHtmlPageDrawing(true);
            self->showPageDrawingBar();
        }
        self->pollPageDrawing();
    };
    m_attachmentView->drawingCall(QStringLiteral("strokes"), {}, [self, sha256, failed](const QJsonObject &answer) {
        if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256) return;
        if (!answer.value(QStringLiteral("ok")).toBool()) {
            failed(str(answer, QStringLiteral("error")));
            return;
        }
        const QJsonArray strokes = answer.value(QStringLiteral("strokes")).toArray();
        if (strokes.isEmpty()) {
            // Nothing to keep: Delete removes a drawing made before.
            self->m_pageDrawing.saving = false;
            self->pollPageDrawing();
            return;
        }
        auto &drawing = self->m_pageDrawing;
        // On its picture: the picture stays as it is.
        if (drawing.onPicture) {
            self->writePageDrawing(answer, drawing.placed, QImage());
            return;
        }
        // (Points by hand: QRectF::united drops a rect of no size, as a dot's or a line's.)
        double left = std::numeric_limits<double>::max(), top = left, right = std::numeric_limits<double>::lowest(), bottom = right;
        for (const QJsonValue &stroke : strokes) {
            for (const QJsonValue &point : stroke.toObject().value(QStringLiteral("points")).toArray()) {
                const double x = point.toArray().at(0).toDouble();
                const double y = point.toArray().at(1).toDouble();
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
        }
        if (left > right) {
            failed(i18n("the strokes have no points"));
            return;
        }
        const QRectF covered(QPointF(left, top), QPointF(right, bottom));
        // Still within the picture it has: the same picture.
        const QRectF &placed = drawing.placed;
        if (!placed.isEmpty() && placed.left() <= left && right <= placed.right() && placed.top() <= top && bottom <= placed.bottom()) {
            self->writePageDrawing(answer, drawing.placed, QImage());
            return;
        }
        const QJsonArray page = answer.value(QStringLiteral("page")).toArray();
        const QJsonArray view = answer.value(QStringLiteral("view")).toArray();
        QRectF region = pageDrawingRegion(covered, QSizeF(page.at(0).toDouble(), page.at(1).toDouble()),
                                          QRectF(view.at(0).toDouble(), view.at(1).toDouble(), view.at(2).toDouble(), view.at(3).toDouble()));
        // A drawing that grew past its picture: one picture of all of it.
        if (!drawing.placed.isEmpty()) region = region.united(drawing.placed);
        // The screen's pixels, at most `largest` on a side (the server keeps up to 20000).
        constexpr double largest = 8192.0;
        const double ratio = std::max(1.0, answer.value(QStringLiteral("ratio")).toDouble(1.0));
        const double scale = std::min(ratio, largest / std::max(region.width(), region.height()));
        // The page without the drawing layer, then the layer again.
        self->m_attachmentView->drawingCall(QStringLiteral("hide"), {{QStringLiteral("hidden"), true}}, [self, sha256, answer, region, scale, failed](const QJsonObject &) {
            if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256) return;
            // A frame without it, for a web view that pictures what it last drew.
            QTimer::singleShot(120, self, [self, sha256, answer, region, scale, failed] {
                if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256) return;
                self->m_attachmentView->capturePageRegion(region, scale, [self, sha256, answer, region, failed](const QImage &picture) {
                    if (!self || !self->m_pageDrawing.active || self->m_pageDrawing.sha256 != sha256) return;
                    self->m_attachmentView->drawingCall(QStringLiteral("hide"), {{QStringLiteral("hidden"), false}}, [](const QJsonObject &) { });
                    if (picture.isNull()) {
                        failed(i18n("Could not take a picture of this page."));
                        return;
                    }
                    self->writePageDrawing(answer, region, picture);
                });
            });
        });
    });
}

void Part::writePageDrawing(const QJsonObject &answer, const QRectF &region, const QImage &picture)
{
    auto &drawing = m_pageDrawing;
    auto *overlay = m_pageView->documentFeedback();
    QString error;
    // The strokes, normalized to the picture (or to the picture laid on the page).
    QRectF onto = region;
    if (drawing.onPicture) {
        const QJsonArray laid = answer.value(QStringLiteral("picture")).toArray();
        if (laid.size() == 4) onto = QRectF(laid.at(0).toDouble(), laid.at(1).toDouble(), laid.at(2).toDouble(), laid.at(3).toDouble());
    }
    QList<Thoughts::DocumentFeedback::Stroke> strokes;
    if (onto.isEmpty()) error = i18n("The drawing has no place on the page.");
    for (const QJsonValue &value : answer.value(QStringLiteral("strokes")).toArray()) {
        const QJsonObject stroke = value.toObject();
        Thoughts::DocumentFeedback::Stroke normalized;
        normalized.colour = Thoughts::DocumentFeedback::strokeColour(str(stroke, QStringLiteral("colour")));
        for (const QJsonValue &point : stroke.value(QStringLiteral("points")).toArray()) {
            const QJsonArray at = point.toArray();
            normalized.points.append(QPointF(std::clamp((at.at(0).toDouble() - onto.left()) / onto.width(), 0.0, 1.0),
                                             std::clamp((at.at(1).toDouble() - onto.top()) / onto.height(), 0.0, 1.0)));
        }
        if (!normalized.points.isEmpty()) strokes.append(normalized);
    }
    QJsonObject snapshot;
    if (error.isEmpty() && !picture.isNull()) {
        // The picture first: it is kept here and uploaded before the record (FedoraRepository).
        QByteArray png;
        QBuffer buffer(&png);
        const QString sha256 = buffer.open(QIODevice::WriteOnly) && picture.save(&buffer, "PNG") && m_fedoraRepository ? m_fedoraRepository->keepFeedbackSnapshot(png, &error)
                                                                                                                : QString();
        if (sha256.isEmpty() && error.isEmpty()) error = i18n("The picture of the page could not be kept.");
        const QJsonArray page = answer.value(QStringLiteral("page")).toArray();
        if (error.isEmpty())
            snapshot = Thoughts::DocumentFeedback::withPagePlace(Thoughts::DocumentFeedback::snapshotJson(sha256, QStringLiteral("image/png"), picture.width(), picture.height()), region,
                                                                 QSizeF(page.at(0).toDouble(), page.at(1).toDouble()));
    }
    QJsonObject record;
    if (error.isEmpty() && drawing.feedbackId.isEmpty()) {
        // Its anchor is that of feedback in the page (§8), with the page state it was drawn in, and on
        // a live page the load it was drawn on.
        Thoughts::HtmlAttachmentTarget target = m_attachmentReader->target();
        QJsonObject placement = Thoughts::HtmlAttachmentReader::newCardFields(
            {{QStringLiteral("text_quote"), QJsonObject{{QStringLiteral("exact"), QStringLiteral("Drawing")}}}, {QStringLiteral("page_state"), drawing.pageState}}, target);
        if (!placement.isEmpty() && m_attachmentReader->isLive() && !m_liveLoadedAt.isEmpty())
            placement.insert(QStringLiteral("live"), QJsonObject{{QStringLiteral("address"), m_attachmentReader->liveAddress().toString()},
                                                                 {QStringLiteral("loaded_at"), m_liveLoadedAt}});
        if (placement.isEmpty() || !overlay->hasDocument()) error = i18n("Drawings are kept with Library documents, and this page's PDF is not one.");
        else
            record = Thoughts::FeedbackVersion::stamped(Thoughts::DocumentFeedback::createAttachmentDrawing(placement, snapshot, strokes, overlay->documentId(), overlay->pdfSha256(),
                                                                                                            Thoughts::Platform::reviewOriginId()),
                                                        overlay->reviewVersion());
    } else if (error.isEmpty()) {
        const QJsonObject latest = overlay->record(drawing.feedbackId);
        if (latest.isEmpty() || latest.value(QStringLiteral("deleted")).toBool()) error = i18n("This drawing was deleted.");
        // The next revision: its anchor as first written, these strokes, and the larger picture if
        // the drawing grew past its own.
        else if (!snapshot.isEmpty())
            record = Thoughts::FeedbackVersion::stamped(Thoughts::DocumentFeedback::withSnapshot(latest, snapshot, strokes, Thoughts::Platform::reviewOriginId()), overlay->reviewVersion());
        else record = Thoughts::FeedbackVersion::stamped(Thoughts::DocumentFeedback::withStrokes(latest, strokes, Thoughts::Platform::reviewOriginId()), overlay->reviewVersion());
    }
    if (error.isEmpty()) error = Thoughts::DocumentFeedback::validationError(record);
    if (error.isEmpty() && !overlay->write(record, &error) && error.isEmpty()) error = i18n("It could not be written.");
    if (!error.isEmpty()) {
        drawing.saving = false;
        displayInfoMessage(i18n("The drawing could not be saved: %1", error), KMessageWidget::Error, 5000);
        pollPageDrawing();
        return;
    }
    const bool created = drawing.feedbackId.isEmpty();
    endPageDrawing();
    if (created && showAnnotationsForNewEntry()) m_reviewsWidget->selectFeedback(str(record, QStringLiteral("feedback_id")));
}

void Part::openAttachmentDrawing(const QString &feedbackId)
{
    const QJsonObject record = m_pageView->documentFeedback()->record(feedbackId);
    if (!Thoughts::DocumentFeedback::isAttachmentDrawing(record) || record.value(QStringLiteral("deleted")).toBool()) return;
    // Its page, where it was drawn: its own tab, or here, at the page state it was drawn in.
    const QJsonObject anchor = record.value(QStringLiteral("anchor")).toObject();
    const QString path = str(anchor.value(QStringLiteral("html_attachment")).toObject(), QStringLiteral("path"));
    const QString hash = str(anchor.value(QStringLiteral("page_state")).toObject(), QStringLiteral("hash"));
    if (m_pageDrawing.active && m_pageDrawing.feedbackId == feedbackId) return;
    endPageDrawing();
    // Made in a web page a link of this document opened: that page, in its web tab.
    if (Thoughts::LivePage::isWebPagePath(path)) {
        if (m_webTab && m_attachmentShown && m_attachmentReader->target().path == path) {
            m_pendingPageDrawing = feedbackId;
            showPendingPageDrawing();
            return;
        }
        const QUrl address(str(anchor.value(QStringLiteral("live")).toObject(), QStringLiteral("address")));
        if (!webTabsAvailable() || !isSignalConnected(QMetaMethod::fromSignal(&Part::requestHtmlAttachmentTab))) {
            displayInfoMessage(i18n("This drawing was made in the web page %1.", path), KMessageWidget::Information, 6000);
            return;
        }
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), path},
                                         {QStringLiteral("address"), Thoughts::LivePage::webPagePath(address) == path ? address.toString() : path},
                                         {QStringLiteral("feedback_id"), feedbackId},
                                         {QStringLiteral("edit"), true}});
        return;
    }
    QString error;
    const auto target = namedAttachment(anchor.value(QStringLiteral("html_attachment")).toObject(), localFilePath(), m_docsRenderRoot, &error);
    if (target.isValid() && !m_attachmentReviewShown && wantsHtmlAttachmentTab(target.path)) {
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), target.path}, {QStringLiteral("feedback_id"), feedbackId}, {QStringLiteral("edit"), true}});
        return;
    }
    const bool shown = m_attachmentShown && m_attachmentReader->isOpen() && m_attachmentReader->target().path == target.path;
    if (!target.isValid() || (!shown && !showHtmlAttachment(target, false, &error, hash))) {
        displayInfoMessage(error.isEmpty() ? i18n("The HTML attachment of this drawing is not on this computer.") : error, KMessageWidget::Warning, 6000);
        return;
    }
    if (shown && !m_attachmentReader->isLive() && !hash.isEmpty() && str(m_attachmentReader->pageState(), QStringLiteral("hash")) != hash)
        showHtmlAttachment(target, false, &error, hash);
    m_pendingPageDrawing = feedbackId;
    showPendingPageDrawing();
}

void Part::showPendingPageDrawing()
{
    const QString feedbackId = m_pendingPageDrawing;
    if (feedbackId.isEmpty() || !m_attachmentReader || !m_attachmentShown) return;
    const QJsonObject record = m_pageView->documentFeedback()->record(feedbackId);
    if (!Thoughts::DocumentFeedback::isAttachmentDrawing(record) || record.value(QStringLiteral("deleted")).toBool()) {
        m_pendingPageDrawing.clear();
        return;
    }
    // Once the page shows (the reader's ready, a live page's load).
    if (m_attachmentReader->isLive() ? m_liveState != LiveLoaded : !m_attachmentReader->isReady()) return;
    m_pendingPageDrawing.clear();
    const QJsonObject anchor = record.value(QStringLiteral("anchor")).toObject();
    const QString path = str(anchor.value(QStringLiteral("html_attachment")).toObject(), QStringLiteral("path"));
    if (m_attachmentReader->target().path != path) return;
    const QRectF placed = Thoughts::DocumentFeedback::snapshotPageRect(record);
    const QList<Thoughts::DocumentFeedback::Stroke> strokes = Thoughts::DocumentFeedback::strokesOf(record);
    const auto strokesJson = [this, &strokes](const QRectF &onto) {
        QJsonArray result;
        for (const auto &stroke : strokes) {
            QJsonArray points;
            for (const QPointF &point : stroke.points) points.append(QJsonArray{onto.left() + point.x() * onto.width(), onto.top() + point.y() * onto.height()});
            result.append(QJsonObject{{QStringLiteral("points"), points},
                                      {QStringLiteral("colour"), stroke.colour},
                                      {QStringLiteral("shown"), stroke.colour.isEmpty() ? pageDrawingPen().value(QStringLiteral("shown")).toString() : stroke.colour}});
        }
        return result;
    };
    m_pageDrawing = {};
    m_pageDrawing.pageState = anchor.value(QStringLiteral("page_state")).toObject();
    // On the version it was drawn on, where its place is known: its strokes on the page itself.
    const QString shownVersion = attachmentVersion(path);
    if (!placed.isEmpty() && Thoughts::DocumentFeedback::shownOn(record, QString(), shownVersion)) {
        startPageDrawing(feedbackId,
                         {{QStringLiteral("strokes"), strokesJson(placed)},
                          {QStringLiteral("scrollTo"), QJsonArray{std::max(0.0, placed.left()), std::max(0.0, placed.top() - 24.0)}}},
                         placed, false);
        return;
    }
    // Else on its picture, laid where it lies in the page (or, without its place, where the page is
    // now): drawn on that, never over what the page shows now.
    const QString sha256 = Thoughts::DocumentFeedback::snapshotSha256(record);
    QPointer<Part> self(this);
    const QString pageSha256 = m_attachmentReader->target().sha256;
    const auto open = [self, feedbackId, placed, pageSha256, strokesJson](bool found) {
        if (!self || !self->m_attachmentShown || self->m_attachmentReader->target().sha256 != pageSha256 || self->m_pageDrawing.active) return;
        const QByteArray bytes = found && self->m_fedoraRepository ? self->m_fedoraRepository->feedbackSnapshot(Thoughts::DocumentFeedback::snapshotSha256(self->m_pageView->documentFeedback()->record(feedbackId))) : QByteArray();
        const QImage picture = QImage::fromData(bytes);
        if (picture.isNull()) {
            self->displayInfoMessage(i18n("The picture of this drawing is not on this computer yet. Sync, then open it again."), KMessageWidget::Warning, 5000);
            return;
        }
        QJsonObject laid{{QStringLiteral("png"), QString::fromLatin1(bytes.toBase64())}, {QStringLiteral("pixels"), QJsonArray{picture.width(), picture.height()}}};
        if (!placed.isEmpty()) laid.insert(QStringLiteral("place"), QJsonArray{placed.left(), placed.top(), placed.width(), placed.height()});
        self->startPageDrawing(feedbackId,
                               {{QStringLiteral("strokes"), strokesJson(QRectF(0.0, 0.0, 1.0, 1.0))},
                                {QStringLiteral("picture"), laid},
                                {QStringLiteral("scrollTo"), placed.isEmpty() ? QJsonValue() : QJsonValue(QJsonArray{std::max(0.0, placed.left()), std::max(0.0, placed.top() - 24.0)})}},
                               placed, true);
    };
    // A drawing made on another computer: its picture comes from the server first.
    if (!m_fedoraRepository) open(false);
    else m_fedoraRepository->fetchFeedbackSnapshot(sha256, this, open);
}

QString Part::attachmentVersion(const QString &path)
{
    // The live page shown is the version of its current load (DocumentFeedback::shownOn).
    const QString load = m_attachmentShown && m_attachmentReader && m_attachmentReader->isLive() && m_attachmentReader->target().path == path
        ? m_liveLoadedAt : QString();
    const auto known = m_attachmentVersions.constFind(path);
    QString sha256;
    if (known != m_attachmentVersions.cend()) {
        sha256 = *known;
    } else if (Thoughts::LivePage::isWebPagePath(path)) {
        sha256 = Thoughts::LivePage::webPageSha256(path);
    } else {
        QString error;
        sha256 = resolveHtmlPage(path, &error).sha256;
        m_attachmentVersions.insert(path, sha256);
    }
    return Thoughts::DocumentFeedback::attachmentVersionOf(sha256, load);
}

void Part::showFeedback(const QString &feedbackId, bool edit)
{
    const QJsonObject record = m_pageView->documentFeedback()->record(feedbackId);
    // A drawing in a page: its page opens, with the drawing on it to add to or delete.
    if (Thoughts::DocumentFeedback::isAttachmentDrawing(record)) {
        openAttachmentDrawing(feedbackId);
        return;
    }
    if (!Thoughts::DocumentFeedback::isAttachmentFeedback(record)) {
        // A page's tab has no PDF to show: the document's tab shows the passage.
        if (m_attachmentTab) {
            Q_EMIT requestOpenDocumentFeedback(localFilePath(), feedbackId);
            return;
        }
        if (!m_attachmentReviewShown) hideHtmlAttachment();
        // Asked for: its passage shows, also when its kind's markup was off.
        showMarkupOfFeedback(feedbackId);
        m_pageView->showDocumentFeedback(feedbackId, edit);
        return;
    }
    // Given in a web page a link of this document opened: that page, in its web tab.
    const QJsonObject anchor = record.value(QStringLiteral("anchor")).toObject();
    const QString webPath = str(anchor.value(QStringLiteral("html_attachment")).toObject(), QStringLiteral("path"));
    if (Thoughts::LivePage::isWebPagePath(webPath)) {
        if (m_webTab && m_attachmentShown && m_attachmentReader->target().path == webPath) {
            if (edit) m_pageView->openDocumentFeedbackEditor(feedbackId, QRect(QCursor::pos(), QSize(1, 1)));
            return;
        }
        const QUrl address(str(anchor.value(QStringLiteral("live")).toObject(), QStringLiteral("address")));
        if (!webTabsAvailable() || !isSignalConnected(QMetaMethod::fromSignal(&Part::requestHtmlAttachmentTab))) {
            displayInfoMessage(i18n("This feedback was given in the web page %1.", webPath), KMessageWidget::Information, 6000);
            return;
        }
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), webPath},
                                         {QStringLiteral("address"), Thoughts::LivePage::webPagePath(address) == webPath ? address.toString() : webPath},
                                         {QStringLiteral("feedback_id"), feedbackId},
                                         {QStringLiteral("edit"), edit}});
        return;
    }
    QString error;
    const auto target = namedAttachment(anchor.value(QStringLiteral("html_attachment")).toObject(), localFilePath(), m_docsRenderRoot, &error);
    // Not during a review of this document (its page is in this tab): the page's own tab.
    if (target.isValid() && !m_attachmentReviewShown && wantsHtmlAttachmentTab(target.path)) {
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), target.path}, {QStringLiteral("feedback_id"), feedbackId}, {QStringLiteral("edit"), edit}});
        return;
    }
    if (!target.isValid() || !showHtmlAttachment(target, false, &error)) {
        displayInfoMessage(error.isEmpty() ? i18n("The HTML attachment of this feedback is not on this computer.") : error, KMessageWidget::Warning, 6000);
    } else {
        m_attachmentReader->showFeedback(record);
    }
    if (edit) m_pageView->openDocumentFeedbackEditor(feedbackId, QRect(QCursor::pos(), QSize(1, 1)));
}

bool Part::presentAttachmentReview()
{
    if (!m_attachmentReader) return false;
    const QJsonObject card = m_reviewCardRecord;
    QString error;
    const auto target = cardAttachment(card, localFilePath(), m_docsRenderRoot, &error);
    if (!target.isValid() || !showHtmlAttachment(target, true, &error)) {
        displayInfoMessage(error.isEmpty() ? i18n("The HTML attachment of this card is not on this computer.") : error, KMessageWidget::Warning, 6000);
        return false;
    }
    m_attachmentView->setNotice(QString(), QString());
    m_attachmentReviewShown = m_attachmentReader->presentReview(card, false);
    updateAttachmentSelectionAction();
    return m_attachmentReviewShown;
}

bool Part::showHtmlAttachmentCard(const QJsonObject &card)
{
    if (!Thoughts::isHtmlAttachmentCard(card) || !m_attachmentReader) return false;
    QString error;
    const auto target = cardAttachment(card, localFilePath(), m_docsRenderRoot, &error);
    // Opening a card is reading, not a review: its page's own tab, as for a link.
    if (target.isValid() && wantsHtmlAttachmentTab(target.path)) {
        Q_EMIT requestHtmlAttachmentTab({{QStringLiteral("path"), target.path}, {QStringLiteral("card"), card}});
        return true;
    }
    if (!target.isValid() || !showHtmlAttachment(target, false, &error)) {
        displayInfoMessage(error.isEmpty() ? i18n("The HTML attachment of this card is not on this computer.") : error, KMessageWidget::Warning, 6000);
        return false;
    }
    m_attachmentReader->showCard(card);
    return true;
}

QVariantMap Part::htmlAttachmentState() const
{
    if (!m_attachmentReader) return {};
    const auto &target = m_attachmentReader->target();
    return {{QStringLiteral("shown"), m_attachmentShown},
            {QStringLiteral("for_review"), m_attachmentForReview},
            {QStringLiteral("tab"), m_attachmentTab},
            {QStringLiteral("title"), m_attachmentTitle},
            {QStringLiteral("path"), target.path},
            {QStringLiteral("sha256"), target.sha256},
            {QStringLiteral("url"), m_attachmentReader->pageUrl().toString()},
            {QStringLiteral("ready"), m_attachmentReader->isReady()},
            {QStringLiteral("transport"), m_attachmentView->transportKind()},
            {QStringLiteral("message"), m_attachmentView->message()},
            {QStringLiteral("notice"), m_attachmentView->notice()},
            {QStringLiteral("cards_supported"), m_attachmentCardsSupported},
            {QStringLiteral("new_card_enabled"), m_attachmentView->selectionActionEnabled()},
            {QStringLiteral("selection"), m_attachmentReader->lastSelection().toVariantMap()},
            {QStringLiteral("page_state"), m_attachmentReader->pageState().toVariantMap()},
            {QStringLiteral("page_cards"), int(m_attachmentReader->pageCards().size())},
            {QStringLiteral("placement"), m_attachmentReader->placement().toVariantMap()},
            {QStringLiteral("review_card"), m_attachmentReader->reviewCardId()},
            {QStringLiteral("review_state"), m_attachmentReader->reviewState()},
            {QStringLiteral("review_blocks"), m_attachmentReader->reviewBlockCount()},
            {QStringLiteral("review_revealed"), m_attachmentReader->reviewRevealed()},
            {QStringLiteral("new_card_tip"), m_attachmentView->selectionActionToolTip()},
            {QStringLiteral("live"), m_attachmentReader->isLive()},
            {QStringLiteral("live_url"), m_attachmentReader->liveAddress().toString()},
            {QStringLiteral("web"), m_webTab},
            {QStringLiteral("web_url"), m_webTabShown.toString()},
            {QStringLiteral("live_error"), m_liveError},
            {QStringLiteral("live_state"), m_liveState},
            {QStringLiteral("live_bar"), m_attachmentView->liveBarText()},
            {QStringLiteral("saved_bar"), m_attachmentView->savedBarText()},
            {QStringLiteral("page_kind"), htmlAttachmentKind()},
            {QStringLiteral("page_kind_symbol"), m_attachmentView->pageKindSymbolShown()},
            {QStringLiteral("snapshot_enabled"), m_attachmentView->takeSnapshotEnabled()},
            {QStringLiteral("snapshot_tip"), m_attachmentView->takeSnapshotToolTip()},
            {QStringLiteral("message_action"), m_attachmentView->messageActionText()},
            {QStringLiteral("snapshot_of"),
             m_attachmentReader->isOpen() && !m_attachmentReader->isLive() ? Thoughts::LivePage::snapshotSourceOfFile(target.file).toString() : QString()}};
}

void Part::takeLiveSnapshot()
{
    if (!m_attachmentReader || !m_attachmentReader->isLive() || m_webTab || m_liveState != LiveLoaded || m_liveSnapshotBusy) return;
    QFile resource(QStringLiteral(":/thoughts/html-live/snapshot.js"));
    if (!resource.open(QIODevice::ReadOnly)) return;
    const QString script = QString::fromUtf8(resource.readAll());
    m_liveSnapshotBusy = true;
    updateLivePageBar();
    m_attachmentView->setNotice(i18n("Taking a snapshot\u2026"), QString());
    QPointer<Part> self(this);
    const QString path = m_attachmentReader->target().path;
    const QUrl address = m_attachmentReader->liveAddress();
    // Room for the page itself within the 100 MB of a page.
    const QJsonObject args{{QStringLiteral("limit"), 90 * 1000 * 1000}};
    m_attachmentView->callLive(script, args, [self, path, address](bool ok, const QString &result, const QString &error) {
        if (!self) return;
        self->m_liveSnapshotBusy = false;
        self->m_attachmentView->setNotice(QString(), QString());
        self->updateLivePageBar();
        // Another page (or none) meanwhile: nothing to replace.
        if (!self->m_attachmentReader->isLive() || self->m_attachmentReader->target().path != path || self->m_attachmentReader->liveAddress() != address) return;
        QString why = ok ? QString() : error;
        if ((!ok || !self->saveLiveSnapshot(result, &why)) && !why.isEmpty())
            self->displayInfoMessage(i18n("The snapshot could not be taken: %1", why), KMessageWidget::Warning, 6000);
    });
}

bool Part::saveLiveSnapshot(const QString &serialized, QString *error)
{
    if (!m_attachmentReader || !m_attachmentReader->isLive()) {
        if (error) *error = i18n("No live page is shown.");
        return false;
    }
    const QJsonObject result = QJsonDocument::fromJson(serialized.toUtf8()).object();
    const QString html = result.value(QStringLiteral("html")).toString();
    if (html.trimmed().isEmpty()) {
        if (error) *error = i18n("The page gave nothing to keep.");
        return false;
    }
    const QUrl address = m_attachmentReader->liveAddress();
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QDateTime local = now.toLocalTime();
    const QString shown = QLocale().toString(local.date(), QLocale::LongFormat) + QStringLiteral(", ") + QLocale().toString(local.time(), QLocale::ShortFormat);
    // The page keeps its name (the stub's title) in lists and tabs.
    const QByteArray bytes = Thoughts::LivePage::finishSnapshot(html, address, m_attachmentTitle, now, shown, error);
    if (bytes.isEmpty()) return false;
    const bool replace = s_livePageAnswerForTesting >= 0
        ? s_livePageAnswerForTesting == 1
        : KMessageBox::questionTwoActions(widget(), i18n("Replace the live page with this snapshot? The link stays the same."), i18n("Take Snapshot"),
                                          KGuiItem(i18n("Replace")), KStandardGuiItem::cancel())
            == KMessageBox::PrimaryAction;
    if (!replace) {
        if (error) error->clear();
        return false;
    }
    return replaceHtmlPage(bytes, error);
}

bool Part::goLiveAgain()
{
    if (!m_attachmentReader || !m_attachmentReader->isOpen() || m_attachmentReader->isLive()) return false;
    const QUrl address = Thoughts::LivePage::snapshotSource(readPage(m_attachmentReader->target().file, 256 * 1024));
    if (!address.isValid()) return false;
    const QByteArray stub = Thoughts::LivePage::stubHtml(address, m_attachmentTitle);
    if (stub.isEmpty()) return false;
    const bool replace = s_livePageAnswerForTesting >= 0
        ? s_livePageAnswerForTesting == 1
        : KMessageBox::questionTwoActions(widget(), i18n("Replace this snapshot with the live page at %1? The link stays the same.", address.toDisplayString()),
                                          i18n("Go Live Again"), KGuiItem(i18n("Go Live")), KStandardGuiItem::cancel())
            == KMessageBox::PrimaryAction;
    if (!replace) return false;
    QString error;
    if (!replaceHtmlPage(stub, &error)) {
        displayInfoMessage(i18n("The page could not go live again: %1", error), KMessageWidget::Warning, 6000);
        return false;
    }
    return true;
}

bool Part::replaceHtmlPage(const QByteArray &bytes, QString *error)
{
    const QString path = m_attachmentReader->target().path;
    // The page's file in its folder, as any page is replaced on this computer; Sync publishes it
    // (html-pages.md §4) and the PDFs that link it rebuild.
    if (!Thoughts::LivePage::writeLibraryPage(m_docsRenderRoot, path, bytes, error)) return false;
    // Shown here until the PDF's source bundle carries it.
    QString kept;
    if (!Thoughts::LivePage::rememberWrite(path, bytes, &kept)) qWarning().noquote() << "HTML page:" << kept;
    m_attachmentVersions.remove(path);
    Q_EMIT globalSyncRequested();
    // The page as it is now: embedded after a snapshot, live again after Go Live Again.
    QString shownError;
    const auto page = resolveHtmlPage(path, &shownError);
    if (!page.isValid() || !showHtmlAttachment(page, false, &shownError)) {
        displayInfoMessage(i18n("The page was saved; it shows after the next Sync. %1", shownError), KMessageWidget::Information, 6000);
        return true;
    }
    displayInfoMessage(i18n("The page was saved. Sync sends it to the server."), KMessageWidget::Positive, 4000);
    return true;
}
}
