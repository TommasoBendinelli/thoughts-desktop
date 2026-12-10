// SPDX-License-Identifier: GPL-2.0-or-later
#include "dlgagents.h"

#include "agentsessionsettings.h"
#include "claudecode.h"
#include "glassescamera.h"
#include "thoughtsplatform.h"
#include "thoughtsserveraddress.h"

#include <KLocalizedString>

#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QVBoxLayout>

#include <algorithm>

using namespace Thoughts;

namespace
{
// Where the app's waker keeps its settings and logs (shell/wakersupervisor.cpp, home()).
QString wakerHome()
{
    return QDir(Platform::applicationDataRoot()).filePath(QStringLiteral("reply-waker"));
}

// The app runs a waker for this computer's agents (shell/shell.cpp).
constexpr bool appRunsWaker()
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return true;
#else
    return false;
#endif
}

enum class Family { ClaudeCode, Codex, Antigravity };

Family familyOf(const QString &kind)
{
    if (kind == QLatin1String("codex")) return Family::Codex;
    if (kind == QLatin1String("antigravity")) return Family::Antigravity;
    return Family::ClaudeCode;  // desktop, terminal, remote_control, headless, unknown
}

QString familyName(Family family)
{
    switch (family) {
    case Family::Codex:
        return i18n("Codex");
    case Family::Antigravity:
        return i18n("Antigravity");
    case Family::ClaudeCode:
        break;
    }
    return i18n("Claude Code");
}

struct Count {
    int total = 0;
    int open = 0;
    int busy = 0;
    int closedWakeable = 0;
};

QString lastLine(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    if (file.size() > 4096) file.seek(file.size() - 4096);
    const QStringList lines = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    return lines.isEmpty() ? QString() : lines.last().trimmed().right(300);
}
}

