// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDialog>
#include <QList>
#include <QPointer>
#include <QString>

class QComboBox;
class QLabel;
class QLineEdit;
class QNetworkAccessManager;
class QNetworkReply;
class QPushButton;
class QTimer;

namespace Thoughts
{
// Add Live Page… of the Library: the address of a web page (filled from the clipboard when it holds
// one), its name (the host and path until the user writes one or the page's <title> arrives) and,
// for a Project with several folders, the folder it goes to. The caller writes the page
// (LivePage::addLivePage); the dialog only collects the three and says when the Project has a live
// page for the address already, which Add then opens.
class AddLivePageDialog : public QDialog
{
public:
    struct Folder {
        QString path; // relative to the docs root: docs-<name> or a Project's default folder
        QString label;
    };
    AddLivePageDialog(const QString &projectName, const QString &docsRoot, const QList<Folder> &folders, const QString &preferredFolder,
                      QWidget *parent = nullptr);
    ~AddLivePageDialog() override;

    QString address() const;
    // The name the page gets: the one written, else the default (LivePage::defaultName).
    QString name() const;
    QString folder() const;
    // A live page of the Project with the address, fragment aside: its page path, else empty.
    QString existingPage() const { return m_existing; }
    // @p text when it is a single http or https address (the clipboard's text), else empty.
    static QString clipboardAddress(const QString &text);
    // Turns the page title lookup off or on (tests: no network unless they serve the page).
    static void setTitleLookupEnabled(bool enabled);

private:
    void addressEdited();
    void check();
    void lookUpTitle();
    void setStatus(const QString &text, bool problem);

    QString m_docsRoot;
    QStringList m_folders;
    QString m_existing;
    QString m_lookedUp; // the address whose title was asked for
    bool m_nameWritten = false;
    QLineEdit *m_address = nullptr;
    QLineEdit *m_name = nullptr;
    QComboBox *m_folder = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_add = nullptr;
    QTimer *m_lookupTimer = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    QPointer<QNetworkReply> m_reply;
};
}
