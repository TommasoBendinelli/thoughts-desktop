// SPDX-License-Identifier: GPL-2.0-or-later
// The Library's Add Live Page… (11 Dec 2026): the page a Project gets (the stub of
// html-live-pages.md §1 in <folder>/tex/support/html, remembered as written here so it opens before
// Sync), a live page the Project has already, addresses that are refused, the file names new pages
// get, and the dialog that asks for the address and the name. And Remove Page…: the notes that link
// a page, and its file going to the Trash with the removal recorded for Sync.
#include "core/htmllivepage.h"
#include "shell/addlivepagedialog.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

namespace
{
const QString Folder = QStringLiteral("docs-runs");
const QString DefaultFolder = QStringLiteral(".thoughts/projects/") + QString(64, QLatin1Char('a')) + QStringLiteral("/default");

bool write(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray read(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QStringList pagesOf(const QString &docsRoot, const QString &folder)
{
    return QDir(QDir(docsRoot).filePath(folder + QStringLiteral("/tex/support/html"))).entryList(QDir::Files, QDir::Name);
}
}

class AddLivePageTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanupTestCase();
    void addingAPage();
    void aDuplicateAddressOpensThePageThere();
    void badAddressesWriteNothing();
    void uniqueFileNames();
    void defaultNames();
    void dialogTakesTheClipboardsAddress();
    void dialogNameFollowsTheAddressUntilWritten();
    void dialogFolders();
    void dialogSaysWhenTheProjectHasThePage();
    void dialogLooksUpThePageTitle();
    void notesThatLinkAPage();
    void removingAPage();
    void aRemovalThatCannotReachTheTrashChangesNothing();

private:
    QTemporaryDir m_docs;
    QString m_root;
};

void AddLivePageTest::initTestCase()
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setOrganizationName(QStringLiteral("ThoughtsAutotests"));
    QCoreApplication::setApplicationName(QStringLiteral("addlivepagetest"));
    static QTemporaryDir settings;
    QVERIFY(settings.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    Thoughts::AddLivePageDialog::setTitleLookupEnabled(false);
}

void AddLivePageTest::init()
{
    QVERIFY(m_docs.isValid());
    static int run = 0;
    m_root = m_docs.filePath(QStringLiteral("library-%1").arg(++run));
    QVERIFY(QDir().mkpath(QDir(m_root).filePath(Folder + QStringLiteral("/tex"))));
    QVERIFY(QDir().mkpath(QDir(m_root).filePath(DefaultFolder)));
    Thoughts::LivePage::forgetWrites();
    QFile::remove(Thoughts::LivePage::pageRemovalsFile());
    Thoughts::LivePage::setTrashForTests({});
}

void AddLivePageTest::cleanupTestCase()
{
    Thoughts::LivePage::forgetWrites();
    QFile::remove(Thoughts::LivePage::pageRemovalsFile());
    Thoughts::LivePage::setTrashForTests({});
}

void AddLivePageTest::addingAPage()
{
    const QString typed = QStringLiteral("https://reports.example.org/weekly?run=12#latest");
    const auto added = Thoughts::LivePage::addLivePage(m_root, Folder, {DefaultFolder, Folder}, typed, QStringLiteral("Weekly report"));
    QVERIFY2(added.error.isEmpty(), qPrintable(added.error));
    QVERIFY(added.existing.isEmpty());
    QCOMPARE(added.path, Folder + QStringLiteral("/tex/support/html/weekly-report.html"));
    // The stub of §1, the address as typed (its fragment too) and the name as its title.
    const QByteArray stub = read(QDir(m_root).filePath(added.path));
    QCOMPARE(stub, Thoughts::LivePage::stubHtml(QUrl(typed), QStringLiteral("Weekly report")));
    QCOMPARE(Thoughts::LivePage::stubAddress(stub).toString(QUrl::FullyEncoded), typed);
    QCOMPARE(Thoughts::LivePage::title(stub), QStringLiteral("Weekly report"));
    // Opened from this computer's copy until a PDF of the folder carries it.
    const auto written = Thoughts::LivePage::writtenPage(added.path, {}, m_root);
    QVERIFY(written.isValid());
    QCOMPARE(read(written.file), stub);
    // Nothing else in the folder: Sync sends this one file as a new page.
    QCOMPARE(pagesOf(m_root, Folder), QStringList{QStringLiteral("weekly-report.html")});

    // Without a name: the host and path.
    const auto unnamed = Thoughts::LivePage::addLivePage(m_root, DefaultFolder, {DefaultFolder, Folder}, QStringLiteral("http://localhost:18770/curves/"), QString());
    QVERIFY2(unnamed.error.isEmpty(), qPrintable(unnamed.error));
    QCOMPARE(unnamed.path, DefaultFolder + QStringLiteral("/tex/support/html/localhost-18770-curves.html"));
    QCOMPARE(Thoughts::LivePage::title(read(QDir(m_root).filePath(unnamed.path))), QStringLiteral("localhost:18770/curves"));
}

void AddLivePageTest::aDuplicateAddressOpensThePageThere()
{
    const QStringList folders{DefaultFolder, Folder};
    const auto first = Thoughts::LivePage::addLivePage(m_root, Folder, folders, QStringLiteral("https://reports.example.org/weekly#latest"), QStringLiteral("Weekly"));
    QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
    // The same page: another fragment, none, the scheme's own port, the host in capitals; and
    // from another folder of the Project.
    for (const QString &again : {QStringLiteral("https://reports.example.org/weekly"), QStringLiteral("https://reports.example.org/weekly#older"),
                                 QStringLiteral("https://REPORTS.example.org:443/weekly")}) {
        for (const QString &folder : folders) {
            const auto added = Thoughts::LivePage::addLivePage(m_root, folder, folders, again, QStringLiteral("Copy"));
            QVERIFY2(added.error.isEmpty(), qPrintable(again + QStringLiteral(": ") + added.error));
            QCOMPARE(added.existing, first.path);
            QVERIFY(added.path.isEmpty());
        }
    }
    QCOMPARE(pagesOf(m_root, Folder), QStringList{QStringLiteral("weekly.html")});
    QVERIFY(pagesOf(m_root, DefaultFolder).isEmpty());
    QCOMPARE(Thoughts::LivePage::findLivePage(m_root, folders, QUrl(QStringLiteral("https://reports.example.org/weekly#x"))), first.path);
    // Another query, path or port is another page.
    for (const QString &other : {QStringLiteral("https://reports.example.org/weekly?run=2"), QStringLiteral("https://reports.example.org/weekly/"),
                                 QStringLiteral("https://reports.example.org:8443/weekly"), QStringLiteral("http://reports.example.org/weekly")}) {
        const auto added = Thoughts::LivePage::addLivePage(m_root, Folder, folders, other, QStringLiteral("Weekly"));
        QVERIFY2(added.existing.isEmpty() && !added.path.isEmpty(), qPrintable(other));
    }
    // An empty path is "/".
    QVERIFY(!Thoughts::LivePage::addLivePage(m_root, Folder, folders, QStringLiteral("https://curves.example.org"), QString()).path.isEmpty());
    QVERIFY(!Thoughts::LivePage::addLivePage(m_root, Folder, folders, QStringLiteral("https://curves.example.org/"), QString()).existing.isEmpty());
    // A saved copy of the address is no live page: adding it live is allowed.
    QVERIFY(write(QDir(m_root).filePath(Folder + QStringLiteral("/tex/support/html/saved.html")),
                  "<!doctype html><meta name=\"thoughts-live-source\" content=\"https://saved.example.org/\"><title>Saved</title><p>Then."));
    QVERIFY(Thoughts::LivePage::addLivePage(m_root, Folder, folders, QStringLiteral("https://saved.example.org/"), QString()).existing.isEmpty());
}

void AddLivePageTest::badAddressesWriteNothing()
{
    for (const QString &bad : {QString(), QStringLiteral("   "), QStringLiteral("reports.example.org/weekly"), QStringLiteral("ftp://files.example.org/a"),
                               QStringLiteral("javascript:alert(1)"), QStringLiteral("https://alex:secret@reports.example.org/"),
                               QStringLiteral("https://reports.example.org/a page"), QStringLiteral("https:///weekly"),
                               QString(QStringLiteral("https://reports.example.org/") + QString(2100, QLatin1Char('a')))}) {
        const auto added = Thoughts::LivePage::addLivePage(m_root, Folder, {Folder}, bad, QStringLiteral("Bad"));
        QVERIFY2(!added.error.isEmpty(), qPrintable(bad));
        QVERIFY(added.path.isEmpty() && added.existing.isEmpty());
    }
    // A folder that is not a source folder, or one not on this computer.
    QVERIFY(!Thoughts::LivePage::addLivePage(m_root, QStringLiteral("elsewhere"), {}, QStringLiteral("https://a.example.org/"), QString()).error.isEmpty());
    QVERIFY(!Thoughts::LivePage::addLivePage(m_root, QStringLiteral("docs-missing"), {}, QStringLiteral("https://a.example.org/"), QString()).error.isEmpty());
    QVERIFY(pagesOf(m_root, Folder).isEmpty());
    QVERIFY(!QFileInfo::exists(QDir(m_root).filePath(QStringLiteral("docs-missing"))));
}

void AddLivePageTest::uniqueFileNames()
{
    const QString html = Folder + QStringLiteral("/tex/support/html/");
    const auto add = [&](const QString &address, const QString &name) {
        const auto added = Thoughts::LivePage::addLivePage(m_root, Folder, {Folder}, address, name);
        return added.path.mid(html.size());
    };
    QCOMPARE(add(QStringLiteral("https://a.example.org/"), QStringLiteral("Training curves")), QStringLiteral("training-curves.html"));
    QCOMPARE(add(QStringLiteral("https://b.example.org/"), QStringLiteral("Training curves")), QStringLiteral("training-curves-2.html"));
    QCOMPARE(add(QStringLiteral("https://c.example.org/"), QStringLiteral("training  CURVES!")), QStringLiteral("training-curves-3.html"));
    // Case aside: the Mac's and Windows' file systems would make it the same file.
    QVERIFY(write(QDir(m_root).filePath(html + QStringLiteral("Results.html")), "<p>Results"));
    QCOMPARE(add(QStringLiteral("https://d.example.org/"), QStringLiteral("results")), QStringLiteral("results-2.html"));
    // A page of the folder's list that Sync has not brought here yet.
    const QJsonObject list{{QStringLiteral("schema_version"), 1},
                           {QStringLiteral("attachments"), QJsonArray{QJsonObject{{QStringLiteral("path"), QString(html + QStringLiteral("report.html"))}}}}};
    QVERIFY(write(QDir(m_root).filePath(Folder + QStringLiteral("/tex/support/thoughts_html_attachments.txt")), QJsonDocument(list).toJson()));
    QCOMPARE(add(QStringLiteral("https://e.example.org/"), QStringLiteral("Report")), QStringLiteral("report-2.html"));
    // Accents dropped; a name with no letters or digits: the host's; a long name: its start.
    QCOMPARE(add(QStringLiteral("https://f.example.org/"), QStringLiteral("Résumé ⭐ 2026")), QStringLiteral("resume-2026.html"));
    QCOMPARE(add(QStringLiteral("https://reports.example.org/"), QStringLiteral("★ ★")), QStringLiteral("reports-example-org.html"));
    const QString longName = add(QStringLiteral("https://g.example.org/"), QString(90, QLatin1Char('x')));
    QCOMPARE(longName, QString(60, QLatin1Char('x')) + QStringLiteral(".html"));
    // Every name is one the server takes for a page (html-pages.md: [A-Za-z0-9][A-Za-z0-9_.-]{0,122}.html).
    const QRegularExpression pageName(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.-]{0,122}\\.html$"));
    for (const QString &file : pagesOf(m_root, Folder)) QVERIFY2(pageName.match(file).hasMatch(), qPrintable(file));
    QCOMPARE(Thoughts::LivePage::newPagePath(m_root, QStringLiteral("not-a-folder"), QStringLiteral("x")), QString());
}

void AddLivePageTest::defaultNames()
{
    QCOMPARE(Thoughts::LivePage::defaultName(QUrl(QStringLiteral("https://reports.example.org/weekly/"))), QStringLiteral("reports.example.org/weekly"));
    QCOMPARE(Thoughts::LivePage::defaultName(QUrl(QStringLiteral("https://server.example.org:8770/?r=7"))), QStringLiteral("server.example.org:8770"));
    QCOMPARE(Thoughts::LivePage::defaultName(QUrl(QStringLiteral("https://reports.example.org:443/a#b"))), QStringLiteral("reports.example.org/a"));
    QCOMPARE(Thoughts::LivePage::defaultName(QUrl(QStringLiteral("ftp://reports.example.org/"))), QString());
    QCOMPARE(Thoughts::LivePage::sameAddressKey(QUrl(QStringLiteral("https://Reports.example.org:443#top"))), QStringLiteral("https://reports.example.org/"));
}

void AddLivePageTest::dialogTakesTheClipboardsAddress()
{
    using Dialog = Thoughts::AddLivePageDialog;
    QCOMPARE(Dialog::clipboardAddress(QStringLiteral("  https://reports.example.org/weekly#latest\n")), QStringLiteral("https://reports.example.org/weekly#latest"));
    QCOMPARE(Dialog::clipboardAddress(QStringLiteral("reports.example.org")), QString());
    QCOMPARE(Dialog::clipboardAddress(QStringLiteral("https://a.example.org/\nhttps://b.example.org/")), QString());
    QCOMPARE(Dialog::clipboardAddress(QStringLiteral("mailto:alex@example.org")), QString());
    QApplication::clipboard()->setText(QStringLiteral("https://reports.example.org/weekly#latest"));
    {
        Dialog dialog(QStringLiteral("Runs"), m_root, {{Folder, QStringLiteral("Runs")}}, Folder);
        auto *address = dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"));
        QVERIFY(address);
        QCOMPARE(address->text(), QStringLiteral("https://reports.example.org/weekly#latest"));
        QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("addLivePageAddButton"))->isEnabled());
        QCOMPARE(dialog.address(), QStringLiteral("https://reports.example.org/weekly#latest"));
        QCOMPARE(dialog.folder(), Folder);
        // One folder: nothing to choose.
        QVERIFY(!dialog.findChild<QComboBox *>(QStringLiteral("addLivePageFolder")));
    }
    QApplication::clipboard()->setText(QStringLiteral("a sentence, not an address"));
    Dialog empty(QStringLiteral("Runs"), m_root, {{Folder, QStringLiteral("Runs")}}, Folder);
    QVERIFY(empty.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"))->text().isEmpty());
    QVERIFY(!empty.findChild<QPushButton *>(QStringLiteral("addLivePageAddButton"))->isEnabled());
    QVERIFY(empty.findChild<QLabel *>(QStringLiteral("addLivePageStatus"))->text().isEmpty());
    // A bad address: Add is off and the dialog says why.
    empty.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"))->setText(QStringLiteral("ftp://files.example.org/"));
    QVERIFY(!empty.findChild<QPushButton *>(QStringLiteral("addLivePageAddButton"))->isEnabled());
    QVERIFY2(empty.findChild<QLabel *>(QStringLiteral("addLivePageStatus"))->text().contains(QStringLiteral("http")),
             qPrintable(empty.findChild<QLabel *>(QStringLiteral("addLivePageStatus"))->text()));
}