DlgAgents::DlgAgents(QWidget *parent)
    : QWidget(parent)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(scroll);
    auto *content = new QWidget(scroll);
    scroll->setWidget(content);
    auto *layout = new QVBoxLayout(content);

    const ClaudeCode::BundledTools tools = ClaudeCode::bundledTools();

    // This computer.
    auto *here = new QGroupBox(i18n("This computer"), content);
    here->setObjectName(QStringLiteral("agentsThisComputer"));
    auto *hereLayout = new QVBoxLayout(here);
    if (tools.hasTools()) {
        // Windows: the installation's Thoughts tools, registered for Claude Code at once.
        auto *setUpRow = new QHBoxLayout;
        m_setUpClaudeCode = new QPushButton(i18n("Set up Claude Code"), here);
        m_setUpClaudeCode->setObjectName(QStringLiteral("setUpClaudeCode"));
        m_setUpClaudeCode->setToolTip(i18n("Gives Claude Code on this computer the Thoughts tools, which use your Thoughts sign-in."));
        setUpRow->addWidget(m_setUpClaudeCode);
        setUpRow->addStretch(1);
        hereLayout->addLayout(setUpRow);
        m_claudeCodeState = new QLabel(here);
        m_claudeCodeState->setObjectName(QStringLiteral("claudeCodeState"));
        m_claudeCodeState->setWordWrap(true);
        m_claudeCodeState->setTextInteractionFlags(Qt::TextSelectableByMouse);
        hereLayout->addWidget(m_claudeCodeState);
        connect(m_setUpClaudeCode, &QPushButton::clicked, this, &DlgAgents::setUpClaudeCode);
        showClaudeCodeState();
    }
    if (appRunsWaker() && (tools.hasTools() || !tools.waker.isEmpty())) {
#ifdef Q_OS_MACOS
        const QString answerText = i18n("Let agents on this computer answer (Claude Code, Codex, Antigravity)");
#else
        const QString answerText = i18n("Let Claude Code sessions on this computer answer");
#endif
        m_answerHere = new QCheckBox(answerText, here);
        m_answerHere->setObjectName(QStringLiteral("answerOnThisComputer"));
        hereLayout->addWidget(m_answerHere);
        auto *answerHelp = new QLabel(i18n("Thoughts runs this computer's waker: it lists these agents in Send to Agent and Ask Agent, brings them the pages "
                                           "you send them and your replies to their notes, and starts a closed one again to read them. It runs while "
                                           "Thoughts runs."),
                                      here);
        answerHelp->setWordWrap(true);
        hereLayout->addWidget(answerHelp);
        connect(m_answerHere, &QCheckBox::toggled, this, &DlgAgents::changed);
        connect(m_answerHere, &QCheckBox::toggled, this, [this] { showThisComputer(false); });
    }
    m_thisComputer = new QLabel(here);
    m_thisComputer->setObjectName(QStringLiteral("agentsThisComputerState"));
    m_thisComputer->setWordWrap(true);
    m_thisComputer->setTextInteractionFlags(Qt::TextSelectableByMouse);
    hereLayout->addWidget(m_thisComputer);
    layout->addWidget(here);

    // Every computer's waker.
    auto *all = new QGroupBox(i18n("Reply wakers"), content);
    auto *allLayout = new QVBoxLayout(all);
    auto *intro = new QLabel(i18n("A waker runs on each computer with agents. When you reply to a note or send a page, it wakes the agent it is for on "
                                  "that computer. Agents in claude.ai or ChatGPT have no waker: they see your replies only while they listen."),
                             all);
    intro->setWordWrap(true);
    allLayout->addWidget(intro);
    m_wakers = new QLabel(all);
    m_wakers->setObjectName(QStringLiteral("replyWakers"));
    m_wakers->setTextFormat(Qt::RichText);
    m_wakers->setWordWrap(true);
    m_wakers->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_wakers->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    allLayout->addWidget(m_wakers);
    auto *refreshRow = new QHBoxLayout;
    m_refresh = new QPushButton(i18n("Refresh"), all);
    m_refresh->setObjectName(QStringLiteral("refreshWakers"));
    refreshRow->addWidget(m_refresh);
    refreshRow->addStretch(1);
    allLayout->addLayout(refreshRow);
    connect(m_refresh, &QPushButton::clicked, this, &DlgAgents::refresh);
    layout->addWidget(all);

    // The glasses camera of a reply (part/glassescamera.h).
    auto *glasses = new QGroupBox(i18n("Glasses camera"), content);
    auto *glassesLayout = new QVBoxLayout(glasses);
    auto *glassesHelp = new QLabel(i18n("With your glasses' address here, replies to agent notes offer Glasses while the glasses answer on the network: "
                                        "it takes a picture and adds it to your reply, as the phone's Send with picture does. The glasses must let this "
                                        "computer in (their camera allow-list)."),
                                   glasses);
    glassesHelp->setWordWrap(true);
    glassesLayout->addWidget(glassesHelp);
    auto *glassesRow = new QHBoxLayout;
    auto *glassesLabel = new QLabel(i18nc("the network address of the glasses", "Address:"), glasses);
    m_glassesAddress = new QLineEdit(glasses);
    m_glassesAddress->setObjectName(QStringLiteral("glassesCameraAddress"));
    m_glassesAddress->setPlaceholderText(i18n("e.g. 192.168.1.40 (port 8089 unless you give one)"));
    m_glassesAddress->setClearButtonEnabled(true);
    glassesLabel->setBuddy(m_glassesAddress);
    m_testGlasses = new QPushButton(i18n("Test"), glasses);
    m_testGlasses->setObjectName(QStringLiteral("testGlassesCamera"));
    glassesRow->addWidget(glassesLabel);
    glassesRow->addWidget(m_glassesAddress, 1);
    glassesRow->addWidget(m_testGlasses);
    glassesLayout->addLayout(glassesRow);
    m_glassesState = new QLabel(glasses);
    m_glassesState->setObjectName(QStringLiteral("glassesCameraState"));
    m_glassesState->setWordWrap(true);
    m_glassesState->hide();
    glassesLayout->addWidget(m_glassesState);
    layout->addWidget(glasses);
    connect(m_glassesAddress, &QLineEdit::textChanged, this, [this] {
        m_glassesState->hide();
        m_testGlasses->setEnabled(GlassesCamera::baseUrl(m_glassesAddress->text()).isValid());
        Q_EMIT changed();
    });
    connect(m_testGlasses, &QPushButton::clicked, this, &DlgAgents::testGlasses);
    layout->addStretch(1);

    load();
}

void DlgAgents::load()
{
    if (m_answerHere) {
        const QSignalBlocker answer(m_answerHere);
        m_answerHere->setChecked(AgentSessions::answerHere());
    }
    {
        const QSignalBlocker address(m_glassesAddress);
        m_glassesAddress->setText(GlassesCamera::address());
        m_testGlasses->setEnabled(GlassesCamera::baseUrl(m_glassesAddress->text()).isValid());
    }
    showThisComputer(false);
}

