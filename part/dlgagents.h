// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef DLGAGENTS_H
#define DLGAGENTS_H

#include "okularpart_export.h"

#include <QDateTime>
#include <QJsonObject>
#include <QStringList>
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QNetworkAccessManager;
class QPushButton;
namespace Thoughts
{
class GlassesCamera;
}

// Settings › Agents: the reply wakers of the person's Library, one per computer, each waking the
// agents of its own computer when the person replies to their notes or sends them a page: whether
// each runs and which agents it reaches (Claude Code, Codex, Antigravity), from the server's list
// (GET /v1/agent-notes/wakers, which each waker updates every 30 s). Above it, this computer:
// whether its agents answer (AgentSessions::answerHere(); the app runs the waker, Windows and macOS,
// shell/wakersupervisor.h), what keeps its waker from running, and on Windows Set up Claude Code,
// which registers the installation's Thoughts tools at once (claudecode.h). The choice is saved
// through PreferencesDialog's OK/Apply; Set up Claude Code acts when it is chosen. Under them, the
// address of the glasses whose camera a reply to an agent note may use (GlassesCamera), with Test.
class OKULARPART_EXPORT DlgAgents : public QWidget
{
    Q_OBJECT

public:
    explicit DlgAgents(QWidget *parent = nullptr);

    void load();
    void save();
    void setDefaults();
    bool hasChanged() const;
    bool isDefault() const;

    // One waker of the list, as the page shows it.
    struct Waker {
        QString machine;
        bool here = false;  // the one the app runs on this computer
        bool live = false;
        QString status;  // "Running · Claude Code 2.1.334", "Not running since 10 Dec 11:41"
        QString fallback;  // the session that answers what no other agent takes, when it is this waker's
        QStringList agents;  // "Claude Code: 12 open (2 working), 26 closed it can start again", …
    };
    // The server's list as rows: this computer's first, then the running ones, then by name.
    static QList<Waker> wakers(const QJsonObject &answer, const QString &thisMachine);
    // The name this computer's waker registers under (the app's waker's settings, else its rule).
    static QString thisMachine();

Q_SIGNALS:
    void changed();

protected:
    void showEvent(QShowEvent *event) override;

private:
    void refresh();
    void showWakers(const QJsonObject &answer);
    void showThisComputer(bool listedLive);
    void setUpClaudeCode();
    void showClaudeCodeState();
    // Test: whether the glasses at the address typed answer (GlassesCamera::checkReachable).
    void testGlasses();

    QCheckBox *m_answerHere = nullptr;  // null where the app runs no waker (Linux)
    QLabel *m_thisComputer = nullptr;
    QLabel *m_wakers = nullptr;
    QPushButton *m_refresh = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    // Claude Code on this computer (null where the installation has no tools to register).
    QPushButton *m_setUpClaudeCode = nullptr;
    QLabel *m_claudeCodeState = nullptr;
    QDateTime m_listedAt;
    // The glasses camera of replies to agent notes: its address (GlassesCamera::address()).
    QLineEdit *m_glassesAddress = nullptr;
    QPushButton *m_testGlasses = nullptr;
    QLabel *m_glassesState = nullptr;
    Thoughts::GlassesCamera *m_glasses = nullptr;
};

#endif