void AddLivePageTest::dialogNameFollowsTheAddressUntilWritten()
{
    QApplication::clipboard()->clear();
    Thoughts::AddLivePageDialog dialog(QStringLiteral("Runs"), m_root, {{Folder, QStringLiteral("Runs")}}, Folder);
    auto *address = dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"));
    auto *name = dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageName"));
    QVERIFY(address && name);
    address->setText(QStringLiteral("https://reports.example.org/weekly/"));
    QCOMPARE(name->text(), QStringLiteral("reports.example.org/weekly"));
    address->setText(QStringLiteral("https://reports.example.org/monthly"));
    QCOMPARE(name->text(), QStringLiteral("reports.example.org/monthly"));
    // Written by the user: it stays.
    name->selectAll();
    QTest::keyClicks(name, QStringLiteral("Monthly report"));
    address->setText(QStringLiteral("https://reports.example.org/yearly"));
    QCOMPARE(name->text(), QStringLiteral("Monthly report"));
    QCOMPARE(dialog.name(), QStringLiteral("Monthly report"));
    // Cleared: the default again.
    name->selectAll();
    QTest::keyClick(name, Qt::Key_Backspace);
    QCOMPARE(dialog.name(), QStringLiteral("reports.example.org/yearly"));
    address->setText(QStringLiteral("https://reports.example.org/daily"));
    QCOMPARE(name->text(), QStringLiteral("reports.example.org/daily"));
}