void DlgAgents::save()
{
    if (m_answerHere) AgentSessions::setAnswerHere(m_answerHere->isChecked());
    if (m_glassesAddress->text().trimmed() != GlassesCamera::address()) GlassesCamera::setAddress(m_glassesAddress->text());
}

void DlgAgents::setDefaults()
{
    if (m_answerHere) m_answerHere->setChecked(AgentSessions::answerHereByDefault());
    m_glassesAddress->clear();
}

bool DlgAgents::hasChanged() const
{
    return (m_answerHere && m_answerHere->isChecked() != AgentSessions::answerHere()) || m_glassesAddress->text().trimmed() != GlassesCamera::address();
}

bool DlgAgents::isDefault() const
{
    return (!m_answerHere || m_answerHere->isChecked() == AgentSessions::answerHereByDefault()) && m_glassesAddress->text().trimmed().isEmpty();
}

void DlgAgents::testGlasses()
{
    const QUrl base = GlassesCamera::baseUrl(m_glassesAddress->text());
    if (!base.isValid()) return;
    if (!m_glasses) m_glasses = new GlassesCamera(this);
    m_glasses->setBaseUrl(base);
    m_testGlasses->setEnabled(false);
    m_glassesState->setText(i18n("Asking the glasses…"));
    m_glassesState->show();
    QPointer<DlgAgents> guard(this);
    const QString typed = m_glassesAddress->text();
    m_glasses->checkReachable([guard, typed](GlassesCamera::Problem problem) {
        if (!guard) return;
        guard->m_testGlasses->setEnabled(true);
        if (guard->m_glassesAddress->text() != typed) return;  // typed again meanwhile
        guard->m_glassesState->setText(problem == GlassesCamera::Problem::None ? i18n("The glasses answer. Glasses shows in the reply box while they do.")
                                                                               : GlassesCamera::problemText(problem));
    });
}

void DlgAgents::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // Each time the page comes up, unless it was listed a moment ago.
    if (!m_listedAt.isValid() || m_listedAt.secsTo(QDateTime::currentDateTimeUtc()) > 10) refresh();
}

QString DlgAgents::thisMachine()
{
    QFile config(QDir(wakerHome()).filePath(QStringLiteral("config.json")));
    if (config.open(QIODevice::ReadOnly)) {
        const QString machine = QJsonDocument::fromJson(config.readAll()).object().value(QLatin1String("machine")).toString();
        if (!machine.isEmpty()) return machine;
    }
    // As Wakers::machineName (shell/wakersupervisor.cpp) makes it.
    QString name = AgentSessions::wakerMachine();
    if (name.isEmpty()) name = Platform::computerName().section(QLatin1Char('.'), 0, 0);
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("-"));
    name = name.left(64);
    return name.isEmpty() ? QStringLiteral("machine") : name;
}

