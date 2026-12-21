// SPDX-License-Identifier: GPL-2.0-or-later
#include "addlivepagedialog.h"

#include "core/htmllivepage.h"

#include <KLocalizedString>
#include <QApplication>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <memory>

namespace Thoughts
{
namespace
{
bool s_titleLookup = true;
// The start of a page holds its <title>.
constexpr qint64 TitleScanBytes = 256 * 1024;
constexpr int TitleLookupMs = 6000;
}

void AddLivePageDialog::setTitleLookupEnabled(bool enabled)
{
    s_titleLookup = enabled;
}

QString AddLivePageDialog::clipboardAddress(const QString &text)
{
    const QString address = text.trimmed();
    if (address.isEmpty() || address.contains(QLatin1Char('\n')) || address.contains(QLatin1Char('\r'))) return {};
    if (!address.startsWith(QLatin1String("http://"), Qt::CaseInsensitive) && !address.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) return {};
    return LivePage::validAddress(address).isValid() ? address : QString();
}

AddLivePageDialog::AddLivePageDialog(const QString &projectName, const QString &docsRoot, const QList<Folder> &folders, const QString &preferredFolder,
                                     QWidget *parent)
    : QDialog(parent)
    , m_docsRoot(docsRoot)
{
    setObjectName(QStringLiteral("addLivePageDialog"));
    setWindowTitle(i18n("Add Live Page"));
    setMinimumWidth(500);
    for (const Folder &folder : folders) m_folders.append(folder.path);

    auto *layout = new QVBoxLayout(this);
    auto *intro = new QLabel(i18n("Add a web page to %1. It opens live, the site as it is now, on each device that can reach its address.", projectName), this);
    intro->setWordWrap(true);
    layout->addWidget(intro);
    auto *form = new QFormLayout;
    m_address = new QLineEdit(this);
    m_address->setObjectName(QStringLiteral("addLivePageAddress"));
    m_address->setPlaceholderText(QStringLiteral("https://"));
    m_address->setClearButtonEnabled(true);
    form->addRow(i18n("Address:"), m_address);
    m_name = new QLineEdit(this);
    m_name->setObjectName(QStringLiteral("addLivePageName"));
    m_name->setMaxLength(200);
    form->addRow(i18n("Name:"), m_name);
    if (folders.size() > 1) {
        m_folder = new QComboBox(this);
        m_folder->setObjectName(QStringLiteral("addLivePageFolder"));
        for (const Folder &folder : folders) m_folder->addItem(folder.label.isEmpty() ? folder.path : folder.label, folder.path);
        m_folder->setCurrentIndex(qMax(0, m_folder->findData(preferredFolder)));
        form->addRow(i18n("Folder:"), m_folder);
    }
    layout->addLayout(form);
    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("addLivePageStatus"));
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    layout->addWidget(m_status);
    layout->addStretch(1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_add = buttons->button(QDialogButtonBox::Ok);
    m_add->setObjectName(QStringLiteral("addLivePageAddButton"));
    m_add->setText(i18n("Add"));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    m_lookupTimer = new QTimer(this);
    m_lookupTimer->setSingleShot(true);
    m_lookupTimer->setInterval(400);
    connect(m_lookupTimer, &QTimer::timeout, this, &AddLivePageDialog::lookUpTitle);
    connect(m_address, &QLineEdit::textChanged, this, &AddLivePageDialog::addressEdited);
    // A name the user writes stays; cleared, the default comes back.
    connect(m_name, &QLineEdit::textEdited, this, [this](const QString &text) { m_nameWritten = !text.trimmed().isEmpty(); });

    if (QClipboard *clipboard = QApplication::clipboard()) m_address->setText(clipboardAddress(clipboard->text()));
    addressEdited();
    m_address->setFocus();
    m_address->selectAll();
}

AddLivePageDialog::~AddLivePageDialog()
{
    if (m_reply) {
        m_reply->disconnect(this);
        m_reply->abort();
    }
}

QString AddLivePageDialog::address() const
{
    return m_address->text().trimmed();
}

QString AddLivePageDialog::name() const
{
    const QString written = m_name->text().simplified();
    return written.isEmpty() ? LivePage::defaultName(LivePage::validAddress(address())) : written;
}

QString AddLivePageDialog::folder() const
{
    return m_folder ? m_folder->currentData().toString() : m_folders.value(0);
}

void AddLivePageDialog::setStatus(const QString &text, bool problem)
{
    m_status->setText(text);
    QPalette palette = m_status->palette();
    palette.setColor(QPalette::WindowText, problem ? QColor(0xb0, 0x30, 0x20) : this->palette().color(QPalette::WindowText));
    m_status->setPalette(palette);
}

void AddLivePageDialog::addressEdited()
{
    if (m_reply) m_reply->abort();
    m_lookupTimer->stop();
    QString error;
    const QUrl url = LivePage::validAddress(address(), &error);
    const QString fallback = url.isValid() ? LivePage::defaultName(url) : QString();
    m_name->setPlaceholderText(fallback);
    if (!m_nameWritten) m_name->setText(fallback);
    m_add->setEnabled(url.isValid());
    if (!url.isValid()) {
        m_existing.clear();
        m_add->setText(i18n("Add"));
        setStatus(address().isEmpty() ? QString() : error, true);
        return;
    }
    check();
    m_lookupTimer->start();
}

void AddLivePageDialog::check()
{
    const QUrl url = LivePage::validAddress(address());
    m_existing = url.isValid() ? LivePage::findLivePage(m_docsRoot, m_folders, url) : QString();
    if (m_existing.isEmpty()) {
        m_add->setText(i18n("Add"));
        setStatus(QString(), false);
        return;
    }
    QString title;
    if (QFile page(QDir(m_docsRoot).filePath(m_existing)); page.open(QIODevice::ReadOnly)) title = LivePage::title(page.read(LivePage::StubLimit));
    if (title.isEmpty()) title = QFileInfo(m_existing).completeBaseName();
    m_add->setText(i18n("Open Page"));
    setStatus(i18n("This Project already has a live page for this address, “%1”. Open Page opens it.", title), false);
}

void AddLivePageDialog::lookUpTitle()
{
    const QUrl url = LivePage::validAddress(address());
    if (!s_titleLookup || !url.isValid() || m_nameWritten || !m_existing.isEmpty() || LivePage::sameAddressKey(url) == m_lookedUp) return;
    m_lookedUp = LivePage::sameAddressKey(url);
    if (!m_network) m_network = new QNetworkAccessManager(this);
    QNetworkRequest request(url.adjusted(QUrl::RemoveFragment));
    request.setTransferTimeout(TitleLookupMs);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", "text/html,application/xhtml+xml;q=0.9,*/*;q=0.5");
    QNetworkReply *reply = m_network->get(request);
    m_reply = reply;
    setStatus(i18n("Looking up the page’s title…"), false);
    auto head = std::make_shared<QByteArray>();
    connect(reply, &QNetworkReply::readyRead, this, [reply, head] {
        head->append(reply->read(TitleScanBytes - head->size()));
        if (head->size() >= TitleScanBytes) reply->abort();
    });
    const QString asked = m_lookedUp;
    connect(reply, &QNetworkReply::finished, this, [this, reply, head, asked] {
        reply->deleteLater();
        if (m_reply == reply) m_reply = nullptr;
        if (LivePage::sameAddressKey(LivePage::validAddress(address())) != asked) return;
        if (m_existing.isEmpty()) setStatus(QString(), false);
        head->append(reply->read(TitleScanBytes - head->size()));
        const QString title = LivePage::title(*head).left(200);
        if (!title.isEmpty() && !m_nameWritten) m_name->setText(title);
    });
}
}