void AddLivePageTest::dialogFolders()
{
    Thoughts::AddLivePageDialog dialog(QStringLiteral("Runs"), m_root, {{DefaultFolder, QStringLiteral("Project folder")}, {Folder, QStringLiteral("Runs")}}, Folder);
    auto *folders = dialog.findChild<QComboBox *>(QStringLiteral("addLivePageFolder"));
    QVERIFY(folders);
    QCOMPARE(folders->count(), 2);
    QCOMPARE(folders->currentText(), QStringLiteral("Runs"));
    QCOMPARE(dialog.folder(), Folder);
    folders->setCurrentIndex(0);
    QCOMPARE(dialog.folder(), DefaultFolder);
}

void AddLivePageTest::dialogSaysWhenTheProjectHasThePage()
{
    const auto first = Thoughts::LivePage::addLivePage(m_root, DefaultFolder, {DefaultFolder, Folder}, QStringLiteral("https://reports.example.org/weekly"),
                                                       QStringLiteral("Weekly report"));
    QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
    QApplication::clipboard()->setText(QStringLiteral("https://reports.example.org/weekly#this-week"));
    Thoughts::AddLivePageDialog dialog(QStringLiteral("Runs"), m_root, {{DefaultFolder, QStringLiteral("Project folder")}, {Folder, QStringLiteral("Runs")}}, Folder);
    QCOMPARE(dialog.existingPage(), first.path);
    auto *status = dialog.findChild<QLabel *>(QStringLiteral("addLivePageStatus"));
    QVERIFY2(status->text().contains(QStringLiteral("already has a live page")) && status->text().contains(QStringLiteral("Weekly report")), qPrintable(status->text()));
    auto *add = dialog.findChild<QPushButton *>(QStringLiteral("addLivePageAddButton"));
    QCOMPARE(add->text(), QStringLiteral("Open Page"));
    QVERIFY(add->isEnabled());
    // Another address: Add again.
    dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"))->setText(QStringLiteral("https://reports.example.org/monthly"));
    QVERIFY(dialog.existingPage().isEmpty());
    QCOMPARE(add->text(), QStringLiteral("Add"));
    QVERIFY(status->text().isEmpty());
}