QList<DlgAgents::Waker> DlgAgents::wakers(const QJsonObject &answer, const QString &thisMachine)
{
    QList<Waker> rows;
    const QJsonArray listed = answer.value(QLatin1String("wakers")).toArray();
    for (const QJsonValue &value : listed) {
        const QJsonObject waker = value.toObject();
        Waker row;
        row.machine = waker.value(QLatin1String("machine")).toString();
        if (row.machine.isEmpty()) continue;
        row.here = appRunsWaker() && row.machine == thisMachine;
        row.live = waker.value(QLatin1String("live")).toBool();
        const QString claude = waker.value(QLatin1String("claude_version")).toString();
        if (row.live) {
            row.status = claude.isEmpty() ? i18n("Running") : i18n("Running · Claude Code %1", claude);
        } else {
            const QDateTime seen = QDateTime::fromString(waker.value(QLatin1String("last_seen_at")).toString(), Qt::ISODateWithMs);
            row.status = seen.isValid() ? i18n("Not running since %1", QLocale().toString(seen.toLocalTime(), QStringLiteral("d MMM HH:mm"))) : i18n("Not running");
        }
        const QJsonObject fallback = waker.value(QLatin1String("fallback")).toObject();
        const QString fallbackTitle = fallback.value(QLatin1String("title")).toString();
        if (!fallbackTitle.isEmpty()) row.fallback = i18n("Answers what no other agent takes: %1", fallbackTitle);
        else if (waker.value(QLatin1String("new_sessions")).toBool()) row.fallback = i18n("Answers what no other agent takes in a new session");

        QMap<Family, Count> counts;
        for (const QJsonValue &sessionValue : waker.value(QLatin1String("sessions")).toArray()) {
            const QJsonObject session = sessionValue.toObject();
            Count &count = counts[familyOf(session.value(QLatin1String("kind")).toString())];
            const QString state = session.value(QLatin1String("state")).toString();
            ++count.total;
            if (state == QLatin1String("busy")) {
                ++count.open;
                ++count.busy;
            } else if (state == QLatin1String("idle")) {
                ++count.open;
            } else if (session.value(QLatin1String("wakeable")).toBool()) {
                ++count.closedWakeable;
            }
        }
        for (const Family family : {Family::ClaudeCode, Family::Codex, Family::Antigravity}) {
            const Count count = counts.value(family);
            if (count.total == 0) continue;
            QStringList parts;
            if (count.open > 0) {
                parts << (count.busy > 0 ? i18np("1 open (%2 working)", "%1 open (%2 working)", count.open, count.busy) : i18np("1 open", "%1 open", count.open));
            }
            if (count.closedWakeable > 0) parts << i18np("1 closed it can start again", "%1 closed it can start again", count.closedWakeable);
            if (parts.isEmpty()) {
                parts << (family == Family::ClaudeCode ? i18n("none it can wake now")
                                                       : i18np("app not running (1 chat)", "app not running (%1 chats)", count.total));
            }
            row.agents << i18nc("@info agent family: what the waker reaches", "%1: %2", familyName(family), parts.join(QStringLiteral(", ")));
        }
        rows.append(row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Waker &a, const Waker &b) {
        if (a.here != b.here) return a.here;
        if (a.live != b.live) return a.live;
        return a.machine.compare(b.machine, Qt::CaseInsensitive) < 0;
    });
    return rows;
}

void DlgAgents::refresh()
{
    const QString address = ServerAddress::configured();
    QByteArray token = qgetenv("THOUGHTS_TOKEN").trimmed();
    if (token.isEmpty()) token = ServerAddress::storedToken(Platform::desktopDeviceAccount(), address);
    QUrl url(ServerAddress::normalized(address));
    if (token.isEmpty() || !url.isValid() || url.isEmpty()) {
        m_wakers->setText(i18n("Sign in to your Thoughts server to see the wakers."));
        showThisComputer(false);
        return;
    }
    if (!m_network) m_network = new QNetworkAccessManager(this);
    QString base = url.path();
    if (base.endsWith(QLatin1Char('/'))) base.chop(1);
    url.setPath(base + QStringLiteral("/v1/agent-notes/wakers"));
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", "Bearer " + token);
    // The token is this server's: a redirect to another origin is not followed.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    request.setRawHeader("Accept", "application/json");
    request.setTransferTimeout(15000);
    m_refresh->setEnabled(false);
    if (!m_listedAt.isValid()) m_wakers->setText(i18n("Asking the server…"));
    QNetworkReply *reply = m_network->get(request);
    const QPointer<DlgAgents> page(this);
    connect(reply, &QNetworkReply::finished, this, [page, reply] {
        reply->deleteLater();
        if (!page) return;
        page->m_refresh->setEnabled(true);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonDocument answer = QJsonDocument::fromJson(reply->readAll());
        if (reply->error() != QNetworkReply::NoError || status != 200 || !answer.object().value(QLatin1String("wakers")).isArray()) {
            page->m_wakers->setText(status == 404 ? i18n("This Thoughts server does not list its wakers.")
                                                  : i18n("Could not list the wakers: %1", reply->errorString().toHtmlEscaped()));
            page->showThisComputer(false);
            return;
        }
        page->m_listedAt = QDateTime::currentDateTimeUtc();
        page->showWakers(answer.object());
    });
}

