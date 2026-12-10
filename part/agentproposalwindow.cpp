/*
    SPDX-FileCopyrightText: 2026 Tommaso Bendinelli

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "agentproposalwindow.h"
#include "agentconversationopener.h"
#include "proposalprovenance.h"
#include "proposalworddiff.h"
#include "settings.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QCloseEvent>
#include <QFontDatabase>
#include <QHideEvent>
#include <QResizeEvent>
#include <QKeySequence>
#include <QShortcut>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QButtonGroup>
#include <QPushButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStyle>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextOption>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

#include <KLocalizedString>

// QPlainTextEdit only overrides application shortcuts when editable. These
// review fields must retain Copy and Select All while remaining read-only.
class ProposalTextEdit : public QPlainTextEdit
{
public:
    using QPlainTextEdit::QPlainTextEdit;

protected:
    bool event(QEvent *event) override
    {
        if (event->type() == QEvent::ShortcutOverride) {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll)) {
                event->accept();
                return true;
            }
        }
        return QPlainTextEdit::event(event);
    }
};

// The readable comparison: rich text, read-only, with Copy and Select All like the fields above.
class ProposalTextBrowser : public QTextBrowser
{
public:
    using QTextBrowser::QTextBrowser;

protected:
    bool event(QEvent *event) override
    {
        if (event->type() == QEvent::ShortcutOverride) {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll)) {
                event->accept();
                return true;
            }
        }
        return QTextBrowser::event(event);
    }
};

// The proposal's id in the header, to quote to an agent: selectable, a double-click takes all of
// it (word selection would stop at its hyphens), Copy and Select All are its own while it has focus.
class ProposalIdLabel : public QLabel
{
public:
    using QLabel::QLabel;

protected:
    bool event(QEvent *event) override
    {
        if (event->type() == QEvent::ShortcutOverride && hasSelectedText()) {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll)) {
                event->accept();
                return true;
            }
        }
        return QLabel::event(event);
    }
    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        QLabel::mouseDoubleClickEvent(event);
        setSelection(0, int(text().size()));
    }
};

static QString diffViewName(AgentProposalWindow::DiffView view)
{
    switch (view) {
    case AgentProposalWindow::DiffView::SideBySide:
        return QStringLiteral("sideBySide");
    case AgentProposalWindow::DiffView::Latex:
        return QStringLiteral("latex");
    case AgentProposalWindow::DiffView::Inline:
        break;
    }
    return QStringLiteral("inline");
}

AgentProposalWindow::AgentProposalWindow(QWidget *parent)
    : QFrame(parent, Qt::Window)
{
    setObjectName(QStringLiteral("AgentProposalWindow"));
    setWindowTitle(i18n("Agent Edit Proposal"));
    // A window of its own: the reader's ⌘Z and ⇧⌘Z do not reach it (24 Nov).
    connect(new QShortcut(QKeySequence::Undo, this), &QShortcut::activated, this, &AgentProposalWindow::undoRequested);
    connect(new QShortcut(QKeySequence::Redo, this), &QShortcut::activated, this, &AgentProposalWindow::redoRequested);
    setAutoFillBackground(true);
    setFrameStyle(QFrame::Panel | QFrame::Raised);
    // Small, so it shades little of the page beside the passage; a size the user gives it is kept.
    setMinimumSize(360, 280);
    const QSize remembered = KConfigGroup(Okular::Settings::self()->sharedConfig(), QStringLiteral("AgentProposalWindow")).readEntry("Size", QSize());
    resize(remembered.isValid() ? remembered.expandedTo(minimumSize()) : defaultSize());

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);

    m_titleBar = new QWidget(this);
    m_titleBar->setObjectName(QStringLiteral("agentProposalTitleBar"));
    auto *titleLayout = new QHBoxLayout(m_titleBar);
    titleLayout->setContentsMargins(2, 0, 0, 0);
    // The proposal's id (setProposal); the window's own title stays "Agent Edit Proposal".
    m_title = new ProposalIdLabel(i18n("Agent Edit Proposal"), m_titleBar);
    m_title->setObjectName(QStringLiteral("agentProposalId"));
    QFont titleFont = m_title->font();
    titleFont.setBold(true);
    m_title->setFont(titleFont);
    m_title->setTextFormat(Qt::PlainText);
    m_title->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    // A long id is cut at the window's edge rather than widening it; the tooltip has all of it.
    m_title->setMinimumWidth(1);
    titleLayout->addWidget(m_title, 1);
    m_closeButton = new QToolButton(m_titleBar);
    m_closeButton->setObjectName(QStringLiteral("agentProposalClose"));
    m_closeButton->setIcon(QIcon::fromTheme(QStringLiteral("window-close")));
    m_closeButton->setText(i18n("Close"));
    m_closeButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_closeButton->setToolTip(i18n("Close"));
    m_closeButton->setAutoRaise(true);
    titleLayout->addWidget(m_closeButton);
    layout->addWidget(m_titleBar);

    const auto addField = [this, layout](const QString &label, const QString &objectName, int minimumHeight) {
        auto *title = new QLabel(label, this);
        QFont font = title->font();
        font.setBold(true);
        title->setFont(font);
        layout->addWidget(title);
        auto *field = new ProposalTextEdit(this);
        field->setObjectName(objectName);
        field->setReadOnly(true);
        field->setMinimumHeight(minimumHeight);
        field->setTabChangesFocus(true);
        layout->addWidget(field);
        return field;
    };
    m_motivation = addField(i18n("Motivation"), QStringLiteral("agentProposalMotivation"), 40);
    m_motivation->setMaximumHeight(80);

    auto *diffHeader = new QHBoxLayout;
    diffHeader->setContentsMargins(0, 0, 0, 0);
    diffHeader->setSpacing(2);
    auto *diffTitle = new QLabel(i18n("Source change"), this);
    QFont diffTitleFont = diffTitle->font();
    diffTitleFont.setBold(true);
    diffTitle->setFont(diffTitleFont);
    diffHeader->addWidget(diffTitle);
    diffHeader->addStretch(1);
    auto *viewGroup = new QButtonGroup(this);
    const auto addViewButton = [&](const QString &text, const QString &objectName, const QString &toolTip) {
        auto *button = new QToolButton(this);
        button->setObjectName(objectName);
        button->setText(text);
        button->setToolTip(toolTip);
        button->setCheckable(true);
        button->setAutoRaise(true);
        button->setToolButtonStyle(Qt::ToolButtonTextOnly);
        viewGroup->addButton(button);
        diffHeader->addWidget(button);
        return button;
    };
    m_viewInline = addViewButton(i18nc("@option:radio how a proposal's change is shown", "Inline"), QStringLiteral("agentProposalViewInline"),
                                 i18n("Removed and added words in one text"));
    m_viewSideBySide = addViewButton(i18nc("@option:radio how a proposal's change is shown", "Side by side"), QStringLiteral("agentProposalViewSideBySide"),
                                     i18n("The current text beside the proposed text"));
    m_viewLatex = addViewButton(i18nc("@option:radio how a proposal's change is shown", "LaTeX"), QStringLiteral("agentProposalViewLatex"),
                                i18n("The LaTeX source lines that change"));
    layout->addLayout(diffHeader);

    m_diffViews = new QStackedWidget(this);
    m_diffViews->setObjectName(QStringLiteral("agentProposalDiffViews"));
    m_wordDiff = new ProposalTextBrowser(m_diffViews);
    m_wordDiff->setObjectName(QStringLiteral("agentProposalWordDiff"));
    m_wordDiff->setOpenLinks(false);
    m_wordDiff->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    m_wordDiff->setMinimumHeight(72);
    m_wordDiff->setTabChangesFocus(true);
    // Words wrap where they may; a long key or address wraps anywhere rather than widening the text.
    m_wordDiff->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    m_wordDiff->document()->setDocumentMargin(6);
    m_diffViews->addWidget(m_wordDiff);
    m_diff = new ProposalTextEdit(m_diffViews);
    m_diff->setObjectName(QStringLiteral("agentProposalDiff"));
    m_diff->setReadOnly(true);
    m_diff->setMinimumHeight(72);
    m_diff->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_diff->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_diff->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    m_diff->setTabChangesFocus(true);
    m_diffViews->addWidget(m_diff);
    layout->addWidget(m_diffViews, 3);
    connect(m_viewInline, &QToolButton::clicked, this, [this] { setDiffView(DiffView::Inline); });
    connect(m_viewSideBySide, &QToolButton::clicked, this, [this] { setDiffView(DiffView::SideBySide); });
    connect(m_viewLatex, &QToolButton::clicked, this, [this] { setDiffView(DiffView::Latex); });
    const QString rememberedView = KConfigGroup(Okular::Settings::self()->sharedConfig(), QStringLiteral("AgentProposalWindow")).readEntry("View", QString());
    m_diffView = rememberedView == diffViewName(DiffView::SideBySide) ? DiffView::SideBySide
        : rememberedView == diffViewName(DiffView::Latex)             ? DiffView::Latex
                                                                      : DiffView::Inline;
    m_viewInline->setChecked(m_diffView == DiffView::Inline);
    m_viewSideBySide->setChecked(m_diffView == DiffView::SideBySide);
    m_viewLatex->setChecked(m_diffView == DiffView::Latex);
    m_diffViews->setCurrentWidget(m_diffView == DiffView::Latex ? static_cast<QWidget *>(m_diff) : m_wordDiff);

    m_locationIndicator = new QWidget(this);
    m_locationIndicator->setObjectName(QStringLiteral("agentProposalLocationIndicator"));
    auto *locationLayout = new QHBoxLayout(m_locationIndicator);
    locationLayout->setContentsMargins(0, 0, 0, 0);
    locationLayout->setSpacing(4);
    auto *locationIcon = new QLabel(m_locationIndicator);
    locationIcon->setPixmap(QIcon::fromTheme(QStringLiteral("dialog-information")).pixmap(style()->pixelMetric(QStyle::PM_SmallIconSize)));
    locationLayout->addWidget(locationIcon);
    m_locationStatus = new QLabel(i18n("No visible PDF location"), m_locationIndicator);
    m_locationStatus->setObjectName(QStringLiteral("agentProposalLocationStatus"));
    QFont locationFont = m_locationStatus->font();
    if (locationFont.pointSizeF() > 1.0) {
        locationFont.setPointSizeF(locationFont.pointSizeF() - 1.0);
    }
    m_locationStatus->setFont(locationFont);
    locationLayout->addWidget(m_locationStatus);
    locationLayout->addStretch(1);
    const QString locationToolTip = i18n("This proposal does not produce visible PDF content, so there is nowhere in the document to move to.");
    m_locationIndicator->setToolTip(locationToolTip);
    m_locationStatus->setToolTip(locationToolTip);
    m_locationIndicator->hide();
    layout->addWidget(m_locationIndicator);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("agentProposalStatus"));
    m_status->setWordWrap(true);
    m_status->hide();
    layout->addWidget(m_status);

    // Two rows, so the narrow window keeps every button whole: the source and the conversation,
    // then the decision.
    auto *links = new QHBoxLayout;
    auto *actions = new QHBoxLayout;
    m_openSource = new QPushButton(QIcon::fromTheme(QStringLiteral("document-edit")), i18n("Open Source in VS Code"), this);
    m_openSource->setObjectName(QStringLiteral("agentProposalOpenSource"));
    m_openSource->setAutoDefault(false);
    m_openConversation = new QPushButton(QIcon::fromTheme(QStringLiteral("external-link")), i18n("Open Conversation"), this);
    m_openConversation->setObjectName(QStringLiteral("agentProposalOpenConversation"));
    m_openConversation->setAutoDefault(false);
    m_openConversation->setEnabled(false);
    m_reject = new QPushButton(QIcon::fromTheme(QStringLiteral("dialog-cancel")), i18n("Reject Proposal"), this);
    m_reject->setObjectName(QStringLiteral("agentProposalReject"));
    m_reject->setAutoDefault(false);
    m_accept = new QPushButton(QIcon::fromTheme(QStringLiteral("dialog-ok-apply")), i18n("Accept Edit"), this);
    m_accept->setObjectName(QStringLiteral("agentProposalAccept"));
    m_accept->setAutoDefault(false);
    links->addWidget(m_openSource);
    links->addWidget(m_openConversation);
    links->addStretch(1);
    actions->addStretch(1);
    actions->addWidget(m_reject);
    actions->addWidget(m_accept);
    layout->addLayout(links);
    layout->addLayout(actions);

    connect(m_closeButton, &QToolButton::clicked, this, &QWidget::close);
    connect(m_openSource, &QPushButton::clicked, this, [this] { Q_EMIT openSourceRequested(m_proposal.sourcePath, m_proposal.sourceLine); });
    connect(m_openConversation, &QPushButton::clicked, this, [this] {
        if (!m_conversationUrl.isEmpty() && !Thoughts::openAgentConversationUrl(m_conversationUrl)) {
            m_status->setText(m_conversationUrl.startsWith(QLatin1String("codex:")) ? i18n("Could not open the conversation in Codex. Check that Codex is installed.")
                                                                                    : i18n("Could not open the conversation."));
            m_status->show();
        }
    });
    connect(m_reject, &QPushButton::clicked, this, [this] { Q_EMIT resolutionRequested(m_proposal.id, QStringLiteral("disregard")); });
    connect(m_accept, &QPushButton::clicked, this, [this] { Q_EMIT resolutionRequested(m_proposal.id, QStringLiteral("accept")); });
}

void AgentProposalWindow::setProposal(const AgentProposalSidebarEntry &proposal)
{
    m_proposal = proposal;
    m_operationPending = false;
    m_title->setText(proposal.id.isEmpty() ? i18n("Agent Edit Proposal") : proposal.id);
    m_title->setToolTip(proposal.id.isEmpty() ? QString() : i18n("This proposal's id. Double-click to select it, then copy it."));
    m_motivation->setPlainText(proposal.motivation);
    m_conversationUrl = Thoughts::proposalConversationLink(proposal.conversationUrl, proposal.conversationId);
    const bool codex = m_conversationUrl.startsWith(QLatin1String("codex:"));
    m_openConversation->setEnabled(!m_conversationUrl.isEmpty());
    m_openConversation->setText(m_conversationUrl.isEmpty() ? i18n("Open Conversation") : codex ? i18n("Open in Codex") : i18n("Open in Claude"));
    m_openConversation->setToolTip(m_conversationUrl.isEmpty() ? i18n("No link to the conversation that created this proposal is recorded.")
                                   : codex ? i18n("Open the Codex conversation that created this proposal.")
                                           : i18n("Open the Claude conversation that created this proposal."));
    m_diff->setPlainText(Thoughts::proposalLineDiff(proposal.before, proposal.after));
    m_pairs = Thoughts::proposalSentencePairs(proposal.before, proposal.after);
    setLocationUnavailable(false);
    updateDiffFormatting();
    renderWordDiff();
    m_accept->setText(proposal.after.trimmed().isEmpty() ? i18n("Accept Removal") : i18n("Accept Edit"));
    if (proposal.resolutionError.isEmpty()) {
        m_status->clear();
        m_status->hide();
    } else {
        m_status->setText(proposal.resolutionError);
        m_status->show();
    }
    updateActions();
}

void AgentProposalWindow::setLocationUnavailable(bool unavailable)
{
    if (unavailable) {
        const QString message = i18n("No visible PDF location");
        const QString toolTip = i18n("This proposal does not produce visible PDF content, so there is nowhere in the document to move to.");
        m_locationStatus->setText(message);
        m_locationIndicator->setToolTip(toolTip);
        m_locationStatus->setToolTip(toolTip);
    }
    m_locationIndicator->setVisible(unavailable);
}

void AgentProposalWindow::setPdfBuildRequired(bool required)
{
    if (required) {
        const QString message = i18n("Proposed text is not in the current PDF. Build is required.");
        const QString toolTip = i18n("Thoughts moved to the current PDF text. Run Build to compile the proposed text into the PDF.");
        m_locationStatus->setText(message);
        m_locationIndicator->setToolTip(toolTip);
        m_locationStatus->setToolTip(toolTip);
    }
    m_locationIndicator->setVisible(required);
}

void AgentProposalWindow::setOperationPending(bool pending, const QString &message)
{
    m_operationPending = pending;
    if (!message.isEmpty()) {
        m_status->setText(message);
        m_status->show();
    }
    updateActions();
}

void AgentProposalWindow::showResolutionError(const QString &message)
{
    m_operationPending = false;
    m_status->setText(message);
    m_status->show();
    updateActions();
}

void AgentProposalWindow::showResolutionSuccess(const QString &message)
{
    m_operationPending = true;
    m_status->setText(message);
    m_status->show();
    updateActions();
}

QString AgentProposalWindow::proposalId() const
{
    return m_proposal.id;
}

void AgentProposalWindow::setDiffView(DiffView view)
{
    m_diffView = view;
    m_viewInline->setChecked(view == DiffView::Inline);
    m_viewSideBySide->setChecked(view == DiffView::SideBySide);
    m_viewLatex->setChecked(view == DiffView::Latex);
    m_diffViews->setCurrentWidget(view == DiffView::Latex ? static_cast<QWidget *>(m_diff) : m_wordDiff);
    renderWordDiff();
    KConfigGroup(Okular::Settings::self()->sharedConfig(), QStringLiteral("AgentProposalWindow")).writeEntry("View", diffViewName(view));
}

AgentProposalWindow::DiffView AgentProposalWindow::diffView() const
{
    return m_diffView;
}

void AgentProposalWindow::renderWordDiff(bool keepScrollPosition)
{
    // Side by side only when asked for; the LaTeX view keeps the readable text ready behind it.
    const Thoughts::ProposalDiffLayout layout = m_diffView == DiffView::SideBySide ? Thoughts::ProposalDiffLayout::SideBySide : Thoughts::ProposalDiffLayout::Inline;
    const int position = m_wordDiff->verticalScrollBar()->value();
    m_wordDiff->setHtml(Thoughts::proposalWordDiffHtml(m_pairs, layout, m_wordDiff->palette(), m_wordDiff->font()));
    m_wordDiff->verticalScrollBar()->setValue(keepScrollPosition ? position : 0);
}

void AgentProposalWindow::updateDiffFormatting()
{
    const Thoughts::ProposalDiffColors colors = Thoughts::ProposalDiffColors::forPalette(m_diff->palette());
    QList<QTextEdit::ExtraSelection> selections;
    for (QTextBlock block = m_diff->document()->firstBlock(); block.isValid(); block = block.next()) {
        const QString text = block.text();
        if (!text.startsWith(QLatin1Char('-')) && !text.startsWith(QLatin1Char('+'))) {
            continue;
        }
        QTextEdit::ExtraSelection selection;
        selection.cursor = QTextCursor(block);
        selection.cursor.select(QTextCursor::BlockUnderCursor);
        if (text.startsWith(QLatin1Char('-'))) {
            selection.format.setForeground(colors.removedText);
            selection.format.setBackground(colors.removedBackground);
        } else {
            selection.format.setForeground(colors.addedText);
            selection.format.setBackground(colors.addedBackground);
        }
        selection.format.setProperty(QTextFormat::FullWidthSelection, true);
        selections.append(selection);
    }
    m_diff->setExtraSelections(selections);
    m_diff->moveCursor(QTextCursor::Start);
}

void AgentProposalWindow::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    // Light or dark: the marks follow the palette. Once the children have it too (a parent hears of
    // a new palette before its children get it), and once for several changes.
    const QEvent::Type type = event->type();
    if (m_wordDiff && m_diff && !m_restylePending
        && (type == QEvent::PaletteChange || type == QEvent::ApplicationPaletteChange || type == QEvent::StyleChange)) {
        m_restylePending = true;
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_restylePending = false;
                updateDiffFormatting();
                renderWordDiff(true);
            },
            Qt::QueuedConnection);
    }
}

void AgentProposalWindow::closeEvent(QCloseEvent *event)
{
    QFrame::closeEvent(event);
    if (event->isAccepted()) {
        Q_EMIT closed();
    }
}

QSize AgentProposalWindow::defaultSize()
{
    return QSize(440, 360);
}

void AgentProposalWindow::resizeEvent(QResizeEvent *event)
{
    QFrame::resizeEvent(event);
    // Only a size given while it is on screen (by the person using it): the first one is Thoughts' own.
    if (isVisible() && event->oldSize().isValid()) {
        KConfigGroup(Okular::Settings::self()->sharedConfig(), QStringLiteral("AgentProposalWindow")).writeEntry("Size", event->size());
    }
}

void AgentProposalWindow::hideEvent(QHideEvent *event)
{
    QFrame::hideEvent(event);
    Okular::Settings::self()->sharedConfig()->sync();
}

QSize AgentProposalWindow::placedFrameSize() const
{
    // Before the window is first shown its frame is not known yet: about a title bar more.
    const QSize frame = frameGeometry().size();
    return isVisible() || frame != size() ? frame : size() + QSize(0, 28);
}

bool AgentProposalWindow::movedByUser() const
{
    // A few pixels are the window manager's (a frame first known, a nudge on the screen).
    return m_placedAt && (pos() - *m_placedAt).manhattanLength() > 24;
}

void AgentProposalWindow::placeAt(const QPoint &position)
{
    move(position);
    m_placedAt = position;
}

QPoint AgentProposalWindow::besidePosition(const QRect &passage, const QRect &page, const QSize &frame, const QRect &screen)
{
    constexpr int gap = 12;
    const int width = frame.width();
    const int height = frame.height();
    const auto clampX = [&](int x) { return std::clamp(x, screen.left(), std::max(screen.left(), screen.right() + 1 - width)); };
    const auto clampY = [&](int y) { return std::clamp(y, screen.top(), std::max(screen.top(), screen.bottom() + 1 - height)); };
    // Level with the passage's top, a little above it, on the screen.
    const int besideY = clampY(passage.top() - 24);
    // Beside the page, then beside the passage (on the page, but off the passage).
    for (const int left : {page.right() + 1 + gap, page.left() - gap - width, passage.right() + 1 + gap, passage.left() - gap - width}) {
        if (left >= screen.left() && left + width <= screen.right() + 1) return QPoint(left, besideY);
    }
    // Below it, else above it, starting at the passage's left.
    const int x = clampX(passage.left());
    const int below = passage.bottom() + 1 + gap;
    if (below + height <= screen.bottom() + 1) return QPoint(x, below);
    const int above = passage.top() - gap - height;
    if (above >= screen.top()) return QPoint(x, above);
    // Nowhere free: the side with more room, on the screen.
    return QPoint(x, clampY(screen.bottom() - passage.bottom() >= passage.top() - screen.top() ? below : above));
}

void AgentProposalWindow::placeBeside(const QRect &passage, const QRect &page, const QRect &screen)
{
    if (movedByUser() || !passage.isValid() || !screen.isValid()) return;
    placeAt(besidePosition(passage, page, placedFrameSize(), screen));
}

void AgentProposalWindow::placeInCorner(const QRect &view, const QRect &screen)
{
    if (movedByUser() || !view.isValid() || !screen.isValid()) return;
    constexpr int inset = 16;
    const QSize frame = placedFrameSize();
    const int x = std::clamp(view.right() + 1 - inset - frame.width(), screen.left(), std::max(screen.left(), screen.right() + 1 - frame.width()));
    const int y = std::clamp(view.top() + inset, screen.top(), std::max(screen.top(), screen.bottom() + 1 - frame.height()));
    placeAt(QPoint(x, y));
}

void AgentProposalWindow::updateActions()
{
    const bool canResolveLocally = m_proposal.liveSource && m_proposal.sourceSha256.size() == 64 && m_proposal.resolutionError.isEmpty();
    const bool canResolveArtifact = !m_proposal.localSourcePresent && m_proposal.bundleId.size() == 64 && m_proposal.resolutionError.isEmpty();
    const bool canResolve = !m_operationPending && !m_proposal.id.isEmpty() && (canResolveLocally || canResolveArtifact);
    m_accept->setEnabled(canResolve);
    m_reject->setEnabled(canResolve);
    m_openSource->setEnabled(!m_operationPending && !m_proposal.sourcePath.isEmpty() && m_proposal.sourceLine > 0);
}