void AddLivePageTest::dialogLooksUpThePageTitle()
{
    QTcpServer site;
    QVERIFY(site.listen(QHostAddress::LocalHost));
    QStringList asked;
    connect(&site, &QTcpServer::newConnection, &site, [&site, &asked] {
        while (QTcpSocket *socket = site.nextPendingConnection()) {
            connect(socket, &QTcpSocket::readyRead, socket, [socket, &asked] {
                const QByteArray request = socket->readAll();
                asked.append(QString::fromLatin1(request.left(request.indexOf('\r'))));
                const QByteArray body = "<!doctype html><html><head><title>Searcher &amp; drafter curves</title></head><body>Loss</body></html>";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        }
    });
    Thoughts::AddLivePageDialog::setTitleLookupEnabled(true);
    QApplication::clipboard()->clear();
    {
        Thoughts::AddLivePageDialog dialog(QStringLiteral("Runs"), m_root, {{Folder, QStringLiteral("Runs")}}, Folder);
        auto *name = dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageName"));
        dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"))->setText(QStringLiteral("http://127.0.0.1:%1/curves?r=7#loss").arg(site.serverPort()));
        QCOMPARE(name->text(), QStringLiteral("127.0.0.1:%1/curves").arg(site.serverPort()));
        QTRY_COMPARE_WITH_TIMEOUT(name->text(), QStringLiteral("Searcher & drafter curves"), 5000);
        // Asked once, without the fragment.
        QCOMPARE(asked, QStringList{QStringLiteral("GET /curves?r=7 HTTP/1.1")});
    }
    {
        // A name the user wrote is not replaced, and nothing is asked.
        Thoughts::AddLivePageDialog dialog(QStringLiteral("Runs"), m_root, {{Folder, QStringLiteral("Runs")}}, Folder);
        auto *name = dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageName"));
        QTest::keyClicks(name, QStringLiteral("My curves"));
        dialog.findChild<QLineEdit *>(QStringLiteral("addLivePageAddress"))->setText(QStringLiteral("http://127.0.0.1:%1/other").arg(site.serverPort()));
        QTest::qWait(900);
        QCOMPARE(name->text(), QStringLiteral("My curves"));
        QCOMPARE(asked.size(), 1);
    }
    Thoughts::AddLivePageDialog::setTitleLookupEnabled(false);
}

// The notes of the page's folder whose thoughts-html: links name it, in LaTeX and Markdown.
void AddLivePageTest::notesThatLinkAPage()
{
    const QString page = Folder + QStringLiteral("/tex/support/html/curves.html");
    const QDir root(m_root);
    QVERIFY(write(root.filePath(page), "<!doctype html><title>Curves</title>"));
    QVERIFY(write(root.filePath(Folder + QStringLiteral("/tex/source/report.tex")),
                  "See \\href{thoughts-html:docs-runs/tex/support/html/curves.html\\#loss}{the curves}.\n"));
    QVERIFY(write(root.filePath(Folder + QStringLiteral("/markdown/notes.md")), "[curves](thoughts-html:docs-runs/tex/support/html/curves.html#loss)\n"));
    // Another page, a bare file name, a page linking it and a note of another folder are not notes that link it.
    QVERIFY(write(root.filePath(Folder + QStringLiteral("/tex/source/other.tex")),
                  "\\href{thoughts-html:docs-runs/tex/support/html/curves-old.html}{old} and curves.html\n"));
    QVERIFY(write(root.filePath(Folder + QStringLiteral("/tex/support/html/index.html")),
                  "<a href=\"thoughts-html:docs-runs/tex/support/html/curves.html\">curves</a>"));
    QVERIFY(write(root.filePath(DefaultFolder + QStringLiteral("/notes.md")), "[curves](thoughts-html:docs-runs/tex/support/html/curves.html)\n"));
    QCOMPARE(Thoughts::LivePage::notesLinkingPage(m_root, page),
             (QStringList{Folder + QStringLiteral("/markdown/notes.md"), Folder + QStringLiteral("/tex/source/report.tex")}));
    QVERIFY(Thoughts::LivePage::notesLinkingPage(m_root, Folder + QStringLiteral("/tex/support/html/index.html")).isEmpty());
    QVERIFY(Thoughts::LivePage::notesLinkingPage(m_root, QStringLiteral("docs-runs/tex/source/report.tex")).isEmpty());
}

// A saved copy and a live page go to the Trash (here a folder of the test), each removal recorded
// with the bytes removed, and a version written here is forgotten.
void AddLivePageTest::removingAPage()
{
    QTemporaryDir trash;
    QVERIFY(trash.isValid());
    QStringList trashed;
    Thoughts::LivePage::setTrashForTests([&](const QString &file) {
        trashed.append(QDir(m_root).relativeFilePath(file));
        return QFile::rename(file, QDir(trash.path()).filePath(QString::number(trashed.size()) + QStringLiteral(".html")));
    });
    const QDir root(m_root);
    const QString saved = Folder + QStringLiteral("/tex/support/html/results.html");
    const QByteArray savedBytes = "<!doctype html><title>Results table</title><p>Every run.";
    QVERIFY(write(root.filePath(saved), savedBytes));
    const auto added = Thoughts::LivePage::addLivePage(m_root, DefaultFolder, {DefaultFolder}, QStringLiteral("https://runs.example.org/curves"), QString());
    QVERIFY2(added.error.isEmpty(), qPrintable(added.error));
    const QByteArray liveBytes = read(root.filePath(added.path));
    QVERIFY(Thoughts::LivePage::writtenPage(added.path, {}, m_root).isValid());

    QString error;
    QVERIFY2(Thoughts::LivePage::removeLibraryPage(m_root, saved, &error), qPrintable(error));
    QVERIFY2(Thoughts::LivePage::removeLibraryPage(m_root, added.path, &error), qPrintable(error));
    QCOMPARE(trashed, (QStringList{saved, added.path}));
    QVERIFY(!QFileInfo::exists(root.filePath(saved)) && !QFileInfo::exists(root.filePath(added.path)));
    QCOMPARE(read(QDir(trash.path()).filePath(QStringLiteral("1.html"))), savedBytes);
    // Recorded for Sync: the bytes each page had.
    const QJsonObject record = QJsonDocument::fromJson(read(Thoughts::LivePage::pageRemovalsFile())).object().value(QStringLiteral("pages")).toObject();
    QCOMPARE(record.value(saved).toString(), QString::fromLatin1(QCryptographicHash::hash(savedBytes, QCryptographicHash::Sha256).toHex()));
    QCOMPARE(record.value(added.path).toString(), QString::fromLatin1(QCryptographicHash::hash(liveBytes, QCryptographicHash::Sha256).toHex()));
    QVERIFY(!Thoughts::LivePage::writtenPage(added.path, {}, m_root).isValid());
    // Gone already, or not a page: refused.
    QVERIFY(!Thoughts::LivePage::removeLibraryPage(m_root, saved, &error));
    QVERIFY2(error.contains(QStringLiteral("not on this computer")), qPrintable(error));
    QVERIFY(!Thoughts::LivePage::removeLibraryPage(m_root, Folder + QStringLiteral("/tex/source/report.tex"), &error));
    QCOMPARE(trashed.size(), 2);
}

// No Trash (a test without one, or a volume without a Trash): the page stays and nothing is recorded.
void AddLivePageTest::aRemovalThatCannotReachTheTrashChangesNothing()
{
    const QString page = Folder + QStringLiteral("/tex/support/html/results.html");
    QVERIFY(write(QDir(m_root).filePath(page), "<!doctype html><p>kept"));
    QString error;
    QVERIFY(!Thoughts::LivePage::removeLibraryPage(m_root, page, &error));
    QVERIFY2(error.contains(QStringLiteral("Could not move results.html")), qPrintable(error));
    QVERIFY(QFileInfo::exists(QDir(m_root).filePath(page)));
    QVERIFY(!QFileInfo::exists(Thoughts::LivePage::pageRemovalsFile()));
    Thoughts::LivePage::setTrashForTests([](const QString &) { return false; });
    QVERIFY(!Thoughts::LivePage::removeLibraryPage(m_root, page, &error));
    QVERIFY(QFileInfo::exists(QDir(m_root).filePath(page)));
    QVERIFY(!QFileInfo::exists(Thoughts::LivePage::pageRemovalsFile()));
}

QTEST_MAIN(AddLivePageTest)
#include "addlivepagetest.moc"