void DlgAgents::showWakers(const QJsonObject &answer)
{
    const QList<Waker> rows = wakers(answer, thisMachine());
    if (rows.isEmpty()) {
        m_wakers->setText(i18n("No computer runs a waker yet."));
        showThisComputer(false);
        return;
    }
    const QString running = QStringLiteral("<span style=\"color:%1\">&#9679;</span>").arg(palette().color(QPalette::Window).lightness() < 128 ? QStringLiteral("#30d158") : QStringLiteral("#1fa845"));
    const QString stopped = QStringLiteral("<span style=\"color:%1\">&#9675;</span>").arg(palette().color(QPalette::PlaceholderText).name());
    QString html;
    bool hereLive = false;
    for (const Waker &row : rows) {
        if (row.here) hereLive = row.live;
        html += QStringLiteral("<p>%1 <b>%2</b>%3 · %4").arg(row.live ? running : stopped, row.machine.toHtmlEscaped(),
                                                               row.here ? QStringLiteral(" (%1)").arg(i18n("this computer").toHtmlEscaped()) : QString(),
                                                               row.status.toHtmlEscaped());
        for (const QString &agent : row.agents) html += QStringLiteral("<br>&nbsp;&nbsp;&nbsp;&nbsp;%1").arg(agent.toHtmlEscaped());
        if (!row.fallback.isEmpty()) html += QStringLiteral("<br>&nbsp;&nbsp;&nbsp;&nbsp;%1").arg(row.fallback.toHtmlEscaped());
        html += QStringLiteral("</p>");
    }
    m_wakers->setText(html);
    showThisComputer(hereLive);
}

void DlgAgents::showThisComputer(bool listedLive)
{
    if (!m_thisComputer) return;
    const ClaudeCode::BundledTools tools = ClaudeCode::bundledTools();
    QStringList lines;
    if (!appRunsWaker()) {
        lines << i18n("Thoughts runs no waker on this system: a waker installed by hand serves this computer's agents.");
    } else if (!tools.hasWaker()) {
#ifdef Q_OS_MACOS
        if (!tools.waker.isEmpty()) {
            lines << i18n("The waker needs Python 3 on this Mac. Install Apple's Command Line Tools (run xcode-select --install in Terminal) or "
                          "Python from python.org, then open Settings again.");
        } else
#endif
            lines << i18n("This installation has no waker.");
    } else if (m_answerHere && !m_answerHere->isChecked()) {
        lines << i18n("Off: your replies to this computer's agents go to an agent on another computer instead.");
    } else if (listedLive) {
        lines << i18n("Its waker is running.");
    } else if (ClaudeCode::find().isEmpty()) {
        lines << i18n("Its waker does not run: Claude Code is not installed on this computer.");
    } else if (m_listedAt.isValid()) {
        const QString said = lastLine(QDir(wakerHome()).filePath(QStringLiteral("logs/stderr.log")));
        lines << (said.isEmpty() ? i18n("Its waker is not running yet.") : i18n("Its waker is not running. It last said: %1", said));
    }
    if (appRunsWaker() && tools.hasWaker()) lines << i18n("Python: %1", QDir::toNativeSeparators(tools.pythonw.isEmpty() ? tools.python : tools.pythonw));
    m_thisComputer->setText(lines.join(QLatin1Char('\n')));
    m_thisComputer->setVisible(!lines.isEmpty());
}

void DlgAgents::showClaudeCodeState()
{
    if (!m_claudeCodeState) return;
    m_claudeCodeState->setText(AgentSessions::registeredTools().isEmpty() ? i18n("Claude Code does not have the Thoughts tools yet.")
                                                                           : i18n("Claude Code has the Thoughts tools."));
}

void DlgAgents::setUpClaudeCode()
{
    m_setUpClaudeCode->setEnabled(false);
    m_claudeCodeState->setText(i18n("Setting up Claude Code…"));
    const bool answerFollowedSetUp = m_answerHere && AgentSessions::answerHere() == AgentSessions::answerHereByDefault() && m_answerHere->isChecked() == AgentSessions::answerHere();
    // The app's, not the dialog's: closing Settings meanwhile must not stop claude half way.
    auto *setup = new ClaudeCode::Setup(QCoreApplication::instance());
    const ClaudeCode::BundledTools tools = ClaudeCode::bundledTools();
    const QPointer<DlgAgents> page(this);
    connect(setup, &ClaudeCode::Setup::finished, setup, [page, setup, tools, answerFollowedSetUp](const ClaudeCode::Result &result) {
        setup->deleteLater();
        const bool registered = result.outcome == ClaudeCode::Outcome::Done || result.outcome == ClaudeCode::Outcome::NotSignedIn;
        if (registered) AgentSessions::setRegisteredTools(tools.fingerprint());
        if (!page) return;
        page->m_setUpClaudeCode->setEnabled(true);
        // The sessions answer from now on, unless the person said otherwise.
        if (registered && answerFollowedSetUp) {
            const QSignalBlocker answer(page->m_answerHere);
            page->m_answerHere->setChecked(AgentSessions::answerHere());
        }
        page->m_claudeCodeState->setText(ClaudeCode::describe(result));
    });
    setup->start();
}
