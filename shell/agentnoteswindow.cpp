// SPDX-License-Identifier: GPL-2.0-or-later
#include "agentnoteswindow.h"

#include "../part/agentsessionsettings.h"
#include "../part/claudecode.h"
#include "../part/thoughtsplatform.h"

#include "../part/glassescamera.h"
#include "agentnotecomposer.h"
#include "developerlog.h"
#include "commentcodexlauncher.h"
#include "sessionstarter.h"

#include <KLocalizedString>

#include <algorithm>
#include <cmath>

#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QGuiApplication>
#include <QImageReader>
#include <QMimeData>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QComboBox>
#include <QSignalBlocker>
#include <QToolTip>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QAction>
#include <QSettings>
#include <QUuid>
#include <QShortcut>
#include <QStyle>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>

namespace Thoughts
{

using AgentNotes::Note;
using AgentNotes::Reply;

namespace
{
QString firstLine(const QString &text, int limit = 160)
{
    QString line = text.simplified();
    if (line.size() > limit) line = line.left(limit - 1) + QChar(0x2026);
    return line;
}

QColor secondaryText(const QPalette &palette)
{
    QColor color = palette.color(QPalette::WindowText);
    color.setAlphaF(0.6);
    return color;
}

// The dot of a session at work: green, as a "live" light.
QColor workingColor(const QPalette &palette)
{
    return palette.color(QPalette::Window).lightnessF() < 0.5 ? QColor(0x30, 0xd1, 0x58) : QColor(0x1f, 0xa8, 0x45);
}

QPixmap workingDot(const QPalette &palette, qreal opacity, qreal devicePixelRatio)
{
    const int side = 16;
    QPixmap pixmap(QSize(side, side) * devicePixelRatio);
    pixmap.setDevicePixelRatio(devicePixelRatio);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    QColor color = workingColor(palette);
    color.setAlphaF(opacity);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(4, 4, 8, 8));
    return pixmap;
}

// Title, then "time · sender · replies", then the start of the message; a dot when unread, a
// pulsing green one on the meta line when the session that sent it is at work.
class NoteItemDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override
    {
        // Any width: a row is as wide as the list, a narrow sidebar's too (the text elides).
        const QFontMetrics metrics(option.font);
        return QSize(120, metrics.height() * 3 + metrics.leading() * 2 + 18);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem base(option);
        initStyleOption(&base, index);
        base.text.clear();
        base.icon = QIcon();
        const QWidget *widget = option.widget;
        QStyle *style = widget ? widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &base, painter, widget);

        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        const bool unread = index.data(AgentNotesView::UnreadRole).toBool();
        const QPalette &palette = option.palette;
        const QColor text = palette.color(selected ? QPalette::HighlightedText : QPalette::Text);
        QColor dim = text;
        dim.setAlphaF(selected ? 0.85 : 0.6);
        const QRect area = option.rect.adjusted(22, 8, -10, -8);
        if (unread) {
            const int side = 8;
            const QFontMetrics metrics(option.font);
            const QRectF dot(option.rect.left() + 8, area.top() + (metrics.height() - side) / 2.0, side, side);
            painter->setPen(Qt::NoPen);
            painter->setBrush(selected ? palette.color(QPalette::HighlightedText) : palette.color(QPalette::Highlight));
            painter->drawEllipse(dot);
        }
        if (index.data(AgentNotesView::WorkingRole).toBool()) {
            const int side = 8;
            const QFontMetrics metrics(option.font);
            const QFont boldFont = [&option] {
                QFont font = option.font;
                font.setWeight(QFont::Bold);
                return font;
            }();
            const int metaTop = area.top() + QFontMetrics(unread ? boldFont : option.font).height() + metrics.leading();
            const QRectF dot(option.rect.left() + 8, metaTop + (metrics.height() - side) / 2.0, side, side);
            QColor color = selected ? palette.color(QPalette::HighlightedText) : workingColor(palette);
            color.setAlphaF(widget ? widget->property("agentWorkingPulse").toReal() : 1.0);
            painter->setPen(Qt::NoPen);
            painter->setBrush(color);
            painter->drawEllipse(dot);
        }
        QFont titleFont = option.font;
        titleFont.setWeight(unread ? QFont::Bold : QFont::Normal);
        const QFontMetrics titleMetrics(titleFont);
        const QFontMetrics metrics(option.font);
        int y = area.top();
        painter->setFont(titleFont);
        painter->setPen(text);
        painter->drawText(QRect(area.left(), y, area.width(), titleMetrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                          titleMetrics.elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, area.width()));
        y += titleMetrics.height() + metrics.leading();
        painter->setFont(option.font);
        painter->setPen(dim);
        painter->drawText(QRect(area.left(), y, area.width(), metrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                          metrics.elidedText(index.data(AgentNotesView::MetaRole).toString(), Qt::ElideRight, area.width()));
        y += metrics.height() + metrics.leading();
        painter->drawText(QRect(area.left(), y, area.width(), metrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                          metrics.elidedText(index.data(AgentNotesView::PreviewRole).toString(), Qt::ElideRight, area.width()));
        painter->restore();
    }
};

// The warning look the bar over the reply field had: nobody will act on a reply, or answer a page.
QColor lineWarningText(const QPalette &palette)
{
    return palette.color(QPalette::Window).lightnessF() < 0.5 ? QColor(0xf2, 0xb8, 0xb5) : QColor(0xb3, 0x26, 0x1e);
}

// The line over a note: tinted with a warning, its text in the warning colour, dimmed, or as the window's.
void paintLine(QWidget *line, QLabel *text, const QPalette &base, bool warning, bool dimmed)
{
    const QColor warningText = lineWarningText(base);
    QPalette linePalette = base;
    if (warning) {
        QColor tint = warningText;
        tint.setAlphaF(base.color(QPalette::Window).lightnessF() < 0.5 ? 0.16 : 0.10);
        const QColor window = base.color(QPalette::Window);
        const qreal alpha = tint.alphaF();
        linePalette.setColor(QPalette::Window, QColor::fromRgbF(window.redF() * (1 - alpha) + tint.redF() * alpha, window.greenF() * (1 - alpha) + tint.greenF() * alpha,
                                                                 window.blueF() * (1 - alpha) + tint.blueF() * alpha));
    }
    line->setAutoFillBackground(warning);
    line->setPalette(linePalette);
    line->setProperty("warning", warning);
    QPalette textPalette = base;
    if (warning) textPalette.setColor(QPalette::WindowText, warningText);
    else if (dimmed) textPalette.setColor(QPalette::WindowText, secondaryText(base));
    text->setPalette(textPalette);
}

QLabel *wrappingLabel(const QString &objectName, QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setObjectName(objectName);
    label->setWordWrap(true);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    return label;
}

void setSecondary(QLabel *label)
{
    QPalette palette = label->palette();
    palette.setColor(QPalette::WindowText, secondaryText(label->palette()));
    label->setPalette(palette);
}
}

// ---------------------------------------------------------------- picture

AgentNoteImageView::AgentNoteImageView(QWidget *parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setContextMenuPolicy(Qt::DefaultContextMenu);
    updateSize();
}

void AgentNoteImageView::setSource(const QString &sha256, const QSize &expectedSize)
{
    m_sha256 = sha256;
    m_expectedSize = expectedSize;
    m_image = QImage();
    m_scaled = QPixmap();
    m_cachedPath.clear();
    m_status = i18n("Loading the picture…");
    m_loading = true;
    updateSize();
    update();
}

void AgentNoteImageView::setImage(const QImage &image)
{
    m_image = image;
    m_scaled = QPixmap();
    m_status.clear();
    m_loading = false;
    updateSize();
    update();
}

void AgentNoteImageView::setFailure(const QString &message)
{
    m_image = QImage();
    m_scaled = QPixmap();
    m_status = message;
    m_loading = false;
    updateSize();
    update();
}

void AgentNoteImageView::fitWidth(int available)
{
    available = qMax(120, available);
    if (available == m_available) return;
    m_available = available;
    m_scaled = QPixmap();
    updateSize();
}

void AgentNoteImageView::updateSize()
{
    const int width = qMin(m_available, MaxWidth);
    if (!m_image.isNull()) {
        setFixedSize(width, qMax(1, qRound(width * double(m_image.height()) / m_image.width())));
    } else if (m_loading && !m_expectedSize.isEmpty()) {
        // Room for the picture while it loads, so the replies below do not jump.
        setFixedSize(width, qMin(qRound(width * double(m_expectedSize.height()) / m_expectedSize.width()), 600));
    } else {
        setFixedSize(width, fontMetrics().height() * 3);
    }
}

void AgentNoteImageView::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    if (m_image.isNull()) {
        painter.setPen(secondaryText(palette()));
        QColor frame = palette().color(QPalette::WindowText);
        frame.setAlphaF(0.15);
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(rect().adjusted(0, 0, -1, -1));
        painter.setPen(secondaryText(palette()));
        painter.drawText(rect().adjusted(8, 8, -8, -8), Qt::AlignCenter | Qt::TextWordWrap, m_status);
        return;
    }
    const qreal ratio = devicePixelRatioF();
    const QSize target = (QSizeF(size()) * ratio).toSize();
    if (m_scaled.isNull() || m_scaled.size() != target) {
        m_scaled = QPixmap::fromImage(m_image.size() == target ? m_image : m_image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
        m_scaled.setDevicePixelRatio(ratio);
    }
    painter.drawPixmap(0, 0, m_scaled);
    if (m_drawing && !m_drawing->isEmpty() && m_drawing->imageWidth() == m_image.width() && m_drawing->imageHeight() == m_image.height()) {
        // The reply's highlights stay on the note after drawing in place (AgentNotesView::setDrawTool).
        painter.save();
        painter.setRenderHint(QPainter::Antialiasing);
        painter.scale(width() / qreal(m_image.width()), height() / qreal(m_image.height()));
        m_drawing->paint(&painter);
        painter.restore();
    }
    QColor frame = palette().color(QPalette::WindowText);
    frame.setAlphaF(0.12);
    painter.setPen(frame);
    painter.drawRect(rect().adjusted(0, 0, -1, -1));
}

void AgentNoteImageView::setDrawing(const AgentNotes::AnnotationDocument *drawing)
{
    m_drawing = drawing;
    update();
}

void AgentNoteImageView::setClickable(bool clickable)
{
    m_clickable = clickable;
    updateCursor(m_hoveredLink);
}

void AgentNoteImageView::setLinks(const QList<AgentNotes::NoteLink> &links)
{
    m_links = links;
    m_hoveredLink = -1;
    setMouseTracking(!links.isEmpty());
    updateCursor(-1);
}

int AgentNoteImageView::linkAt(const QPointF &position) const
{
    if (m_links.isEmpty() || width() <= 0 || height() <= 0) return -1;
    // The picture fills the widget at its own aspect ratio (fitWidth), so widget fractions are picture fractions.
    const QPointF at(position.x() / width(), position.y() / height());
    for (int index = 0; index < m_links.size(); ++index) {
        if (m_links.at(index).rect.contains(at)) return index;
    }
    return -1;
}

void AgentNoteImageView::updateCursor(int link)
{
    setCursor(link >= 0 || m_clickable ? Qt::PointingHandCursor : Qt::ArrowCursor);
}

void AgentNoteImageView::mouseMoveEvent(QMouseEvent *event)
{
    const int link = linkAt(event->position());
    if (link != m_hoveredLink) {
        m_hoveredLink = link;
        updateCursor(link);
        if (link >= 0) {
            const AgentNotes::NoteLink &target = m_links.at(link);
            // A Library PDF's place or a reading overlay (thoughts://open/document?…&overlay=…): here.
            const QString where = target.href.startsWith(QLatin1String("thoughts-pdf-link:")) || target.href.startsWith(QLatin1String("thoughts://"))
                ? i18n("Open in Thoughts") : target.href;
            QToolTip::showText(event->globalPosition().toPoint(), target.label.isEmpty() ? where : i18n("%1 — %2", target.label, where), this);
        } else {
            QToolTip::hideText();
        }
    }
    QWidget::mouseMoveEvent(event);
}

void AgentNoteImageView::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && rect().contains(event->position().toPoint())) {
        if (const int link = linkAt(event->position()); link >= 0) {
            Q_EMIT linkActivated(m_links.at(link).href);
            return;
        }
        if (m_clickable) {
            Q_EMIT clicked();
            return;
        }
    }
    QWidget::mouseReleaseEvent(event);
}

void AgentNoteImageView::contextMenuEvent(QContextMenuEvent *event)
{
    if (m_image.isNull()) return;
    QMenu menu(this);
    QAction *copy = menu.addAction(QIcon::fromTheme(QStringLiteral("edit-copy")), i18n("Copy Picture"));
    connect(copy, &QAction::triggered, this, [this] { QApplication::clipboard()->setImage(m_image); });
    if (!m_cachedPath.isEmpty() && QFileInfo::exists(m_cachedPath)) {
        QAction *open = menu.addAction(QIcon::fromTheme(QStringLiteral("document-open")), i18n("Open Picture"));
        connect(open, &QAction::triggered, this, [path = m_cachedPath] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
    }
    menu.exec(event->globalPos());
}

// ---------------------------------------------------------------- view

AgentNotesView::AgentNotesView(Layout layout, AgentNotes::Center *center, DocumentResolver resolveDocument, DocumentOpener openDocument, CardOpener openCard,
                               QWidget *parent, Qt::WindowFlags flags)
    : QWidget(parent, flags)
    , m_layout(layout)
    , m_center(center)
    , m_resolveDocument(std::move(resolveDocument))
    , m_openDocument(std::move(openDocument))
    , m_openCard(std::move(openCard))
{
    const bool sidebar = layout == Layout::Sidebar;
    setObjectName(sidebar ? QStringLiteral("agentNotesSidebar") : QStringLiteral("agentNotesView"));
    setWindowTitle(i18n("Agent Notes"));

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    // Status, Mark All as Read and Refresh: above the list (Sidebar), across the window (Split).
    auto *bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("agentNotesBar"));
    m_status = new QLabel(bar);
    m_status->setObjectName(QStringLiteral("agentNotesStatus"));
    m_status->setTextFormat(Qt::PlainText);
    setSecondary(m_status);
    const QString refreshTip = i18n("Ask the Thoughts server for new notes and replies (%1)", QKeySequence(QKeySequence::Refresh).toString(QKeySequence::NativeText));
    // Which notes: all, a project's or a document's.
    m_filterBox = new QComboBox(bar);
    m_filterBox->setObjectName(QStringLiteral("agentNotesFilter"));
    m_filterBox->setToolTip(i18n("Show the notes of one project or document"));
    m_filterBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_filterBox->setMinimumContentsLength(sidebar ? 10 : 24);
    if (sidebar) {
        // Two short rows, so the sidebar can stay narrow: "Agent Notes ⟳", then the status
        // with Mark All as Read.
        auto *markAllRead = new QToolButton(bar);
        markAllRead->setText(i18n("Mark All as Read"));
        markAllRead->setAutoRaise(true);
        m_markAllRead = markAllRead;
        auto *refresh = new QToolButton(bar);
        refresh->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh")));
        refresh->setText(i18n("Refresh"));
        refresh->setToolButtonStyle(Qt::ToolButtonIconOnly);
        refresh->setAutoRaise(true);
        m_refresh = refresh;
        auto *barLayout = new QVBoxLayout(bar);
        barLayout->setContentsMargins(10, 6, 6, 4);
        barLayout->setSpacing(0);
        auto *top = new QHBoxLayout;
        top->setSpacing(4);
        auto *heading = new QLabel(i18n("Agent Notes"), bar);
        heading->setObjectName(QStringLiteral("agentNotesHeading"));
        QFont headingFont = heading->font();
        headingFont.setWeight(QFont::Bold);
        heading->setFont(headingFont);
        top->addWidget(heading, 1);
        top->addWidget(m_refresh);
        barLayout->addLayout(top);
        auto *show = new QHBoxLayout;
        show->setSpacing(4);
        show->addWidget(new QLabel(i18n("Show:"), bar));
        show->addWidget(m_filterBox, 1);
        barLayout->addLayout(show);
        auto *second = new QHBoxLayout;
        second->setSpacing(4);
        m_status->setWordWrap(true);
        QFont small = m_status->font();
        small.setPointSizeF(small.pointSizeF() * 0.9);
        m_status->setFont(small);
        m_markAllRead->setFont(small);
        second->addWidget(m_status, 1);
        second->addWidget(m_markAllRead, 0, Qt::AlignTop);
        barLayout->addLayout(second);
        // A new note to an agent: words, and the reader's page on screen when there is one.
        auto *sendPage = new QToolButton(bar);
        sendPage->setText(i18n("New Note…"));
        sendPage->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        sendPage->setAutoRaise(true);
        m_sendPage = sendPage;
        barLayout->addWidget(m_sendPage, 0, Qt::AlignLeft);
    } else {
        m_markAllRead = new QPushButton(i18n("Mark All as Read"), bar);
        m_refresh = new QPushButton(QIcon::fromTheme(QStringLiteral("view-refresh")), i18n("Refresh"), bar);
        m_sendPage = new QPushButton(i18n("New Note…"), bar);
        auto *barLayout = new QHBoxLayout(bar);
        barLayout->setContentsMargins(12, 8, 12, 8);
        // The notes list beside the open note, hidden or shown as the reader's sidebar (⌘B).
        m_toggleList = new QAction(QIcon::fromTheme(QStringLiteral("sidebar-expand-left"), QIcon::fromTheme(QStringLiteral("view-sidetree"))), i18n("Show Sidebar"), this);
        m_toggleList->setObjectName(QStringLiteral("agentNotesToggleList"));
        m_toggleList->setCheckable(true);
        QList<QKeySequence> listShortcuts{QKeySequence(Qt::CTRL | Qt::Key_B)};
#ifdef Q_OS_MACOS
        listShortcuts.append(QKeySequence(Qt::META | Qt::Key_B));
#endif
        m_toggleList->setShortcuts(listShortcuts);
        // This window's own: a reader window open beside it keeps ⌘B for its sidebar.
        m_toggleList->setShortcutContext(Qt::WindowShortcut);
        addAction(m_toggleList);
        auto *toggleListButton = new QToolButton(bar);
        toggleListButton->setObjectName(QStringLiteral("agentNotesToggleListButton"));
        toggleListButton->setAutoRaise(true);
        toggleListButton->setDefaultAction(m_toggleList);
        barLayout->addWidget(toggleListButton);
        barLayout->addSpacing(4);
        barLayout->addWidget(new QLabel(i18n("Show:"), bar));
        barLayout->addWidget(m_filterBox);
        barLayout->addSpacing(8);
        barLayout->addWidget(m_status, 1);
        barLayout->addWidget(m_sendPage);
        barLayout->addWidget(m_markAllRead);
        barLayout->addWidget(m_refresh);
    }
    m_sendPage->setObjectName(QStringLiteral("agentNotesNewNote"));
    m_sendPage->setIcon(QIcon::fromTheme(QStringLiteral("document-new"), QIcon::fromTheme(QStringLiteral("document-send"))));
    m_sendPage->setToolTip(i18n("Write to an agent: your words, with the reader's page on screen when a PDF is open (drawn on or as it is)"));
    m_markAllRead->setObjectName(QStringLiteral("agentNotesMarkAllRead"));
    m_refresh->setObjectName(QStringLiteral("agentNotesRefresh"));
    m_refresh->setToolTip(refreshTip);

    m_list = new QListWidget;
    m_list->setObjectName(QStringLiteral("agentNotesList"));
    m_list->setItemDelegate(new NoteItemDelegate(m_list));
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setUniformItemSizes(true);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_placeholder = new QLabel;
    m_placeholder->setObjectName(QStringLiteral("agentNotesPlaceholder"));
    m_placeholder->setAlignment(Qt::AlignCenter);
    m_placeholder->setWordWrap(true);
    m_placeholder->setMargin(sidebar ? 16 : 32);
    setSecondary(m_placeholder);
    m_scroll = new QScrollArea;
    m_scroll->setObjectName(QStringLiteral("agentNoteScroll"));
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setWidget(createDetail(m_scroll));
    m_scroll->installEventFilter(this);
    // Who listens for a reply: over the note, so it stays in view while the note scrolls.
    QWidget *answerLine = createAnswerLine(this);

    if (sidebar) {
        // The list, or one note in its place: a sidebar is too narrow for both.
        m_pages = new QStackedWidget(this);
        m_pages->setObjectName(QStringLiteral("agentNotesPages"));
        m_listPage = new QWidget(m_pages);
        m_listPage->setObjectName(QStringLiteral("agentNotesListPage"));
        auto *listLayout = new QVBoxLayout(m_listPage);
        listLayout->setContentsMargins(0, 0, 0, 0);
        listLayout->setSpacing(0);
        bar->setParent(m_listPage);
        listLayout->addWidget(bar);
        m_listStack = new QStackedWidget(m_listPage);
        m_listStack->addWidget(m_list);
        m_listStack->addWidget(m_placeholder);
        listLayout->addWidget(m_listStack, 1);
        m_pages->addWidget(m_listPage);

        m_notePage = new QWidget(m_pages);
        m_notePage->setObjectName(QStringLiteral("agentNotePage"));
        auto *noteLayout = new QVBoxLayout(m_notePage);
        noteLayout->setContentsMargins(0, 0, 0, 0);
        noteLayout->setSpacing(0);
        auto *nav = new QHBoxLayout;
        nav->setContentsMargins(4, 4, 6, 2);
        auto *back = new QToolButton(m_notePage);
        back->setObjectName(QStringLiteral("agentNoteBack"));
        back->setIcon(QIcon::fromTheme(QStringLiteral("go-previous")));
        back->setText(i18n("All Notes"));
        back->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        back->setAutoRaise(true);
        back->setToolTip(i18n("Back to the list of agent notes"));
        auto *large = new QToolButton(m_notePage);
        large->setObjectName(QStringLiteral("agentNoteOpenLarge"));
        large->setIcon(QIcon::fromTheme(QStringLiteral("view-fullscreen"), QIcon::fromTheme(QStringLiteral("window-new"))));
        large->setText(i18n("Open Large"));
        large->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        large->setAutoRaise(true);
        large->setToolTip(i18n("Show this note in the Agent Notes window, its picture large"));
        nav->addWidget(back);
        nav->addStretch(1);
        nav->addWidget(large);
        noteLayout->addLayout(nav);
        answerLine->setParent(m_notePage);
        noteLayout->addWidget(answerLine);
        m_scroll->setParent(m_notePage);
        noteLayout->addWidget(m_scroll, 1);
        m_pages->addWidget(m_notePage);
        outer->addWidget(m_pages, 1);

        connect(back, &QToolButton::clicked, this, &AgentNotesView::showList);
        connect(large, &QToolButton::clicked, this, &AgentNotesView::openLarge);
        m_image->setClickable(true);
        m_image->setToolTip(i18n("Click to see the picture large"));
        connect(m_image, &AgentNoteImageView::clicked, this, &AgentNotesView::openLarge);
        // A click opens the note; so do a double click and Return (which on macOS a list
        // keeps for editing, see eventFilter).
        connect(m_list, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) { openInPlace(item->data(NoteIdRole).toString()); });
        connect(m_list, &QListWidget::itemActivated, this, [this](QListWidgetItem *item) { openInPlace(item->data(NoteIdRole).toString()); });
        m_list->installEventFilter(this);
    } else {
        outer->addWidget(bar);
        auto *splitter = new QSplitter(Qt::Horizontal, this);
        splitter->setObjectName(QStringLiteral("agentNotesSplitter"));
        splitter->setChildrenCollapsible(false);
        m_list->setMinimumWidth(260);
        m_detailStack = new QStackedWidget(splitter);
        m_notePane = new QWidget(m_detailStack);
        m_notePane->setObjectName(QStringLiteral("agentNotePane"));
        auto *paneLayout = new QVBoxLayout(m_notePane);
        paneLayout->setContentsMargins(0, 0, 0, 0);
        paneLayout->setSpacing(0);
        answerLine->setParent(m_notePane);
        paneLayout->addWidget(answerLine);
        m_scroll->setParent(m_notePane);
        paneLayout->addWidget(m_scroll, 1);
        // The reply under the note, always in view: no scrolling to the end to answer.
        m_replyDock = new QWidget(m_notePane);
        m_replyDock->setObjectName(QStringLiteral("agentNoteReplyDock"));
        auto *dockLayout = new QVBoxLayout(m_replyDock);
        dockLayout->setContentsMargins(24, 0, 24, 12);
        dockLayout->setSpacing(10);
        auto *rule = new QFrame(m_replyDock);
        rule->setFrameShape(QFrame::HLine);
        rule->setFrameShadow(QFrame::Plain);
        rule->setForegroundRole(QPalette::Mid);
        dockLayout->addWidget(rule);
        m_replyBox->setParent(m_replyDock);
        dockLayout->addWidget(m_replyBox);
        paneLayout->addWidget(m_replyDock);
        m_detailStack->addWidget(m_placeholder);
        m_detailStack->addWidget(m_notePane);
        splitter->addWidget(m_list);
        splitter->addWidget(m_detailStack);
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setSizes({360, 760});
        outer->addWidget(splitter, 1);
        connect(m_list, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *current) { currentChanged(current); });
        // Shown or hidden as last time.
        setListShown(QSettings().value(QStringLiteral("AgentNotes/ListShown"), true).toBool(), false);
        connect(m_toggleList, &QAction::toggled, this, [this](bool shown) { setListShown(shown, true); });
    }

    connect(m_refresh, &QAbstractButton::clicked, this, [this] {
        if (m_center) m_center->refresh();
    });
    connect(m_markAllRead, &QAbstractButton::clicked, this, [this] {
        if (m_center) m_center->markAllSeen();
    });
    connect(m_openDocumentButton, &QPushButton::clicked, this, [this] {
        if (m_openDocument && !m_shownDocumentPath.isEmpty()) m_openDocument(m_shownDocumentId, m_shownDocumentPath);
    });
    connect(m_openCardButton, &QPushButton::clicked, this, [this] {
        if (m_openCard && !m_shownCardId.isEmpty()) m_openCard(m_shownCardId);
    });
    connect(m_openConversationButton, &QPushButton::clicked, this, [this] {
        if (m_shownConversation.isValid()) QDesktopServices::openUrl(m_shownConversation);
    });
    connect(m_sendPage, &QAbstractButton::clicked, this, &AgentNotesView::sendPage);
    connect(m_filterBox, &QComboBox::activated, this, &AgentNotesView::filterChosen);
    connect(m_replyField, &QPlainTextEdit::textChanged, this, [this] {
        if (m_settingReply || !m_center || m_shownNoteId.isEmpty()) return;
        m_center->setDraftMessage(m_shownNoteId, m_replyField->toPlainText());
    });
    const auto showSources = [this] {
        const QString value = m_center ? m_center->replySources() : AgentNotes::ReplySources::defaultValue();
        const QSignalBlocker blocker(m_sourcesBox);
        m_sourcesBox->setCurrentIndex(std::max(0, m_sourcesBox->findData(value)));
        m_sourcesBox->setToolTip(i18n("What the agent may use to answer: %1", AgentNotes::ReplySources::description(value)));
    };
    showSources();
    connect(m_sourcesBox, &QComboBox::activated, this, [this](int index) {
        if (m_center) m_center->setReplySources(m_sourcesBox->itemData(index).toString());
    });
    connect(m_sendReply, &QPushButton::clicked, this, [this] {
        if (m_center && !m_shownNoteId.isEmpty() && m_sendReply->isEnabled()) m_center->sendReply(m_shownNoteId);
    });
    auto *sendShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Return), m_replyField, nullptr, nullptr, Qt::WidgetShortcut);
    connect(sendShortcut, &QShortcut::activated, m_sendReply, &QPushButton::click);
    connect(m_addPicture, &QToolButton::clicked, this, &AgentNotesView::choosePictures);
    connect(m_glassesPicture, &QToolButton::clicked, this, &AgentNotesView::takeGlassesPicture);
    // Pictures dropped on the note, on the reply or in its field; pasted into the field.
    m_detail->setAcceptDrops(true);
    m_replyBox->setAcceptDrops(true);
    m_detail->installEventFilter(this);
    m_replyBox->installEventFilter(this);
    m_replyField->installEventFilter(this);
    m_replyField->viewport()->installEventFilter(this);
    m_glasses = new Thoughts::GlassesCamera(this);
    m_glassesTimer = new QTimer(this);
    m_glassesTimer->setObjectName(QStringLiteral("agentNoteGlassesTimer"));
    m_glassesTimer->setInterval(GlassesRefreshMs);
    connect(m_glassesTimer, &QTimer::timeout, this, &AgentNotesView::refreshGlasses);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QListWidget::customContextMenuRequested, this, &AgentNotesView::showListMenu);
    m_confirmDelete = [this](const QString &title) {
        return QMessageBox::question(this, i18n("Delete Agent Note"),
                                     i18n("Delete “%1”? It goes for every device: the phone and the agents no longer list it.", title),
                                     QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel)
            == QMessageBox::Yes;
    };
    if (m_center) {
        connect(m_center, &AgentNotes::Center::draftChanged, this, [this](const QString &noteId) {
            if (noteId != m_shownNoteId) return;
            updateReplyBox();
            syncDrawing();
        });
        connect(m_center, &AgentNotes::Center::notesChanged, this, &AgentNotesView::rebuildList);
        connect(m_center, &AgentNotes::Center::listeningChanged, this, [this](const QString &noteId) {
            if (noteId == m_shownNoteId) updateAnswerLine();
        });
        connect(m_center, &AgentNotes::Center::answerOptionsChanged, this, &AgentNotesView::updateAnswerLine);
        // The Agent Notes window and the reader sidebar show the same choice.
        connect(m_center, &AgentNotes::Center::replySourcesChanged, this, showSources);
        m_listeningTimer = new QTimer(this);
        m_listeningTimer->setObjectName(QStringLiteral("agentNoteListeningTimer"));
        m_listeningTimer->setInterval(ListeningRefreshMs);
        // Only while Thoughts is in front: behind another application nobody looks at the line.
        // Another view showing the same note may have asked a moment ago: one question a minute.
        const auto refreshAnswer = [this] {
            const QString id = answerNoteId();
            if (m_center && m_center->isForeground() && readsNow() && !id.isEmpty()) m_center->checkListeningIfOlder(id, ListeningRefreshMs - 5000);
        };
        connect(m_listeningTimer, &QTimer::timeout, this, refreshAnswer);
        connect(m_center, &AgentNotes::Center::foregroundChanged, this, [refreshAnswer](bool foreground) {
            if (foreground) refreshAnswer();
        });
        m_workingTimer = new QTimer(this);
        m_workingTimer->setObjectName(QStringLiteral("agentNoteWorkingTimer"));
        m_workingTimer->setInterval(WorkingRefreshMs);
        const auto refreshWorking = [this] {
            if (!m_center || !m_center->isForeground() || !readsNow()) return;
            m_center->checkWorkingIfOlder(WorkingRefreshMs - 2000);
            // Who has the user's pages, while it may still change; the one shown first.
            const QString page = pageNoteId();
            if (!page.isEmpty()) {
                const auto delivery = m_center->pageDelivery(page);
                if (!delivery || delivery->state != AgentNotes::PageDelivery::State::Answered) m_center->checkHandling(page);
            }
            m_center->checkPagesIfOlder(WorkingRefreshMs - 2000);
        };
        connect(m_workingTimer, &QTimer::timeout, this, refreshWorking);
        connect(m_center, &AgentNotes::Center::foregroundChanged, this, [this, refreshWorking](bool foreground) {
            if (foreground) refreshWorking();
            updatePulse();
        });
        connect(m_center, &AgentNotes::Center::workingChanged, this, [this] {
            updateWorkingRows();
            updateAnswerLine();
        });
        connect(m_center, &AgentNotes::Center::deliveryChanged, this, [this](const QString &noteId) {
            updateWorkingRows();
            if (noteId == m_shownNoteId) updateAnswerLine();
        });
        m_pulseTimer = new QTimer(this);
        m_pulseTimer->setObjectName(QStringLiteral("agentNoteWorkingPulse"));
        m_pulseTimer->setInterval(100);
        connect(m_pulseTimer, &QTimer::timeout, this, [this] {
            m_pulsePhase = (m_pulsePhase + 1) % 12;
            m_list->setProperty("agentWorkingPulse", pulseOpacity());
            m_list->viewport()->update();
            if (m_answerMark && m_answerMark->property("mark").toString() == QLatin1String("working"))
                m_answerMark->setPixmap(workingDot(palette(), pulseOpacity(), devicePixelRatioF()));
        });
        connect(m_center, &AgentNotes::Center::seenChanged, this, [this] {
            updateUnreadMarks();
            updateStatus();
        });
        connect(m_center, &AgentNotes::Center::stateChanged, this, &AgentNotesView::updateStatus);
    }
    rebuildList();
    updateStatus();
}

QWidget *AgentNotesView::createDetail(QWidget *parent)
{
    const bool sidebar = m_layout == Layout::Sidebar;
    m_detail = new QWidget(parent);
    m_detail->setObjectName(QStringLiteral("agentNoteDetail"));
    auto *detailLayout = new QVBoxLayout(m_detail);
    if (sidebar) detailLayout->setContentsMargins(12, 6, 12, 16);
    else detailLayout->setContentsMargins(24, 18, 24, 24);
    detailLayout->setSpacing(sidebar ? 8 : 10);

    m_title = wrappingLabel(QStringLiteral("agentNoteTitle"), m_detail);
    QFont titleFont = m_title->font();
    titleFont.setPointSizeF(titleFont.pointSizeF() * (sidebar ? 1.15 : 1.35));
    titleFont.setWeight(QFont::Bold);
    m_title->setFont(titleFont);
    m_meta = wrappingLabel(QStringLiteral("agentNoteMeta"), m_detail);
    setSecondary(m_meta);

    // Side by side in the window; one under the other in a sidebar.
    auto *links = new QBoxLayout(sidebar ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    links->setSpacing(sidebar ? 4 : 8);
    m_openDocumentButton = new QPushButton(QIcon::fromTheme(QStringLiteral("application-pdf")), QString(), m_detail);
    m_openDocumentButton->setObjectName(QStringLiteral("agentNoteOpenDocument"));
    m_openCardButton = new QPushButton(QIcon::fromTheme(QStringLiteral("view-task")), i18n("Show Card"), m_detail);
    m_openCardButton->setObjectName(QStringLiteral("agentNoteOpenCard"));
    m_openConversationButton = new QPushButton(QIcon::fromTheme(QStringLiteral("internet-services")), i18n("Open Conversation"), m_detail);
    m_openConversationButton->setObjectName(QStringLiteral("agentNoteOpenConversation"));
    const Qt::Alignment linkAlignment = sidebar ? Qt::AlignLeft : Qt::Alignment();
    links->addWidget(m_openDocumentButton, 0, linkAlignment);
    links->addWidget(m_openCardButton, 0, linkAlignment);
    links->addWidget(m_openConversationButton, 0, linkAlignment);
    if (!sidebar) links->addStretch(1);

    m_question = wrappingLabel(QStringLiteral("agentNoteQuestion"), m_detail);
    QFont questionFont = m_question->font();
    questionFont.setItalic(true);
    m_question->setFont(questionFont);
    setSecondary(m_question);
    m_message = wrappingLabel(QStringLiteral("agentNoteMessage"), m_detail);
    if (!sidebar) {
        QFont messageFont = m_message->font();
        messageFont.setPointSizeF(messageFont.pointSizeF() * 1.1);
        m_message->setFont(messageFont);
    }
    m_image = new AgentNoteImageView(m_detail);
    m_image->setObjectName(QStringLiteral("agentNoteImage"));
    connect(m_image, &AgentNoteImageView::linkActivated, this, &AgentNotesView::openLink);

    // Reply, as on the phone: a comment, a drawing on the picture, or both.
    m_replyBox = new QWidget(m_detail);
    m_replyBox->setObjectName(QStringLiteral("agentNoteReplyBox"));
    auto *replyLayout = new QVBoxLayout(m_replyBox);
    replyLayout->setContentsMargins(0, 0, 0, 0);
    replyLayout->setSpacing(6);
    m_replyField = new QPlainTextEdit(m_replyBox);
    m_replyField->setObjectName(QStringLiteral("agentNoteReplyField"));
    m_replyField->setPlaceholderText(i18n("Reply to the agent…"));
    m_replyField->setTabChangesFocus(true);
    m_replyField->setFixedHeight(m_replyField->fontMetrics().lineSpacing() * (sidebar ? 4 : 3) + 14);
    replyLayout->addWidget(m_replyField);
    auto *replyButtons = new QBoxLayout(sidebar ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    replyButtons->setSpacing(6);
    m_replyStatus = new QLabel(m_replyBox);
    m_replyStatus->setObjectName(QStringLiteral("agentNoteReplyStatus"));
    m_replyStatus->setWordWrap(true);
    setSecondary(m_replyStatus);
    m_sendReply = new QPushButton(QIcon::fromTheme(QStringLiteral("document-send")), i18n("Send Reply"), m_replyBox);
    m_sendReply->setObjectName(QStringLiteral("agentNoteSend"));
    m_sendReply->setToolTip(i18n("Send the comment, the drawing and the pictures to the agent (%1)", QKeySequence(Qt::CTRL | Qt::Key_Return).toString(QKeySequence::NativeText)));
    // Pictures with the reply, as the phone's +: dropped on the note or the reply, pasted, chosen,
    // or taken with the glasses when they answer on the network (10 Dec 2026).
    m_addPicture = new QToolButton(m_replyBox);
    m_addPicture->setObjectName(QStringLiteral("agentNoteAddPicture"));
    m_addPicture->setIcon(QIcon::fromTheme(QStringLiteral("insert-image")));
    m_addPicture->setText(i18nc("@action:button add a picture to the reply", "Picture…"));
    m_addPicture->setToolTip(i18n("Add a picture to your reply. You can also drop pictures here or paste one (%1).",
                                  QKeySequence(QKeySequence::Paste).toString(QKeySequence::NativeText)));
    m_addPicture->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_addPicture->setAutoRaise(true);
    m_glassesPicture = new QToolButton(m_replyBox);
    m_glassesPicture->setObjectName(QStringLiteral("agentNoteGlassesPicture"));
    m_glassesPicture->setIcon(QIcon::fromTheme(QStringLiteral("camera-photo")));
    m_glassesPicture->setText(i18nc("@action:button take a picture with the glasses", "Glasses"));
    m_glassesPicture->setToolTip(i18n("Take a picture with your glasses and add it to your reply"));
    m_glassesPicture->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_glassesPicture->setAutoRaise(true);
    m_glassesPicture->hide();
    m_photoStrip = new QWidget(m_replyBox);
    m_photoStrip->setObjectName(QStringLiteral("agentNotePhotoStrip"));
    m_photoStripLayout = new QHBoxLayout(m_photoStrip);
    m_photoStripLayout->setContentsMargins(0, 0, 0, 0);
    m_photoStripLayout->setSpacing(8);
    m_photoStripLayout->addStretch(1);
    m_photoStrip->hide();
    replyLayout->addWidget(m_photoStrip);
    // What the answering agent may use: kept for every reply until changed.
    m_sourcesBox = new QComboBox(m_replyBox);
    m_sourcesBox->setObjectName(QStringLiteral("agentNoteReplySources"));
    // In the reader's narrow sidebar the box shrinks with it (its texts are cut, the list shows them whole).
    m_sourcesBox->setSizeAdjustPolicy(sidebar ? QComboBox::AdjustToMinimumContentsLengthWithIcon : QComboBox::AdjustToContents);
    if (sidebar) {
        m_sourcesBox->setMinimumContentsLength(4);
        m_sourcesBox->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }
    for (const QString &value : AgentNotes::ReplySources::all()) {
        m_sourcesBox->addItem(AgentNotes::ReplySources::label(value), value);
        m_sourcesBox->setItemData(m_sourcesBox->count() - 1, AgentNotes::ReplySources::description(value), Qt::ToolTipRole);
    }
    m_sourcesBox->setAccessibleName(i18n("What the agent may use to answer"));
    m_sourcesLabel = new QLabel(i18nc("what the agent may use to answer a reply", "Sources:"), m_replyBox);
    m_sourcesLabel->setBuddy(m_sourcesBox);
    // In the choice's place when the reply continues the conversation that sent the note: that
    // chat has the note and its sources open already, so there is nothing to choose.
    m_continuesConversation = new QLabel(m_replyBox);
    m_continuesConversation->setObjectName(QStringLiteral("agentNoteReplyContinues"));
    m_continuesConversation->setWordWrap(true);
    m_continuesConversation->setToolTip(i18n("The agent conversation that sent this note answers your reply, with what it already has open."));
    setSecondary(m_continuesConversation);
    m_continuesConversation->hide();
    if (sidebar) {
        auto *pictureRow = new QHBoxLayout;
        pictureRow->addWidget(m_addPicture);
        pictureRow->addWidget(m_glassesPicture);
        pictureRow->addStretch(1);
        replyButtons->addLayout(pictureRow);
        auto *sourcesRow = new QHBoxLayout;
        sourcesRow->addWidget(m_sourcesLabel);
        sourcesRow->addWidget(m_sourcesBox, 1);
        replyButtons->addLayout(sourcesRow);
        replyButtons->addWidget(m_continuesConversation);
        auto *row = new QHBoxLayout;
        row->addStretch(1);
        row->addWidget(m_sendReply);
        replyButtons->addLayout(row);
        replyButtons->addWidget(m_replyStatus);
    } else {
        replyButtons->addWidget(m_addPicture);
        replyButtons->addWidget(m_glassesPicture);
        replyButtons->addWidget(m_replyStatus, 1);
        replyButtons->addWidget(m_sourcesLabel);
        replyButtons->addWidget(m_sourcesBox);
        replyButtons->addWidget(m_continuesConversation);
        replyButtons->addWidget(m_sendReply);
    }
    replyLayout->addLayout(replyButtons);

    m_repliesHeader = new QLabel(m_detail);
    m_repliesHeader->setObjectName(QStringLiteral("agentNoteRepliesHeader"));
    QFont headerFont = m_repliesHeader->font();
    headerFont.setWeight(QFont::Bold);
    headerFont.setPointSizeF(headerFont.pointSizeF() * (sidebar ? 1.0 : 1.15));
    m_repliesHeader->setFont(headerFont);
    m_replies = new QWidget(m_detail);
    m_replies->setObjectName(QStringLiteral("agentNoteReplies"));
    m_repliesLayout = new QVBoxLayout(m_replies);
    m_repliesLayout->setContentsMargins(0, 0, 0, 0);
    m_repliesLayout->setSpacing(10);

    // The drawing tools are with the reply, always in view under the note: drawing happens on the
    // note itself, where the reader is (25 Nov 2026: "Draw on the Picture…" opened a window, and
    // the tools at the top of the note were out of sight at its end).
    m_drawTools = new QWidget(m_replyBox);
    m_drawTools->setObjectName(QStringLiteral("agentNoteDrawTools"));
    // One row; in the reader's narrow sidebar the drawing tools, then Undo, Redo and Clear under them.
    auto *toolRows = new QVBoxLayout(m_drawTools);
    toolRows->setContentsMargins(0, 0, 0, 0);
    toolRows->setSpacing(2);
    auto *tools = new QHBoxLayout;
    tools->setSpacing(4);
    toolRows->addLayout(tools);
    auto *editTools = tools;
    if (sidebar) {
        editTools = new QHBoxLayout;
        editTools->setSpacing(4);
        toolRows->addLayout(editTools);
    }
    const auto tool = [this, tools, editTools](QToolButton *&button, const QString &name, const QString &icon, const QString &text, const QString &tip, int which) {
        button = new QToolButton(m_drawTools);
        button->setObjectName(name);
        button->setIcon(QIcon::fromTheme(icon));
        button->setText(text);
        button->setToolTip(tip);
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setAutoRaise(true);
        if (which >= 0) {
            button->setCheckable(true);
            // A second click on the chosen tool goes back to reading the note.
            connect(button, &QToolButton::clicked, this, [this, which](bool checked) { setDrawTool(checked ? which : int(AgentNoteCanvas::Tool::None)); });
        }
        (which >= 0 ? tools : editTools)->addWidget(button);
    };
    tool(m_highlightTool, QStringLiteral("agentNoteInlineHighlight"), QStringLiteral("draw-highlight"), i18n("Highlight"),
         i18n("Highlight on the note; it goes with your reply"), int(AgentNoteCanvas::Tool::Highlighter));
    tool(m_penTool, QStringLiteral("agentNoteInlinePen"), QStringLiteral("draw-freehand"), i18n("Pen"), i18n("Draw on the note; it goes with your reply"),
         int(AgentNoteCanvas::Tool::Pen));
    tool(m_eraseTool, QStringLiteral("agentNoteInlineErase"), QStringLiteral("draw-eraser"), i18n("Erase"), i18n("Remove marks you made"),
         int(AgentNoteCanvas::Tool::Eraser));
    tool(m_numberTool, QStringLiteral("agentNoteInlineNumber"), QStringLiteral("format-list-ordered"), i18n("Number"),
         i18n("Put the next number on the note, to refer to it in your reply"), int(AgentNoteCanvas::Tool::Number));
    tool(m_undoTool, QStringLiteral("agentNoteInlineUndo"), QStringLiteral("edit-undo"), i18n("Undo"), i18n("Undo the last mark"), -1);
    tool(m_redoTool, QStringLiteral("agentNoteInlineRedo"), QStringLiteral("edit-redo"), i18n("Redo"), i18n("Redo the mark undone"), -1);
    tool(m_clearTool, QStringLiteral("agentNoteInlineClear"), QStringLiteral("edit-clear"), i18n("Clear"), i18n("Remove every mark (Undo brings them back)"), -1);
    const auto edit = [this](void (AgentNotes::AnnotationDocument::*change)(), bool (AgentNotes::AnnotationDocument::*possible)() const) {
        auto draft = m_center ? m_center->existingDraft(m_shownNoteId) : nullptr;
        if (!draft || !(draft->drawing.*possible)()) return;
        (draft->drawing.*change)();
        if (m_canvas) m_canvas->update();
        m_center->draftDrawingChanged(m_shownNoteId);
    };
    connect(m_undoTool, &QToolButton::clicked, this, [edit] { edit(&AgentNotes::AnnotationDocument::undo, &AgentNotes::AnnotationDocument::canUndo); });
    connect(m_redoTool, &QToolButton::clicked, this, [edit] { edit(&AgentNotes::AnnotationDocument::redo, &AgentNotes::AnnotationDocument::canRedo); });
    connect(m_clearTool, &QToolButton::clicked, this, [this] {
        auto draft = m_center ? m_center->existingDraft(m_shownNoteId) : nullptr;
        if (!draft || draft->drawing.isEmpty()) return;
        draft->drawing.clear();
        if (m_canvas) m_canvas->update();
        m_center->draftDrawingChanged(m_shownNoteId);
    });
    tools->addStretch(1);
    if (editTools != tools) editTools->addStretch(1);
    m_canvas = new AgentNoteCanvas(m_detail);
    m_canvas->setObjectName(QStringLiteral("agentNoteCanvas"));
    m_canvas->hide();
    connect(m_canvas, &AgentNoteCanvas::documentChanged, this, [this] {
        if (m_center && !m_shownNoteId.isEmpty()) m_center->draftDrawingChanged(m_shownNoteId);
    });

    detailLayout->addWidget(m_title);
    detailLayout->addWidget(m_meta);
    detailLayout->addLayout(links);
    replyLayout->insertWidget(0, m_drawTools);
    detailLayout->addWidget(m_question);
    detailLayout->addWidget(m_message);
    detailLayout->addSpacing(4);
    detailLayout->addWidget(m_image);
    detailLayout->addWidget(m_canvas);
    detailLayout->addSpacing(4);
    // The Split layout keeps the reply under the note, always in view (see the constructor).
    if (sidebar) detailLayout->addWidget(m_replyBox);
    detailLayout->addSpacing(sidebar ? 8 : 12);
    detailLayout->addWidget(m_repliesHeader);
    detailLayout->addWidget(m_replies);
    detailLayout->addStretch(1);
    return m_detail;
}

QWidget *AgentNotesView::createAnswerLine(QWidget *parent)
{
    const bool sidebar = m_layout == Layout::Sidebar;
    m_answerLine = new QWidget(parent);
    m_answerLine->setObjectName(QStringLiteral("agentNoteAnswerLine"));
    auto *outer = new QVBoxLayout(m_answerLine);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    auto *row = new QHBoxLayout;
    if (sidebar) row->setContentsMargins(12, 5, 8, 5);
    else row->setContentsMargins(24, 7, 20, 7);
    row->setSpacing(8);
    m_answerMark = new QLabel(m_answerLine);
    m_answerMark->setObjectName(QStringLiteral("agentNoteAnswerMark"));
    m_answerMark->setFixedSize(16, 16);
    m_answerText = wrappingLabel(QStringLiteral("agentNoteAnswerText"), m_answerLine);
    m_answerText->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    auto *change = new QToolButton(m_answerLine);
    change->setObjectName(QStringLiteral("agentNoteAnswerChange"));
    change->setText(i18nc("@action:button choose who answers a reply", "Change"));
    change->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_answerChange = change;
    m_answerShow = new QToolButton(m_answerLine);
    m_answerShow->setObjectName(QStringLiteral("agentNotePageAnswer"));
    m_answerShow->setText(i18nc("@action:button show the note that answered a page", "Show Answer"));
    m_answerShow->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_answerShow->setToolTip(i18n("Show the note the agent sent back"));
    m_answerShow->hide();
    row->addWidget(m_answerMark, 0, Qt::AlignVCenter);
    row->addWidget(m_answerText, 1);
    row->addWidget(m_answerShow, 0, Qt::AlignVCenter);
    row->addWidget(m_answerChange, 0, Qt::AlignVCenter);
    outer->addLayout(row);
    // After a choice the server did not save: what happened, for a while.
    m_answerFailure = wrappingLabel(QStringLiteral("agentNoteAnswerFailure"), m_answerLine);
    m_answerFailure->setContentsMargins(sidebar ? 12 + 16 + 8 : 24 + 16 + 8, 0, 8, 6);
    m_answerFailure->hide();
    outer->addWidget(m_answerFailure);
    auto *rule = new QFrame(m_answerLine);
    rule->setObjectName(QStringLiteral("agentNoteAnswerRule"));
    rule->setFrameShape(QFrame::HLine);
    rule->setFrameShadow(QFrame::Plain);
    {
        QPalette palette = rule->palette();
        QColor line = palette.color(QPalette::WindowText);
        line.setAlphaF(0.12);
        palette.setColor(QPalette::WindowText, line);
        rule->setPalette(palette);
    }
    outer->addWidget(rule);
    m_answerFailureTimer = new QTimer(this);
    m_answerFailureTimer->setSingleShot(true);
    m_answerFailureTimer->setInterval(AnswerFailureShownMs);
    connect(m_answerFailureTimer, &QTimer::timeout, this, [this] {
        m_answerFailureNoteId.clear();
        updateAnswerLine();
    });
    connect(m_answerChange, &QToolButton::clicked, this, &AgentNotesView::showAnswerMenu);
    connect(m_answerShow, &QToolButton::clicked, this, &AgentNotesView::showPageAnswer);
    m_answerLine->hide();
    return m_answerLine;
}

AgentNotesView::~AgentNotesView()
{
    if (m_center) m_center->setWatching(this, false);
}

QString AgentNotesView::currentNoteId() const
{
    QListWidgetItem *item = m_list->currentItem();
    return item ? item->data(NoteIdRole).toString() : QString();
}

QString AgentNotesView::shownNoteId() const
{
    // Split: the note selected, or a mark note shown with nothing selected.
    if (m_layout == Layout::Split) return m_unlistedShown ? m_shownNoteId : currentNoteId();
    return m_pages->currentWidget() == m_notePage ? m_shownNoteId : QString();
}

void AgentNotesView::selectNote(const QString &noteId)
{
    m_requestedNoteId = noteId;
    rebuildList();
}

void AgentNotesView::showList()
{
    if (m_layout != Layout::Sidebar) return;
    m_requestedNoteId.clear();
    m_pages->setCurrentWidget(m_listPage);
    m_list->setFocus(Qt::OtherFocusReason);
}

void AgentNotesView::openLarge()
{
    const QString id = shownNoteId();
    if (m_openLarge && !id.isEmpty()) m_openLarge(id);
}

bool AgentNotesView::readsNow() const
{
    return isVisible() && !window()->isMinimized();
}

void AgentNotesView::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (m_center) m_center->setWatching(this, true);
    // What is on screen now counts as read.
    const QString shown = shownNoteId();
    if (!shown.isEmpty() && m_center) m_center->noteShown(shown);
    // Back on screen: who listens may have changed meanwhile.
    const QString answered = answerNoteId();
    if (!answered.isEmpty() && m_center) m_center->checkListeningIfOlder(answered, ListeningRefreshMs - 5000);
    // Which sessions are at work: asked now and every few seconds while on screen.
    if (m_workingTimer) {
        m_workingTimer->start();
        if (m_center->isForeground()) {
            m_center->checkWorkingIfOlder(WorkingRefreshMs - 2000);
            m_center->checkPagesIfOlder(WorkingRefreshMs - 2000);
        }
    }
    // Whether the glasses answer: asked now and every 20 s while on screen.
    if (m_glassesTimer) {
        m_glassesTimer->start();
        refreshGlasses();
    }
    updatePulse();
    QTimer::singleShot(0, this, &AgentNotesView::fitImages);
}

void AgentNotesView::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (m_center && !isVisible()) m_center->setWatching(this, false);
    if (!isVisible()) {
        if (m_workingTimer) m_workingTimer->stop();
        if (m_glassesTimer) m_glassesTimer->stop();
        updatePulse();
    }
}

bool AgentNotesView::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_scroll && event->type() == QEvent::Resize) fitImages();
    const bool dropTarget = watched == m_detail || watched == m_replyBox || (m_replyField && watched == m_replyField->viewport());
    if (dropTarget && !m_shownNoteId.isEmpty() && !m_replyBox->isHidden()) {
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
            auto *drag = static_cast<QDropEvent *>(event);
            if (holdsPictures(drag->mimeData())) {
                drag->acceptProposedAction();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto *drop = static_cast<QDropEvent *>(event);
            if (holdsPictures(drop->mimeData())) {
                drop->acceptProposedAction();
                addPictures(drop->mimeData());
                return true;
            }
        }
    }
    if (watched == m_replyField && event->type() == QEvent::KeyPress && static_cast<QKeyEvent *>(event)->matches(QKeySequence::Paste)) {
        const QMimeData *clipboard = QGuiApplication::clipboard()->mimeData();
        if (!m_replyField->isReadOnly() && clipboard && holdsPictures(clipboard)) {
            // Picture files copied in the Finder or Explorer (their names come as text too), or a
            // picture alone or with its address; a copied passage of a web page is pasted as text.
            const QList<QUrl> urls = clipboard->urls();
            const bool files = std::any_of(urls.cbegin(), urls.cend(), [](const QUrl &url) { return url.isLocalFile() && !QImageReader::imageFormat(url.toLocalFile()).isEmpty(); });
            const QString text = clipboard->text().trimmed();
            const bool address = !text.contains(QRegularExpression(QStringLiteral("\\s"))) && (text.startsWith(QLatin1String("http://")) || text.startsWith(QLatin1String("https://")));
            if (files || !clipboard->hasText() || address) return addPictures(clipboard);
        }
    }
    if (watched == m_list && event->type() == QEvent::KeyPress && m_layout == Layout::Sidebar) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if ((key == Qt::Key_Return || key == Qt::Key_Enter) && !currentNoteId().isEmpty()) {
            openInPlace(currentNoteId());
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void AgentNotesView::fitImages()
{
    // Measured without the scroll bar, always: a picture that makes the bar appear must not
    // then shrink and make it go away again.
    const QMargins margins = m_detail->layout()->contentsMargins();
    QScrollBar *scrollBar = m_scroll->verticalScrollBar();
    const int bar = qMax(m_scroll->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scrollBar), scrollBar->sizeHint().width());
    const int available = m_scroll->width() - 2 * m_scroll->frameWidth() - bar - margins.left() - margins.right();
    m_image->fitWidth(available);
    if (m_canvas) m_canvas->fitWidth(qMin(available, AgentNoteImageView::MaxWidth));
    for (AgentNoteImageView *view : m_replies->findChildren<AgentNoteImageView *>()) view->fitWidth(available);
}

void AgentNotesView::updateStatus()
{
    if (!m_center) return;
    QString text;
    const int unread = m_center->unreadCount();
    if (m_center->isRefreshing() && !m_center->hasListed()) {
        text = i18n("Loading agent notes…");
    } else if (!m_center->lastError().isEmpty()) {
        text = m_center->lastError();
    } else if (m_center->lastUpdated().isValid()) {
        const QString updated = i18n("Updated %1", AgentNotes::relativeTime(m_center->lastUpdated(), QDateTime::currentDateTimeUtc()));
        text = unread > 0 ? i18np("%2 · 1 unread", "%2 · %1 unread", unread, updated) : updated;
    }
    m_status->setText(text);
    m_status->setVisible(!text.isEmpty() || m_layout == Layout::Split);
    m_markAllRead->setEnabled(unread > 0);
    // A sidebar's title names its choice in the reader's Sidebar menu.
    if (m_layout == Layout::Sidebar) {
        setWindowTitle(unread > 0 ? i18np("Agent Notes (1 unread)", "Agent Notes (%1 unread)", unread) : i18n("Agent Notes"));
    }
    // An empty list says so where the note goes, unless a note no list holds is shown there.
    if (m_list->count() == 0 && !m_unlistedShown) {
        if (!m_center->hasListed()) {
            showPlaceholder(m_center->lastError().isEmpty() ? i18n("Loading agent notes…") : m_center->lastError());
        } else if (!m_filter.isEmpty()) {
            showPlaceholder(i18n("No agent notes for %1 yet.", m_filter.label));
        } else {
            showPlaceholder(i18n("No agent notes yet.\nWhen an agent sends a note to your phone, it appears here too."));
        }
    }
}

void AgentNotesView::showPlaceholder(const QString &text)
{
    m_placeholder->setText(text);
    if (m_layout == Layout::Split) {
        m_detailStack->setCurrentWidget(m_placeholder);
    } else {
        m_listStack->setCurrentWidget(m_placeholder);
        m_pages->setCurrentWidget(m_listPage);
    }
    m_shownNoteId.clear();
}

void AgentNotesView::rebuildList()
{
    if (!m_center) return;
    const bool sidebar = m_layout == Layout::Sidebar;
    const QString keep = !m_requestedNoteId.isEmpty() ? m_requestedNoteId : m_unlistedShown ? m_shownNoteId : currentNoteId();
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QList<Note> notes = m_center->notes();
    {
        const QSignalBlocker blocker(m_list);
        m_list->clear();
        for (const Note &note : notes) {
            if (!m_filter.matches(note)) continue;
            auto *item = new QListWidgetItem(note.title.isEmpty() ? i18n("(untitled note)") : note.title, m_list);
            item->setData(NoteIdRole, note.id);
            item->setData(UnreadRole, m_center->isUnread(note));
            item->setData(MetaRole, rowMeta(note, now));
            item->setData(PreviewRole, firstLine(!note.message.isEmpty() ? note.message : note.reviewQuestion));
            item->setData(ConversationRole, note.isPhonePage() ? QString() : note.conversationId());
            item->setToolTip(note.title);
        }
    }
    updateWorkingRows();
    rebuildFilterMenu();
    if (sidebar && m_list->count() > 0) m_listStack->setCurrentWidget(m_list);
    QListWidgetItem *select = nullptr;
    for (int row = 0; row < m_list->count(); ++row) {
        if (m_list->item(row)->data(NoteIdRole).toString() == keep) {
            select = m_list->item(row);
            break;
        }
    }
    const bool requested = select && !m_requestedNoteId.isEmpty();
    if (select || keep.isEmpty() || m_center->hasListed()) m_requestedNoteId.clear();
    if (sidebar) {
        // The list keeps its place; a note opens only when asked for.
        if (select) {
            const QSignalBlocker blocker(m_list);
            m_list->setCurrentItem(select);
            m_list->scrollToItem(select);
        }
        if (requested) {
            openInPlace(select->data(NoteIdRole).toString());
        } else if (m_pages->currentWidget() == m_notePage) {
            // The note shown, brought up to date; gone from the server, back to the list.
            const auto shown = m_center->note(m_shownNoteId);
            if (shown) showDetail(*shown, true);
            else showList();
        }
        updateStatus();
        return;
    }
    // A note no list holds (a mark note, which the Center fetched by its id): shown by itself, the
    // list beside it with nothing selected, until the user picks a note there.
    if (const auto unlisted = select || keep.isEmpty() ? std::nullopt : m_center->note(keep); unlisted && unlisted->isUnlisted()) {
        m_requestedNoteId.clear();
        {
            const QSignalBlocker blocker(m_list);
            m_list->setCurrentItem(nullptr);
            m_list->clearSelection();
        }
        const bool sameNote = m_unlistedShown && unlisted->id == m_shownNoteId;
        m_unlistedShown = true;
        showDetail(*unlisted, sameNote);
        markSeenSoon(*unlisted);
        updateStatus();
        return;
    }
    m_unlistedShown = false;
    if (!select && m_list->count() > 0) select = m_list->item(0);
    if (select) {
        const QSignalBlocker blocker(m_list);
        m_list->setCurrentItem(select);
        m_list->scrollToItem(select);
    }
    currentChanged(select);
    updateStatus();
}

void AgentNotesView::updateUnreadMarks()
{
    if (!m_center) return;
    for (int row = 0; row < m_list->count(); ++row) {
        QListWidgetItem *item = m_list->item(row);
        if (const auto note = m_center->note(item->data(NoteIdRole).toString())) item->setData(UnreadRole, m_center->isUnread(*note));
    }
}

void AgentNotesView::currentChanged(QListWidgetItem *current)
{
    if (!current || !m_center) {
        if (m_list->count() == 0) updateStatus();
        return;
    }
    // A note picked in the list takes the place of a mark note shown by itself.
    m_unlistedShown = false;
    const auto note = m_center->note(current->data(NoteIdRole).toString());
    if (!note) return;
    showDetail(*note, note->id == m_shownNoteId);
    markSeenSoon(*note);
}

void AgentNotesView::openInPlace(const QString &noteId)
{
    if (!m_center || m_layout != Layout::Sidebar) return;
    const auto note = m_center->note(noteId);
    if (!note) return;
    const bool sameNote = note->id == m_shownNoteId && m_pages->currentWidget() == m_notePage;
    m_pages->setCurrentWidget(m_notePage);
    showDetail(*note, sameNote);
    markSeenSoon(*note);
}

void AgentNotesView::openLink(const QString &href)
{
    if (m_openLink) {
        m_openLink(href);
        return;
    }
    // Without the Shell (tests): a web page in the browser.
    const QUrl url(href);
    if (url.scheme() == QLatin1String("https") || url.scheme() == QLatin1String("http")) QDesktopServices::openUrl(url);
}

void AgentNotesView::markSeenSoon(const Note &note)
{
    // Unread here, or not opened anywhere yet: the server hears "opened" (Center::noteShown).
    if (!readsNow() || (!m_center->isUnread(note) && (note.openedAt.isValid() || note.isPhonePage()))) return;
    // Marking it seen updates every view of the notes: let this change finish first.
    QTimer::singleShot(0, this, [this, id = note.id] {
        if (m_center && shownNoteId() == id && readsNow()) m_center->noteShown(id);
    });
}

void AgentNotesView::showDetail(const Note &note, bool sameNote)
{
    if (m_layout == Layout::Split) m_detailStack->setCurrentWidget(m_notePane);
    // Another note: what was said about the last one's picture is not about this one.
    if (m_shownNoteId != note.id && !(m_glasses && m_glasses->busy())) m_glassesStatus.clear();
    m_shownNoteId = note.id;
    refreshGlasses();
    const QDateTime now = QDateTime::currentDateTimeUtc();
    m_title->setText(note.title);
    QStringList meta{AgentNotes::relativeTime(note.createdAt, now), note.senderLabel()};
    if (!note.isPhonePage()) {
        // Opened on the phone or on this Mac (the server keeps the first time, not where).
        meta.append(note.openedAt.isValid() ? i18n("Opened %1", AgentNotes::relativeTime(note.openedAt, now)) : i18n("Not opened yet"));
    }
    m_meta->setText(meta.join(QStringLiteral(" · ")));

    m_shownDocumentId = note.documentId;
    m_shownDocumentPath.clear();
    const bool hasDocument = !note.documentId.isEmpty() || !note.documentFilename.isEmpty();
    m_openDocumentButton->setVisible(hasDocument);
    if (hasDocument) {
        const DocumentLink link = m_resolveDocument ? m_resolveDocument(note.documentId, note.documentFilename) : DocumentLink{};
        m_shownDocumentPath = link.path;
        QString title = !link.title.isEmpty() ? link.title : note.documentFilename;
        // A button wider than the sidebar would widen the note past it.
        const int limit = m_layout == Layout::Sidebar ? 26 : 60;
        if (title.size() > limit) title = title.left(limit - 1) + QChar(0x2026);
        m_openDocumentButton->setText(title.isEmpty() ? i18n("Open Document") : i18n("Open “%1”", title));
        m_openDocumentButton->setEnabled(!link.path.isEmpty());
        m_openDocumentButton->setToolTip(link.path.isEmpty() ? i18n("The document of this note is not in this computer's Library.") : link.path);
    }
    m_shownCardId = note.reviewCardId;
    m_openCardButton->setVisible(!note.reviewCardId.isEmpty());
    m_openCardButton->setToolTip(note.reviewQuestion.isEmpty() ? i18n("Show the review card in the Library") : note.reviewQuestion);
    m_shownConversation = note.conversationUrl();
    m_openConversationButton->setVisible(m_shownConversation.isValid());
    m_openConversationButton->setToolTip(m_shownConversation.toString());
    m_question->setText(note.reviewQuestion.isEmpty() ? QString() : i18n("Card: %1", note.reviewQuestion));
    m_question->setVisible(!note.reviewQuestion.isEmpty());
    m_message->setText(note.message);
    m_message->setVisible(!note.message.isEmpty());

    // A picture that failed to load is asked for again when the note is shown again.
    m_image->setLinks(note.links);
    // A page of words alone (New Note with no document open): its message is all of it.
    m_image->setVisible(note.hasPicture());
    if (note.hasPicture() && (!sameNote || m_image->sha256() != note.imageSha256 || m_image->failed())) {
        m_image->setSource(note.imageSha256, QSize(note.imageWidth, note.imageHeight));
        loadImage(m_image, note.imageUrl, note.imageSha256, note.mediaType);
    }
    rebuildReplies(note);
    // The user's own pages are answered by the agent with a note of its own; agent notes get a reply box.
    m_replyBox->setVisible(!note.isPhonePage());
    if (m_replyDock) m_replyDock->setVisible(!note.isPhonePage());
    m_drawTools->setVisible(!note.isPhonePage() && note.hasPicture());
    if (!sameNote) setDrawTool(int(AgentNoteCanvas::Tool::None));
    syncDrawing();
    if (m_center && !note.isPhonePage()) {
        // Who listens for a reply: asked when the note is shown, then every minute while it is
        // (a view out of sight asks when it comes back, see showEvent).
        if (!sameNote && readsNow()) m_center->checkListening(note.id);
        if (m_listeningTimer && !m_listeningTimer->isActive()) m_listeningTimer->start();
    } else if (m_listeningTimer) {
        m_listeningTimer->stop();
    }
    if (m_center && note.isPhonePage() && !sameNote && readsNow()) {
        // Who has the page: asked when it is shown, then with the sessions at work (refreshWorking).
        const auto delivery = m_center->pageDelivery(note.id);
        if (!delivery || delivery->state != AgentNotes::PageDelivery::State::Answered) m_center->checkHandling(note.id);
    }
    updateAnswerLine();
    if (!sameNote) {
        const auto draft = m_center ? m_center->existingDraft(note.id) : nullptr;
        m_settingReply = true;
        m_replyField->setPlainText(draft ? draft->message : QString());
        m_settingReply = false;
    }
    updateReplyBox();
    fitImages();
    if (!sameNote) m_scroll->verticalScrollBar()->setValue(0);
}

QString AgentNotesView::rowMeta(const Note &note, const QDateTime &now) const
{
    QStringList meta{AgentNotes::relativeTime(note.createdAt, now)};
    const auto delivery = note.isPhonePage() && m_center ? m_center->pageDelivery(note.id) : std::nullopt;
    meta.append(delivery ? delivery->listText() : note.senderLabel());
    if (!note.replies.isEmpty()) meta.append(i18np("1 reply", "%1 replies", note.replies.size()));
    else if (!note.isPhonePage()) meta.append(i18n("not answered yet"));
    return meta.join(QStringLiteral(" · "));
}

void AgentNotesView::updateWorkingRows()
{
    if (!m_center) return;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    // One dot per session: on its newest note (the list runs newest first), or on a page it works on.
    QSet<QString> marked;
    for (int row = 0; row < m_list->count(); ++row) {
        QListWidgetItem *item = m_list->item(row);
        const QString id = item->data(NoteIdRole).toString();
        if (const auto note = m_center->note(id); note && note->isPhonePage()) {
            const auto delivery = m_center->pageDelivery(id);
            const QString atWork = delivery && delivery->state == AgentNotes::PageDelivery::State::Working ? delivery->conversationId : QString();
            if (item->data(ConversationRole).toString() != atWork) item->setData(ConversationRole, atWork);
            const QString meta = rowMeta(*note, now);
            if (item->data(MetaRole).toString() != meta) item->setData(MetaRole, meta);
        }
        const QString conversation = item->data(ConversationRole).toString();
        const bool working = !conversation.isEmpty() && !marked.contains(conversation) && m_center->isWorking(conversation);
        if (working) marked.insert(conversation);
        if (item->data(WorkingRole).toBool() != working) item->setData(WorkingRole, working);
    }
    updatePulse();
}

void AgentNotesView::updatePulse()
{
    if (!m_pulseTimer) return;
    bool any = m_answerLine && m_answerLine->isVisibleTo(this) && m_answerMark->property("mark").toString() == QLatin1String("working");
    for (int row = 0; !any && row < m_list->count(); ++row) any = m_list->item(row)->data(WorkingRole).toBool();
    if (any && readsNow() && m_center && m_center->isForeground()) {
        if (!m_pulseTimer->isActive()) m_pulseTimer->start();
    } else {
        m_pulseTimer->stop();
        m_pulsePhase = 0;
    }
    m_list->setProperty("agentWorkingPulse", pulseOpacity());
}

qreal AgentNotesView::pulseOpacity() const
{
    return 0.35 + 0.65 * (0.5 + 0.5 * std::cos(m_pulsePhase * 2.0 * 3.14159265358979323846 / 12.0));
}

QString AgentNotesView::answerNoteId() const
{
    const QString id = shownNoteId();
    if (id.isEmpty() || !m_center) return {};
    const auto note = m_center->note(id);
    return note && !note->isPhonePage() ? id : QString();
}

QString AgentNotesView::pageNoteId() const
{
    const QString id = shownNoteId();
    if (id.isEmpty() || !m_center) return {};
    const auto note = m_center->note(id);
    return note && note->isPhonePage() ? id : QString();
}

void AgentNotesView::showPageAnswer()
{
    if (!m_pageAnswerId.isEmpty()) selectNote(m_pageAnswerId);
}

void AgentNotesView::setListShown(bool shown, bool remember)
{
    if (!m_toggleList) return;
    {
        const QSignalBlocker blocker(m_toggleList);
        m_toggleList->setChecked(shown);
    }
    const QString key = QKeySequence(Qt::CTRL | Qt::Key_B).toString(QKeySequence::NativeText);
    m_toggleList->setText(shown ? i18n("Hide Sidebar") : i18n("Show Sidebar"));
    m_toggleList->setToolTip(shown ? i18n("Hide Sidebar (%1)", key) : i18n("Show Sidebar (%1)", key));
    // The list keeps the note chosen while it is hidden; focus in it moves to the note.
    if (!shown && m_list->hasFocus()) m_scroll->setFocus();
    m_list->setVisible(shown);
    if (remember) QSettings().setValue(QStringLiteral("AgentNotes/ListShown"), shown);
}

bool AgentNotesView::listShown() const
{
    return !m_toggleList || m_toggleList->isChecked();
}

void AgentNotesView::updateSourcesChoice()
{
    const QString id = answerNoteId();
    const auto note = id.isEmpty() ? std::nullopt : m_center->note(id);
    const auto continued = note ? AgentNotes::continuedConversation(*note, m_center->answer(id)) : std::nullopt;
    m_sourcesLabel->setVisible(!continued);
    m_sourcesBox->setVisible(!continued);
    m_continuesConversation->setVisible(continued.has_value());
    if (continued) m_continuesConversation->setText(continued->text());
}

void AgentNotesView::updateAnswerLine()
{
    if (m_sourcesBox) updateSourcesChoice();
    if (!m_answerLine) return;
    // A page the user sent: who has it and where its answer stands.
    if (const QString page = pageNoteId(); !page.isEmpty()) {
        const auto delivery = m_center->pageDelivery(page);
        if (delivery) {
            updatePageLine(*delivery);
            return;
        }
    }
    m_answerShow->hide();
    m_pageAnswerId.clear();
    const QString id = answerNoteId();
    const auto shownNote = id.isEmpty() ? std::nullopt : m_center->note(id);
    const bool working = shownNote && m_center->isWorking(AgentNotes::answeringConversation(*shownNote, m_center->answer(id)));
    const auto line = id.isEmpty() ? std::nullopt : AgentNotes::answerLine(m_center->answer(id), m_center->canChangeAnswerer(), m_center->serverReachable(), working);
    m_answerLine->setVisible(line.has_value());
    if (!line) {
        m_answerMark->setProperty("mark", QString());
        updatePulse();
        return;
    }
    const QPalette base = palette();
    const QColor warningText = lineWarningText(base);
    paintLine(m_answerLine, m_answerText, base, line->warning, line->muted || line->mark == AgentNotes::AnswerLine::Mark::Waiting);
    m_answerText->setText(line->text);
    const auto note = m_center->note(id);
    if (line->mark == AgentNotes::AnswerLine::Mark::Nobody) {
        m_answerText->setToolTip(note && note->conversationUrl().isValid()
                                     ? i18n("A reply is kept with the note, but no agent acts on it until one listens. Open Conversation continues the conversation that sent it.")
                                     : i18n("A reply is kept with the note, but no agent acts on it until one listens."));
    } else if (line->mark == AgentNotes::AnswerLine::Mark::Waiting) {
        m_answerText->setToolTip(i18n("You chose this agent to answer your reply. While it does not listen, the Thoughts reply agent answers after 10 minutes."));
    } else if (line->mark == AgentNotes::AnswerLine::Mark::Working) {
        m_answerText->setToolTip(i18n("This session is running a task right now, perhaps on your reply. Its machine reports it every 30 seconds or so; the dot goes when the task is done."));
    } else if (line->mark == AgentNotes::AnswerLine::Mark::Woken) {
        m_answerText->setToolTip(i18n("A reply waker wakes this session with your reply, or gives it your reply when its current task is done."));
    } else if (line->mark == AgentNotes::AnswerLine::Mark::Offline) {
        m_answerText->setToolTip(i18n("The session that should answer is on a machine that is offline. It answers when the machine is back; if it stays offline, the study session answers instead."));
    } else {
        m_answerText->setToolTip(i18n("Your reply goes to this agent now."));
    }

    using Mark = AgentNotes::AnswerLine::Mark;
    QIcon icon;
    if (line->mark == Mark::Listening || line->mark == Mark::Woken) {
        icon = QIcon::fromTheme(QStringLiteral("checkmark"), style()->standardIcon(QStyle::SP_DialogApplyButton));
    } else if (line->mark == Mark::Offline) {
        icon = QIcon::fromTheme(QStringLiteral("chronometer"), style()->standardIcon(QStyle::SP_MessageBoxInformation));
    } else {
        icon = QIcon::fromTheme(QStringLiteral("dialog-warning"), style()->standardIcon(QStyle::SP_MessageBoxWarning));
    }
    m_answerMark->setPixmap(line->mark == Mark::Working ? workingDot(palette(), pulseOpacity(), devicePixelRatioF()) : icon.pixmap(QSize(16, 16), devicePixelRatioF()));
    QString mark;
    QString markName;
    switch (line->mark) {
    case Mark::Listening:
        mark = QStringLiteral("listening");
        markName = i18nc("@info the state of the agent that answers", "Listening");
        break;
    case Mark::Working:
        mark = QStringLiteral("working");
        markName = i18nc("@info the state of the agent that answers", "Working");
        break;
    case Mark::Woken:
        mark = QStringLiteral("woken");
        markName = i18nc("@info the state of the agent that answers", "Will be woken");
        break;
    case Mark::Offline:
        mark = QStringLiteral("offline");
        markName = i18nc("@info the state of the agent that answers", "Offline");
        break;
    case Mark::Waiting:
        mark = QStringLiteral("waiting");
        markName = i18nc("@info the state of the agent that answers", "Not listening");
        break;
    case Mark::Nobody:
        mark = QStringLiteral("nobody");
        markName = i18nc("@info the state of the agent that answers", "Not listening");
        break;
    }
    m_answerMark->setProperty("mark", mark);
    m_answerMark->setAccessibleName(markName);
    m_answerMark->setToolTip(markName);
    updatePulse();

    const bool choosing = m_center->isChoosingAnswerer(id);
    m_answerChange->setVisible(line->changeOffered);
    m_answerChange->setEnabled(line->changeEnabled && !choosing);
    m_answerChange->setToolTip(choosing                ? i18n("Sending your choice to the server…")
                                   : line->changeEnabled ? i18n("Choose which agent answers your reply")
                                                         : i18n("Change (needs the server)"));

    const bool failed = !m_answerFailureNoteId.isEmpty() && m_answerFailureNoteId == id;
    if (failed) {
        QPalette failurePalette = base;
        failurePalette.setColor(QPalette::WindowText, warningText);
        m_answerFailure->setPalette(failurePalette);
    }
    m_answerFailure->setVisible(failed);
}

void AgentNotesView::updatePageLine(const AgentNotes::PageDelivery &delivery)
{
    using State = AgentNotes::PageDelivery::State;
    m_answerLine->setVisible(true);
    paintLine(m_answerLine, m_answerText, palette(), delivery.warning, delivery.muted);
    m_answerText->setText(delivery.text());
    QString tip;
    QString mark;
    QString markName;
    QIcon icon;
    const QIcon done = QIcon::fromTheme(QStringLiteral("checkmark"), style()->standardIcon(QStyle::SP_DialogApplyButton));
    const QIcon later = QIcon::fromTheme(QStringLiteral("chronometer"), style()->standardIcon(QStyle::SP_MessageBoxInformation));
    const QIcon warning = QIcon::fromTheme(QStringLiteral("dialog-warning"), style()->standardIcon(QStyle::SP_MessageBoxWarning));
    switch (delivery.state) {
    case State::Answered:
        mark = QStringLiteral("answered");
        markName = i18nc("@info where the answer to a page stands", "Answered");
        tip = i18n("The agent sent a note after your page. Show Answer opens it.");
        icon = done;
        break;
    case State::Working:
        mark = QStringLiteral("working");
        markName = i18nc("@info the state of the agent that answers", "Working");
        tip = i18n("This session is running a task right now, perhaps on your page. Its machine reports it every 30 seconds or so; the dot goes when the task is done.");
        break;
    case State::Woken:
        mark = QStringLiteral("woken");
        markName = i18nc("@info the state of the agent that answers", "Will be woken");
        tip = i18n("A reply waker wakes this session with your page, or gives it your page when its current task is done.");
        icon = done;
        break;
    case State::NewSession:
        mark = QStringLiteral("starting");
        markName = i18nc("@info where the answer to a page stands", "Session starting");
        tip = i18n("A new session starts for your page and answers it.");
        icon = later;
        break;
    case State::Offline:
        mark = QStringLiteral("offline");
        markName = i18nc("@info the state of the agent that answers", "Offline");
        tip = i18n("The session that should answer is on a machine that is offline. It answers when the machine is back; if it stays offline, the study session answers instead.");
        icon = later;
        break;
    case State::Listening:
        mark = QStringLiteral("listening");
        markName = i18nc("@info the state of the agent that answers", "Listening");
        tip = i18n("This agent waits for pages and answers yours by itself.");
        icon = done;
        break;
    case State::Chat:
        mark = QStringLiteral("chat");
        markName = i18nc("@info where the answer to a page stands", "Waits for its chat");
        tip = i18n("This agent is a chat in claude.ai or ChatGPT that reaches Thoughts through the connector. No reply waker can start it: it reads your page only when you open that chat and ask it to.");
        icon = warning;
        break;
    case State::ServerAgent:
        mark = QStringLiteral("server");
        markName = i18nc("@info where the answer to a page stands", "On the server");
        tip = i18n("A session the Thoughts server runs takes your page and answers it.");
        icon = done;
        break;
    case State::NoAnswer:
        mark = QStringLiteral("no-note");
        markName = i18nc("@info where the answer to a page stands", "No note yet");
        tip = i18n("The session took your page and is not at work now, but no note came back. It may have answered in its own chat or with a proposal.");
        icon = QIcon::fromTheme(QStringLiteral("dialog-information"), style()->standardIcon(QStyle::SP_MessageBoxInformation));
        break;
    case State::Nobody:
        mark = QStringLiteral("nobody");
        markName = i18nc("@info the state of the agent that answers", "Not listening");
        tip = i18n("No agent took your page and none listens for it.");
        icon = warning;
        break;
    }
    m_answerText->setToolTip(tip);
    m_answerMark->setPixmap(delivery.state == State::Working ? workingDot(palette(), pulseOpacity(), devicePixelRatioF()) : icon.pixmap(QSize(16, 16), devicePixelRatioF()));
    m_answerMark->setProperty("mark", mark);
    m_answerMark->setAccessibleName(markName);
    m_answerMark->setToolTip(markName);
    m_pageAnswerId = delivery.answerNoteId;
    // Only an answer this computer has can be shown.
    m_answerShow->setVisible(!m_pageAnswerId.isEmpty() && m_center->note(m_pageAnswerId).has_value());
    m_answerChange->hide();
    m_answerFailure->hide();
    updatePulse();
}

QMenu *AgentNotesView::createAnswerMenu()
{
    const QString id = answerNoteId();
    const auto answer = id.isEmpty() ? std::nullopt : m_center->answer(id);
    if (!answer) return nullptr;
    auto *menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("agentNoteAnswerMenu"));
    QAction *heading = menu->addAction(i18n("Who answers your reply"));
    heading->setEnabled(false);
    menu->addSeparator();
    auto *group = new QActionGroup(menu);
    group->setExclusive(true);
    QFont detailFont = menu->font();
    detailFont.setPointSizeF(detailFont.pointSizeF() * 0.85);
    for (const AgentNotes::AnswerChoice &choice : AgentNotes::answerChoices(*answer)) {
        QAction *action = menu->addAction(choice.title);
        action->setObjectName(choice.agent ? QStringLiteral("agentNoteAnswerChoice") : QStringLiteral("agentNoteAnswerAutomatic"));
        action->setCheckable(true);
        action->setChecked(choice.checked);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, id, choice] {
            if (!choice.checked) chooseAnswerer(id, choice.agent);
        });
        if (!choice.detail.isEmpty()) {
            // The line under Automatic: who answers when nobody was chosen.
            action->setToolTip(choice.detail);
            QAction *detail = menu->addAction(choice.detail);
            detail->setObjectName(QStringLiteral("agentNoteAnswerDetail"));
            detail->setEnabled(false);
            detail->setFont(detailFont);
        }
    }
    return menu;
}

void AgentNotesView::showAnswerMenu()
{
    QMenu *menu = createAnswerMenu();
    if (!menu) return;
    const QPointer<QMenu> guard(menu);
    menu->exec(m_answerChange->mapToGlobal(QPoint(0, m_answerChange->height())));
    if (guard) guard->deleteLater();
}

void AgentNotesView::chooseAnswerer(const QString &noteId, const std::optional<AgentNotes::Agent> &agent)
{
    if (!m_center || noteId.isEmpty()) return;
    if (m_answerFailureNoteId == noteId) {
        m_answerFailureNoteId.clear();
        m_answerFailureTimer->stop();
    }
    const QPointer<AgentNotesView> guard(this);
    m_center->chooseAnswerer(noteId, agent, [guard, noteId](bool ok, const QString &error) {
        if (guard && !ok) guard->showAnswerFailure(noteId, error);
    });
    updateAnswerLine();
}

void AgentNotesView::showAnswerFailure(const QString &noteId, const QString &text)
{
    m_answerFailureNoteId = noteId;
    m_answerFailure->setText(text);
    m_answerFailureTimer->start();
    updateAnswerLine();
}

void AgentNotesView::setDrawTool(int which)
{
    const auto tool = AgentNoteCanvas::Tool(which);
    const QImage image = m_image->image();
    const bool drawing = m_center && !m_shownNoteId.isEmpty() && tool != AgentNoteCanvas::Tool::None && !image.isNull();
    for (const auto &[button, value] : {std::pair {m_highlightTool, AgentNoteCanvas::Tool::Highlighter}, std::pair {m_penTool, AgentNoteCanvas::Tool::Pen},
                                        std::pair {m_eraseTool, AgentNoteCanvas::Tool::Eraser}, std::pair {m_numberTool, AgentNoteCanvas::Tool::Number}}) {
        const QSignalBlocker blocker(button);
        button->setChecked(drawing && value == tool);
    }
    if (drawing) {
        auto draft = m_center->draft(m_shownNoteId);
        // The drawing is in the picture's pixels, as in Draw on the Picture…; one of another size starts again.
        if (draft->drawing.isNull() || draft->drawing.imageWidth() != image.width() || draft->drawing.imageHeight() != image.height()) {
            draft->drawing = AgentNotes::AnnotationDocument(image.width(), image.height());
        }
        m_drawnDraft = draft;
        m_canvas->setImage(image);
        m_canvas->setDocument(&draft->drawing);
        m_canvas->setTool(tool);
        m_canvas->fitWidth(m_image->width());
        m_image->hide();
        m_canvas->show();
    } else {
        m_canvas->setDocument(nullptr);
        m_canvas->hide();
        // A note of words alone has no picture to show again.
        const auto shown = m_center && !m_shownNoteId.isEmpty() ? m_center->note(m_shownNoteId) : std::nullopt;
        m_image->setVisible(!shown || shown->hasPicture());
    }
    syncDrawing();
}

void AgentNotesView::syncDrawing()
{
    auto draft = m_center && !m_shownNoteId.isEmpty() ? m_center->existingDraft(m_shownNoteId) : nullptr;
    const bool drawingNow = m_canvas && m_canvas->isVisible();
    // A sent reply has no draft any more: its marks leave the note.
    if (!draft && drawingNow) setDrawTool(int(AgentNoteCanvas::Tool::None));
    m_drawnDraft = draft;
    m_image->setDrawing(draft && !draft->drawing.isNull() ? &draft->drawing : nullptr);
    if (m_undoTool) m_undoTool->setEnabled(draft && draft->drawing.canUndo() && !draft->sending);
    if (m_redoTool) m_redoTool->setEnabled(draft && draft->drawing.canRedo() && !draft->sending);
    if (m_clearTool) m_clearTool->setEnabled(draft && !draft->drawing.isEmpty() && !draft->sending);
    if (m_canvas && drawingNow) m_canvas->update();
}

void AgentNotesView::updateReplyBox()
{
    if (!m_center || m_shownNoteId.isEmpty()) return;
    const auto draft = m_center->existingDraft(m_shownNoteId);
    const QString message = draft ? draft->message : QString();
    // The other view (the window or a sidebar) may have changed it; no draft: it was sent.
    if (m_replyField->toPlainText() != message && (!draft || !m_replyField->hasFocus())) {
        m_settingReply = true;
        m_replyField->setPlainText(message);
        m_settingReply = false;
    }
    const bool drawn = draft && !draft->drawing.isNull() && !draft->drawing.isEmpty();
    const bool sending = draft && draft->sending;
    QString status;
    if (sending) status = i18n("Sending…");
    else if (draft && !draft->error.isEmpty()) status = i18n("Not sent: %1", draft->error);
    else if (!m_glassesStatus.isEmpty()) status = m_glassesStatus;
    else if (drawn) status = i18np("With your drawing (1 mark).", "With your drawing (%1 marks).", int(draft->drawing.strokes().size() + draft->drawing.markers().size()));
    // The last reply went out: who a reply waker wakes for it ("Sent ✓ · … will be woken").
    else if (!draft) status = m_center->sentStatus(m_shownNoteId);
    m_replyStatus->setText(status);
    m_replyStatus->setVisible(!status.isEmpty());
    m_replyField->setReadOnly(sending);
    const bool pictured = draft && !draft->photos.isEmpty();
    m_sendReply->setEnabled(!sending && (drawn || pictured || !message.trimmed().isEmpty()));
    m_addPicture->setEnabled(!sending);
    m_glassesPicture->setEnabled(!sending && !(m_glasses && m_glasses->busy()));
    rebuildPhotoStrip();
}

void AgentNotesView::rebuildPhotoStrip()
{
    const auto draft = m_center && !m_shownNoteId.isEmpty() ? m_center->existingDraft(m_shownNoteId) : nullptr;
    const QList<AgentNotes::ReplyPhoto> photos = draft ? draft->photos : QList<AgentNotes::ReplyPhoto>();
    // Unchanged pictures keep their widgets (a typed letter changes the draft too).
    QStringList keys;
    for (const AgentNotes::ReplyPhoto &photo : photos) keys.append(QString::fromLatin1(QCryptographicHash::hash(photo.bytes, QCryptographicHash::Sha1).toHex()));
    const bool sending = draft && draft->sending;
    if (m_photoStrip->property("photoKeys").toStringList() == keys && m_photoStrip->property("photoSending").toBool() == sending) return;
    m_photoStrip->setProperty("photoKeys", keys);
    m_photoStrip->setProperty("photoSending", sending);
    while (m_photoStripLayout->count() > 1) {
        QLayoutItem *item = m_photoStripLayout->takeAt(0);
        if (item->widget()) item->widget()->deleteLater();
        delete item;
    }
    const int height = m_layout == Layout::Sidebar ? 56 : 72;
    for (int index = 0; index < photos.size(); ++index) {
        const AgentNotes::ReplyPhoto &photo = photos.at(index);
        auto *box = new QWidget(m_photoStrip);
        box->setObjectName(QStringLiteral("agentNoteReplyPicture"));
        auto *row = new QHBoxLayout(box);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(0);
        auto *thumbnail = new QLabel(box);
        const qreal ratio = devicePixelRatioF();
        QPixmap pixmap = QPixmap::fromImage(photo.thumbnail.scaledToHeight(qMin(photo.thumbnail.height(), int(height * ratio)), Qt::SmoothTransformation));
        pixmap.setDevicePixelRatio(ratio);
        thumbnail->setPixmap(pixmap);
        thumbnail->setToolTip(photo.capture.isEmpty() ? i18n("Picture, %1 × %2", photo.size.width(), photo.size.height())
                                                      : i18n("Picture from the glasses (%1), %2 × %3", photo.capture, photo.size.width(), photo.size.height()));
        row->addWidget(thumbnail, 0, Qt::AlignTop);
        auto *remove = new QToolButton(box);
        remove->setObjectName(QStringLiteral("agentNoteRemovePicture"));
        remove->setIcon(QIcon::fromTheme(QStringLiteral("edit-delete-remove"), QIcon::fromTheme(QStringLiteral("edit-delete"))));
        // Without an icon theme the cross is its text.
        remove->setText(QStringLiteral("✕"));
        remove->setAccessibleName(i18n("Remove picture"));
        remove->setToolTip(i18n("Remove this picture from the reply"));
        remove->setAutoRaise(true);
        remove->setEnabled(!sending);
        connect(remove, &QToolButton::clicked, this, [this, index] {
            if (m_center && !m_shownNoteId.isEmpty()) m_center->removeDraftPhoto(m_shownNoteId, index);
        });
        row->addWidget(remove, 0, Qt::AlignTop);
        m_photoStripLayout->insertWidget(index, box);
    }
    m_photoStrip->setVisible(!photos.isEmpty());
}

bool AgentNotesView::holdsPictures(const QMimeData *mime)
{
    if (!mime) return false;
    if (mime->hasImage()) return true;
    const QList<QUrl> urls = mime->urls();
    return std::any_of(urls.cbegin(), urls.cend(), [](const QUrl &url) { return url.isLocalFile() && !QImageReader::imageFormat(url.toLocalFile()).isEmpty(); });
}

bool AgentNotesView::addPictures(const QMimeData *mime)
{
    if (!mime || !m_center || m_shownNoteId.isEmpty()) return false;
    bool any = false;
    for (const QUrl &url : mime->urls()) {
        if (!url.isLocalFile() || QImageReader::imageFormat(url.toLocalFile()).isEmpty()) continue;
        QFile file(url.toLocalFile());
        // A picture larger than this could not be made small enough to send.
        if (file.size() > 200 * 1024 * 1024 || !file.open(QIODevice::ReadOnly)) {
            m_glassesStatus = i18n("Not added: %1 cannot be read.", QFileInfo(file).fileName());
            updateReplyBox();
            any = true;
            continue;
        }
        addPictureBytes(file.readAll(), QString());
        any = true;
    }
    if (!any && mime->hasImage()) {
        QString error;
        const auto photo = AgentNotes::ReplyPhoto::fromImage(qvariant_cast<QImage>(mime->imageData()), &error);
        m_glassesStatus = photo && m_center->addDraftPhoto(m_shownNoteId, *photo, &error) ? QString() : i18n("Not added: %1", error);
        updateReplyBox();
        any = true;
    }
    return any;
}

void AgentNotesView::addPictureBytes(const QByteArray &bytes, const QString &capture)
{
    if (!m_center || m_shownNoteId.isEmpty()) return;
    QString error;
    const auto photo = AgentNotes::ReplyPhoto::fromBytes(bytes, capture, &error);
    m_glassesStatus = photo && m_center->addDraftPhoto(m_shownNoteId, *photo, &error) ? QString() : i18n("Not added: %1", error);
    updateReplyBox();
}

void AgentNotesView::choosePictures()
{
    if (!m_center || m_shownNoteId.isEmpty()) return;
    QStringList patterns;
    for (const QByteArray &format : QImageReader::supportedImageFormats()) patterns.append(QStringLiteral("*.") + QString::fromLatin1(format));
    const QString noteId = m_shownNoteId;
    const QStringList files = QFileDialog::getOpenFileNames(this, i18n("Add Pictures to the Reply"), QStandardPaths::writableLocation(QStandardPaths::PicturesLocation),
                                                            i18n("Pictures (%1)", patterns.join(QLatin1Char(' '))));
    if (files.isEmpty() || noteId != m_shownNoteId) return;
    QMimeData chosen;
    QList<QUrl> urls;
    for (const QString &file : files) urls.append(QUrl::fromLocalFile(file));
    chosen.setUrls(urls);
    addPictures(&chosen);
}

void AgentNotesView::takeGlassesPicture()
{
    if (!m_center || m_shownNoteId.isEmpty() || !m_glasses || m_glasses->busy()) return;
    const QString noteId = m_shownNoteId;
    m_glassesStatus = i18n("Taking a picture with the glasses…");
    updateReplyBox();
    QPointer<AgentNotesView> guard(this);
    m_glasses->takePhoto([guard, noteId](const Thoughts::GlassesCamera::Photo &photo, Thoughts::GlassesCamera::Problem problem, const QString &detail) {
        if (!guard) return;
        DeveloperLog::record(QStringLiteral("agent_notes.reply.glasses_picture"),
                             {{QStringLiteral("ok"), problem == Thoughts::GlassesCamera::Problem::None}, {QStringLiteral("detail"), detail}, {QStringLiteral("bytes"), photo.jpeg.size()}});
        guard->m_glassesStatus.clear();
        if (problem != Thoughts::GlassesCamera::Problem::None) {
            guard->m_glassesStatus = i18n("No picture: %1", Thoughts::GlassesCamera::problemText(problem));
            if (problem == Thoughts::GlassesCamera::Problem::NotConnected) {
                guard->m_glassesReachable = false;
                guard->m_glassesPicture->hide();
            }
            guard->updateReplyBox();
            return;
        }
        // The note shown may have changed meanwhile: the picture goes with the reply it was taken for.
        QString error;
        const auto added = AgentNotes::ReplyPhoto::fromBytes(photo.jpeg, photo.capture, &error);
        if (!added || !guard->m_center->addDraftPhoto(noteId, *added, &error)) guard->m_glassesStatus = i18n("Not added: %1", error);
        guard->updateReplyBox();
    });
}

void AgentNotesView::refreshGlasses()
{
    if (!m_glasses || !m_glassesPicture) return;
    const QString address = Thoughts::GlassesCamera::address();
    if (address.isEmpty() || !Thoughts::GlassesCamera::baseUrl(address).isValid()) {
        m_glassesReachable = false;
        m_glassesCheckedAddress = address;
        m_glassesPicture->hide();
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool changed = address != m_glassesCheckedAddress;
    if (m_glassesChecking || m_glasses->busy() || (!changed && now - m_glassesCheckedAtMs < GlassesRefreshMs - 2000)) return;
    // Asked only while someone looks: Thoughts in front, the notes on screen.
    if (!changed && m_center && (!m_center->isForeground() || !readsNow())) return;
    m_glassesChecking = true;
    QPointer<AgentNotesView> guard(this);
    m_glasses->checkReachable([guard, address](Thoughts::GlassesCamera::Problem problem) {
        if (!guard) return;
        guard->m_glassesChecking = false;
        guard->m_glassesCheckedAddress = address;
        guard->m_glassesCheckedAtMs = QDateTime::currentMSecsSinceEpoch();
        // A camera that refuses this computer still shows the button: its message says what to do.
        guard->m_glassesReachable = problem == Thoughts::GlassesCamera::Problem::None || problem == Thoughts::GlassesCamera::Problem::NotAllowed;
        guard->m_glassesPicture->setVisible(guard->m_glassesReachable);
    });
}

void AgentNotesView::setLibraryProvider(LibraryProvider provider)
{
    m_libraryProvider = std::move(provider);
    rebuildFilterMenu();
}

int AgentNotesView::listedCount() const
{
    return m_list->count();
}

void AgentNotesView::setFilter(const AgentNotes::Filter &filter)
{
    m_filter = filter;
    if (m_center && !filter.documentIds.isEmpty()) m_center->fetchDocuments(filter.documentIds);
    rebuildList();
}

void AgentNotesView::filterChosen(int index)
{
    if (m_settingFilterBox || index < 0) return;
    const QString data = m_filterBox->itemData(index).toString();
    if (data.isEmpty()) {
        setFilter({});
        return;
    }
    const QList<AgentNotes::LibraryDocument> documents = m_libraryProvider ? m_libraryProvider() : QList<AgentNotes::LibraryDocument>();
    const QString kind = data.section(QLatin1Char(':'), 0, 0);
    const QString key = data.section(QLatin1Char(':'), 1);
    std::optional<AgentNotes::Filter> chosen = kind == QLatin1String("project") ? AgentNotes::Filter::project(documents, key) : AgentNotes::Filter::document(documents, key);
    if (!chosen && kind == QLatin1String("document")) {
        // A document the catalogue does not list (yet): its notes by their document_id.
        AgentNotes::Filter raw;
        raw.kind = kind;
        raw.key = key;
        raw.label = m_filterBox->itemData(index, Qt::UserRole + 1).toString();
        raw.documentIds = {key};
        chosen = raw;
    }
    if (chosen && !(*chosen == m_filter)) setFilter(*chosen);
}

void AgentNotesView::rebuildFilterMenu()
{
    if (!m_center || !m_filterBox) return;
    const QList<AgentNotes::LibraryDocument> documents = m_libraryProvider ? m_libraryProvider() : QList<AgentNotes::LibraryDocument>();
    const QList<Note> notes = m_center->notes();
    // Notes per document, then per project, in the catalogue's order.
    QHash<QString, int> perDocument;
    QHash<QString, QString> documentLabel;
    for (const Note &note : notes) {
        const QString key = !note.documentId.isEmpty() ? note.documentId : note.documentFilename;
        if (key.isEmpty()) continue;
        ++perDocument[key];
        if (!documentLabel.contains(key)) documentLabel.insert(key, !note.documentFilename.isEmpty() ? note.documentFilename : key.left(8));
    }
    struct Entry {
        QString text;
        QString data;
        QString label;
    };
    QList<Entry> entries{{i18n("All Notes (%1)", notes.size()), QString(), QString()}};
    QSet<QString> listed;
    QStringList projectOrder;
    QHash<QString, QList<AgentNotes::LibraryDocument>> byProject;
    for (const AgentNotes::LibraryDocument &document : documents) {
        if (!byProject.contains(document.projectId)) projectOrder.append(document.projectId);
        byProject[document.projectId].append(document);
    }
    for (const QString &projectId : std::as_const(projectOrder)) {
        const auto &projectDocuments = byProject.value(projectId);
        int count = 0;
        QList<std::pair<AgentNotes::LibraryDocument, int>> withNotes;
        for (const AgentNotes::LibraryDocument &document : projectDocuments) {
            const int forDocument = perDocument.value(document.id) + (document.filename.isEmpty() ? 0 : perDocument.value(document.filename));
            for (const QString &key : {document.id, document.filename}) listed.insert(key);
            if (forDocument == 0) continue;
            count += forDocument;
            withNotes.append({document, forDocument});
        }
        const bool current = m_filter.kind == QLatin1String("project") && m_filter.key == projectId;
        if (count == 0 && !current) continue;
        const QString projectName = projectDocuments.first().projectName.isEmpty() ? projectId : projectDocuments.first().projectName;
        entries.append({QStringLiteral("%1 (%2)").arg(projectName).arg(count), QStringLiteral("project:") + projectId, projectName});
        // Its documents too, when the notes are spread over more than one.
        if (withNotes.size() > 1) {
            for (const auto &[document, forDocument] : std::as_const(withNotes)) {
                const QString name = !document.name.isEmpty() ? document.name : document.filename;
                entries.append({QStringLiteral("    %1 (%2)").arg(name).arg(forDocument), QStringLiteral("document:") + (!document.id.isEmpty() ? document.id : document.filename),
                                QStringLiteral("%1 › %2").arg(projectName, name)});
            }
        }
    }
    // Documents the catalogue does not list.
    for (auto it = perDocument.cbegin(); it != perDocument.cend(); ++it) {
        if (listed.contains(it.key())) continue;
        entries.append({QStringLiteral("%1 (%2)").arg(documentLabel.value(it.key())).arg(it.value()), QStringLiteral("document:") + it.key(), documentLabel.value(it.key())});
    }
    const QString currentData = m_filter.isEmpty() ? QString() : m_filter.kind + QLatin1Char(':') + m_filter.key;
    if (!currentData.isEmpty() && std::none_of(entries.cbegin(), entries.cend(), [&](const Entry &entry) { return entry.data == currentData; })) {
        const int count = int(std::count_if(notes.cbegin(), notes.cend(), [this](const Note &note) { return m_filter.matches(note); }));
        entries.append({QStringLiteral("%1 (%2)").arg(m_filter.label).arg(count), currentData, m_filter.label});
    }
    m_settingFilterBox = true;
    m_filterBox->clear();
    for (const Entry &entry : std::as_const(entries)) {
        m_filterBox->addItem(entry.text, entry.data);
        m_filterBox->setItemData(m_filterBox->count() - 1, entry.label, Qt::UserRole + 1);
        if (entry.data == currentData) m_filterBox->setCurrentIndex(m_filterBox->count() - 1);
    }
    m_settingFilterBox = false;
}

void AgentNotesView::setPageProvider(PageProvider provider)
{
    // New Note works without a page too: the button stays.
    m_pageProvider = std::move(provider);
}

void AgentNotesView::openComposer(const QString &noteId)
{
    if (!m_center || noteId.isEmpty()) return;
    if (QDialog *open = m_composers.value(noteId)) {
        open->show();
        open->raise();
        open->activateWindow();
        return;
    }
    auto *composer = new AgentNoteComposer(m_center, noteId, window());
    composer->setAttribute(Qt::WA_DeleteOnClose);
    m_composers.insert(noteId, composer);
    composer->show();
}

void AgentNotesView::sendPage()
{
    if (!m_center) return;
    // New Note (29 Nov 2026, in place of Send Page to Agent): the reader's page on screen when a
    // PDF is open there (the composer can leave it out), else words alone.
    composeNote(m_center, m_pageProvider ? m_pageProvider() : std::nullopt, window());
}

void AgentNotesView::composeNote(AgentNotes::Center *center, const std::optional<PageCapture> &capture, QWidget *parent)
{
    if (!center) return;
    AgentNotes::Center::Page page;
    // As wide as the phone sends a page: small print stays readable, the upload quick.
    const QImage image = capture && capture->render ? capture->render(1600) : QImage();
    if (capture && !image.isNull()) {
        page.title = capture->page > 0 ? i18nc("@title document, page number", "%1 · page %2", capture->documentName, capture->page) : capture->documentName;
        page.documentId = capture->documentId;
        page.documentFilename = capture->documentFilename;
        page.documentName = capture->documentName;
        page.reviewCardId = capture->reviewCardId;
        page.page = capture->page;
        page.pages = capture->pages;
        page.image = image;
    }
    auto *composer = new AgentNoteComposer(center, page, parent);
    composer->setAttribute(Qt::WA_DeleteOnClose);
    composer->show();
}

void AgentNotesView::deleteNote(const QString &noteId)
{
    const auto note = m_center ? m_center->note(noteId) : std::nullopt;
    if (!note) return;
    if (m_confirmDelete && !m_confirmDelete(note->title.isEmpty() ? i18n("(untitled note)") : note->title)) return;
    QPointer<AgentNotesView> guard(this);
    m_center->deleteNote(noteId, [guard](bool ok, const QString &error) {
        if (!guard || ok) return;
        QMessageBox::warning(guard, i18n("Delete Agent Note"), i18n("The note was not deleted: %1", error));
    });
}

void AgentNotesView::showListMenu(const QPoint &position)
{
    QListWidgetItem *item = m_list->itemAt(position);
    const auto note = item && m_center ? m_center->note(item->data(NoteIdRole).toString()) : std::nullopt;
    if (!note) return;
    QMenu menu(this);
    const QUrl conversation = note->conversationUrl();
    if (conversation.isValid()) {
        menu.addAction(QIcon::fromTheme(QStringLiteral("internet-services")), i18n("Open Conversation"), this, [conversation] { QDesktopServices::openUrl(conversation); });
        menu.addAction(QIcon::fromTheme(QStringLiteral("edit-copy")), i18n("Copy Conversation Link"), this,
                       [conversation] { QApplication::clipboard()->setText(conversation.toString()); });
        menu.addSeparator();
    }
    if (!note->isPhonePage()) {
        menu.addAction(QIcon::fromTheme(QStringLiteral("draw-freehand")), i18n("Reply with a Drawing"), this, [this, id = note->id] {
            selectNote(id);
            setDrawTool(int(AgentNoteCanvas::Tool::Pen));
        });
        menu.addSeparator();
    }
    menu.addAction(QIcon::fromTheme(QStringLiteral("edit-delete")), i18n("Delete Note…"), this, [this, id = note->id] { deleteNote(id); });
    menu.exec(m_list->viewport()->mapToGlobal(position));
}

void AgentNotesView::rebuildReplies(const Note &note)
{
    // Keep the pictures already shown when the same replies come back from a refresh.
    QHash<QString, QImage> shown;
    for (AgentNoteImageView *view : m_replies->findChildren<AgentNoteImageView *>()) {
        if (!view->image().isNull()) shown.insert(view->sha256(), view->image());
    }
    while (QLayoutItem *item = m_repliesLayout->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    m_repliesHeader->setVisible(!note.replies.isEmpty());
    m_replies->setVisible(!note.replies.isEmpty());
    if (note.replies.isEmpty()) return;
    m_repliesHeader->setText(note.isPhonePage() ? i18np("Reply", "Replies (%1)", note.replies.size())
                                                : i18np("Your reply", "Your replies (%1)", note.replies.size()));
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (const Reply &reply : note.replies) {
        auto *box = new QWidget(m_replies);
        box->setObjectName(QStringLiteral("agentNoteReply"));
        box->setProperty("replyId", reply.id);
        auto *layout = new QVBoxLayout(box);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);
        auto *meta = wrappingLabel(QStringLiteral("agentNoteReplyMeta"), box);
        setSecondary(meta);
        QStringList parts{AgentNotes::relativeTime(reply.createdAt, now), reply.deviceId.isEmpty() ? i18n("from the phone") : i18n("from %1", reply.deviceId)};
        if (reply.strokeCount > 0) parts.append(i18np("1 stroke drawn", "%1 strokes drawn", reply.strokeCount));
        if (!reply.photos.isEmpty()) {
            const bool glasses = std::all_of(reply.photos.cbegin(), reply.photos.cend(), [](const Reply::Photo &photo) { return !photo.capture.isEmpty(); });
            parts.append(glasses ? i18np("with a photo from the glasses", "with %1 photos from the glasses", int(reply.photos.size()))
                                 : i18np("with a picture", "with %1 pictures", int(reply.photos.size())));
        }
        // What the agent could use, when the reply narrowed it.
        if (!reply.sources.isEmpty() && reply.sources != AgentNotes::ReplySources::defaultValue()
            && !AgentNotes::ReplySources::label(reply.sources).isEmpty())
            parts.append(AgentNotes::ReplySources::label(reply.sources));
        meta->setText(parts.join(QStringLiteral(" · ")));
        layout->addWidget(meta);
        auto *message = wrappingLabel(QStringLiteral("agentNoteReplyMessage"), box);
        QFont messageFont = message->font();
        messageFont.setPointSizeF(messageFont.pointSizeF() * 1.1);
        message->setFont(messageFont);
        message->setText(!reply.message.isEmpty() ? reply.message : reply.strokeCount > 0 ? QString() : i18n("(sent without a drawing or a comment)"));
        message->setVisible(!message->text().isEmpty());
        layout->addWidget(message);
        // Without strokes the reply's picture is the note's picture again.
        if (reply.strokeCount > 0) {
            auto *image = new AgentNoteImageView(box);
            image->setObjectName(QStringLiteral("agentNoteReplyImage"));
            image->setSource(reply.imageSha256, QSize(reply.imageWidth, reply.imageHeight));
            // The note's picture drawn on: its links stay where they were.
            if (reply.imageWidth == note.imageWidth && reply.imageHeight == note.imageHeight) {
                image->setLinks(note.links);
                connect(image, &AgentNoteImageView::linkActivated, this, &AgentNotesView::openLink);
            }
            if (shown.contains(reply.imageSha256)) {
                image->setImage(shown.value(reply.imageSha256));
                if (m_center) image->setCachedPath(m_center->client()->cachedImagePath(reply.imageSha256, reply.mediaType));
            } else {
                loadImage(image, reply.imageUrl, reply.imageSha256, reply.mediaType);
            }
            layout->addWidget(image);
        }
        // Send with picture, the phone's + and the Mac's pictures: what the user's words are about.
        for (const Reply::Photo &each : reply.photos) {
            auto *photo = new AgentNoteImageView(box);
            photo->setObjectName(QStringLiteral("agentNoteReplyPhoto"));
            photo->setToolTip(each.capture.isEmpty() ? i18n("Picture sent with the reply") : i18n("Photo from the glasses (%1)", each.capture));
            photo->setSource(each.sha256, QSize(each.width, each.height));
            if (!each.sha256.isEmpty() && shown.contains(each.sha256)) {
                photo->setImage(shown.value(each.sha256));
                if (m_center) photo->setCachedPath(m_center->client()->cachedImagePath(each.sha256, each.mediaType));
            } else {
                loadImage(photo, each.url, each.sha256, each.mediaType);
            }
            layout->addWidget(photo);
        }
        m_repliesLayout->addWidget(box);
    }
}

void AgentNotesView::loadImage(AgentNoteImageView *view, const QString &url, const QString &sha256, const QString &mediaType)
{
    if (!m_center) return;
    QPointer<AgentNoteImageView> guard(view);
    AgentNotes::Client *client = m_center->client();
    client->image(url, sha256, mediaType, view, [guard, client, sha256, mediaType](const QImage &image, const QString &error) {
        if (!guard || guard->sha256() != sha256) return;
        if (image.isNull()) {
            guard->setFailure(error.isEmpty() ? i18n("The picture could not be loaded.") : error);
            return;
        }
        guard->setImage(image);
        guard->setCachedPath(client->cachedImagePath(sha256, mediaType));
    });
}

// ---------------------------------------------------------------- window

AgentNotesWindow::AgentNotesWindow(AgentNotes::Center *center, DocumentResolver resolveDocument, DocumentOpener openDocument, CardOpener openCard,
                                   QWidget *parent)
    : AgentNotesView(Layout::Split, center, std::move(resolveDocument), std::move(openDocument), std::move(openCard), parent, Qt::Window)
{
    setObjectName(QStringLiteral("agentNotesWindow"));
    resize(1120, 820);
    auto *refreshShortcut = new QShortcut(QKeySequence::Refresh, this);
    connect(refreshShortcut, &QShortcut::activated, this, [guard = QPointer<AgentNotes::Center>(center)] {
        if (guard) guard->refresh();
    });
    auto *closeShortcut = new QShortcut(QKeySequence::Close, this);
    connect(closeShortcut, &QShortcut::activated, this, &QWidget::close);
}

void AgentNotesWindow::showNote(const QString &noteId)
{
    selectNote(noteId);
    show();
    if (windowState().testFlag(Qt::WindowMinimized)) setWindowState(windowState() & ~Qt::WindowMinimized);
    raise();
    activateWindow();
}

// ---------------------------------------------------------------- Send to Agent's sessions

namespace
{
const QString SessionsKey = QStringLiteral("AgentNotes/SendToSessions");
const QString LastSessionKey = QStringLiteral("AgentNotes/SendToSession");
const QString LastSessionLabelKey = QStringLiteral("AgentNotes/SendToSessionLabel");
const QString ServerAgentsKey = QStringLiteral("AgentNotes/ServerAgents");
const QString ServerSessionKey = QStringLiteral("AgentNotes/ServerSession");
// A server session's conversation id (server-agents.md §1); "new" stands for one to start.
const QString ServerAgentPrefix = QStringLiteral("server-agent:");
// Stands for a new session on this computer (never a real conversation id).
const QString NewComputerSession = QStringLiteral("this-computer:new");
}

AgentSessionList::AgentSessionList(AgentNotes::Center *center, QObject *parent)
    : QObject(parent)
    , m_center(center)
{
    // The list as last fetched, at once.
    m_sessions = AgentNotes::recipientsFromJson(QJsonDocument::fromJson(QSettings().value(SessionsKey).toByteArray()).array());
    m_serverAgents = QSettings().value(ServerAgentsKey, false).toBool();
    m_claudeHere = !ClaudeCode::find().isEmpty();
    lookForAgents();
}

AgentNotes::Recipient AgentSessionList::newComputerSession(const QString &agent)
{
    if (agent == QLatin1String("codex"))
        return {NewComputerSession + QStringLiteral(":codex"), i18n("New Codex session"), i18n("this computer"), QStringLiteral("idle"), true, {}};
    if (agent == QLatin1String("antigravity"))
        return {NewComputerSession + QStringLiteral(":antigravity"), i18n("New Antigravity session"), i18n("this computer"), QStringLiteral("idle"), true, {}};
    return {NewComputerSession, i18n("New Claude session"), i18n("this computer"), QStringLiteral("idle"), true, {}};
}

bool AgentSessionList::isNewComputerSession(const QString &sessionId)
{
    return sessionId == NewComputerSession || sessionId.startsWith(NewComputerSession + QLatin1Char(':'));
}

QString AgentSessionList::newSessionAgent(const QString &sessionId)
{
    return sessionId.startsWith(NewComputerSession + QLatin1Char(':')) ? sessionId.mid(NewComputerSession.size() + 1) : QStringLiteral("claude");
}

void AgentSessionList::setAgentFinder(std::function<bool(const QString &agent)> find)
{
    m_findAgent = std::move(find);
    lookForAgents();
}

void AgentSessionList::lookForAgents()
{
    m_codexHere = m_findAgent ? m_findAgent(QStringLiteral("codex")) : !CommentCodexLauncher::findCodexExecutable().isEmpty();
    m_antigravityHere = m_findAgent ? m_findAgent(QStringLiteral("antigravity")) : !SessionStarts::antigravityServer().isEmpty();
}

void AgentSessionList::setClaudeFinder(std::function<QString()> find)
{
    m_findClaude = std::move(find);
    m_claudeHere = m_findClaude && !m_findClaude().isEmpty();
}

bool AgentSessionList::isServerAgent(const QString &sessionId)
{
    return sessionId.startsWith(ServerAgentPrefix);
}

AgentNotes::Recipient AgentSessionList::newServerSession()
{
    return {ServerAgentPrefix + QStringLiteral("new"), i18n("Server agent (new session)"), i18n("Thoughts server"), QStringLiteral("idle"), true, {}};
}

AgentNotes::Recipient AgentSessionList::serverSession(const QString &conversationId)
{
    return {conversationId, i18n("Server agent"), i18n("Thoughts server"), QStringLiteral("idle"), true, {}};
}

void AgentSessionList::preparePage(AgentNotes::Center::Page &page, const AgentNotes::Recipient &session)
{
    if (page.noteId.isEmpty()) page.noteId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (session.sessionId == newServerSession().sessionId) {
        page.origin.remove(QStringLiteral("conversation_id"));
        page.origin.insert(QStringLiteral("start_session"), true);
        page.origin.insert(QStringLiteral("where"), QStringLiteral("server"));
        return;
    }
    if (isNewComputerSession(session.sessionId)) {
        // For this computer's SessionStarter only: the wakers start sessions for where "computer",
        // the server for where "server".
        page.origin.remove(QStringLiteral("conversation_id"));
        page.origin.insert(QStringLiteral("start_session"), true);
        page.origin.insert(QStringLiteral("where"), AgentSessions::oneComputerWhere());
        page.origin.insert(QStringLiteral("computer"), AgentSessions::computerId());
        page.origin.insert(QStringLiteral("agent"), newSessionAgent(session.sessionId));
        return;
    }
    page.origin.insert(QStringLiteral("conversation_id"), session.sessionId);
}

void AgentSessionList::pageSent(const AgentNotes::Center::Page &page, const AgentNotes::Recipient &session)
{
    if (isNewComputerSession(session.sessionId)) {
        if (!page.noteId.isEmpty()) m_startsSentHere.insert(page.noteId);
        return;
    }
    if (session.sessionId != newServerSession().sessionId || !m_center || page.noteId.isEmpty()) return;
    // The server claimed the page for the session it started before it answered (§1).
    QPointer<AgentSessionList> guard(this);
    m_center->client()->handling(page.noteId, this, [guard](const AgentNotes::Client::WriteResult &result) {
        const QString conversation = result.json.value(QStringLiteral("claim")).toObject().value(QStringLiteral("conversation_id")).toString();
        if (!guard || !isServerAgent(conversation) || conversation == newServerSession().sessionId) return;
        QSettings().setValue(ServerSessionKey, conversation);
        guard->setLastSession(serverSession(conversation));
        Q_EMIT guard->changed();
    });
}

void AgentSessionList::sessionStarted(const QString &pageId, const QString &sessionId, const QString &name)
{
    if (!m_startsSentHere.remove(pageId) || sessionId.isEmpty()) return;
    const QString computer = Platform::computerName();
    setLastSession({sessionId, name, computer.isEmpty() ? i18n("this computer") : computer, QStringLiteral("busy"), true, QDateTime::currentDateTimeUtc()});
    // Listed by the wakers' next answer; asked for now.
    Q_EMIT changed();
    refresh();
}

AgentSessionList *AgentSessionList::instance()
{
    static QPointer<AgentSessionList> list;
    if (!list) list = new AgentSessionList(AgentNotes::Center::instance(), AgentNotes::Center::instance());
    return list;
}

void AgentSessionList::setProposals(const QList<AgentNotes::ProposalAuthorship> &proposals)
{
    m_proposals = proposals;
    Q_EMIT changed();
}

void AgentSessionList::refresh()
{
    // Who wrote which proposals, read again in the background (the menu's order).
    if (m_loadProposals) m_loadProposals();
    // Claude Code, Codex or Antigravity installed (or removed) since.
    m_claudeHere = !(m_findClaude ? m_findClaude() : ClaudeCode::find()).isEmpty();
    lookForAgents();
    if (m_refreshing || !m_center) return;
    m_refreshing = true;
    QPointer<AgentSessionList> guard(this);
    if (!m_capabilitiesAsked) {
        m_capabilitiesAsked = true;
        m_center->client()->capabilities(this, [guard](bool ok, const QStringList &capabilities) {
            if (!guard || !ok) return;
            guard->m_serverAgents = capabilities.contains(QStringLiteral("server_agents_v1"));
            QSettings().setValue(ServerAgentsKey, guard->m_serverAgents);
            Q_EMIT guard->changed();
        });
    }
    m_center->client()->wakers(this, [guard](const std::optional<QJsonObject> &answer, const QString &error) {
        if (!guard) return;
        guard->m_refreshing = false;
        if (answer) {
            guard->m_sessions = AgentNotes::recipients(*answer);
            guard->m_error.clear();
            guard->m_answered = true;
            QSettings().setValue(SessionsKey, QJsonDocument(AgentNotes::recipientsJson(guard->m_sessions)).toJson(QJsonDocument::Compact));
        } else {
            guard->m_error = error;
        }
        Q_EMIT guard->changed();
    });
}

QString AgentSessionList::lastSession() const
{
    return QSettings().value(LastSessionKey).toString();
}

QString AgentSessionList::lastSessionLabel() const
{
    const auto known = session(lastSession());
    return known ? known->label() : QSettings().value(LastSessionLabelKey).toString();
}

void AgentSessionList::setLastSession(const AgentNotes::Recipient &session)
{
    // A new session is not a session to send to again: the one it starts is (sessionStarted).
    if (isNewComputerSession(session.sessionId)) return;
    QSettings settings;
    settings.setValue(LastSessionKey, session.sessionId);
    settings.setValue(LastSessionLabelKey, session.label());
}

std::optional<AgentNotes::Recipient> AgentSessionList::session(const QString &sessionId) const
{
    for (const AgentNotes::Recipient &known : m_sessions) {
        if (!sessionId.isEmpty() && known.sessionId == sessionId) return known;
    }
    return std::nullopt;
}

void AgentSessionList::populate(QMenu *menu, std::function<void(const AgentNotes::Recipient &)> send, bool refreshNow, DocumentProvider document)
{
    if (!menu) return;
    fill(menu, send, document);
    if (!menu->property("thoughtsSessionsFollowed").toBool()) {
        menu->setProperty("thoughtsSessionsFollowed", true);
        // What a refresh brings, while the menu is open; the newest list each time it opens.
        connect(this, &AgentSessionList::changed, menu, [this, menu, send, document] {
            if (menu->isVisible()) fill(menu, send, document);
        });
        connect(menu, &QMenu::aboutToShow, this, [this, menu, send, document] {
            fill(menu, send, document);
            refresh();
        });
    }
    if (refreshNow) refresh();
}

void AgentSessionList::fill(QMenu *menu, const std::function<void(const AgentNotes::Recipient &)> &send, const DocumentProvider &document)
{
    menu->clear();
    // The More Sessions of an earlier fill goes with its entry.
    for (QMenu *more : menu->findChildren<QMenu *>(QStringLiteral("sendToAgentMore"), Qt::FindDirectChildrenOnly)) more->deleteLater();
    for (QMenu *fresh : menu->findChildren<QMenu *>(QStringLiteral("sendToAgentNewSession"), Qt::FindDirectChildrenOnly)) fresh->deleteLater();
    // After the sessions there are: the server agent session started from here last, then New Session ▸
    // with each agent that can start one, this computer's Codex, Antigravity and Claude Code and the server
    // agent (user, 7 Dec 2026: "Change to New Session -> Codex/Antigravity/Claude ...").
    const auto addNew = [this, menu, send] {
        const QString started = m_serverAgents ? QSettings().value(ServerSessionKey).toString() : QString();
        const bool lastServer = isServerAgent(started);
        if (!m_claudeHere && !m_codexHere && !m_antigravityHere && !m_serverAgents) return;
        if (!menu->isEmpty()) menu->addSeparator();
        if (lastServer) {
            const AgentNotes::Recipient session = serverSession(started);
            QAction *action = menu->addAction(i18n("Server agent"));
            action->setObjectName(QStringLiteral("sendToAgentServer"));
            action->setData(session.sessionId);
            action->setToolTip(i18n("Sends to the server agent session started from here last. It runs on the Thoughts server with your own Anthropic API key."));
            connect(action, &QAction::triggered, menu, [send, session] {
                if (send) send(session);
            });
        }
        auto *fresh = new QMenu(i18n("New Session"), menu);
        fresh->setObjectName(QStringLiteral("sendToAgentNewSession"));
        fresh->setToolTipsVisible(menu->toolTipsVisible());
        menu->addMenu(fresh);
        const auto offer = [fresh, menu, send](const AgentNotes::Recipient &session, const QString &text, const QString &name, const QString &tip) {
            QAction *action = fresh->addAction(text);
            action->setObjectName(name);
            action->setData(session.sessionId);
            action->setToolTip(tip);
            connect(action, &QAction::triggered, menu, [send, session] {
                if (send) send(session);
            });
        };
        if (m_codexHere) {
            offer(newComputerSession(QStringLiteral("codex")), i18nc("@action:inmenu New Session", "Codex"), QStringLiteral("sendToAgentComputerNewCodex"),
                  i18n("Starts Codex on this computer with this, with your own Codex sign-in and the Thoughts tools. It answers with notes, "
                       "and Send to Agent sends to it next."));
        }
        if (m_antigravityHere) {
            offer(newComputerSession(QStringLiteral("antigravity")), i18nc("@action:inmenu New Session", "Antigravity"),
                  QStringLiteral("sendToAgentComputerNewAntigravity"),
                  i18n("Starts a chat in Antigravity on this computer with this (Antigravity must be open). It answers with notes, "
                       "and Send to Agent sends to it next."));
        }
        if (m_claudeHere) {
            offer(newComputerSession(QStringLiteral("claude")), i18nc("@action:inmenu New Session", "Claude"), QStringLiteral("sendToAgentComputerNew"),
                  i18n("Starts Claude Code on this computer with this, with your own Claude sign-in and the Thoughts tools. "
                       "It answers with notes, and Send to Agent sends to it next."));
        }
        if (m_serverAgents) {
            if (!fresh->isEmpty()) fresh->addSeparator();
            offer(newServerSession(), i18nc("@action:inmenu New Session", "Server agent"), QStringLiteral("sendToAgentServerNew"),
                  i18n("Starts a session of the server agent with this. It runs on the Thoughts server with your own Anthropic API key "
                       "(Thoughts Web, account menu › Server agent…); no computer needs to be on."));
        }
    };
    if (m_sessions.isEmpty()) {
        // Asked for now (or about to be), or why there are none.
        const QString why = m_refreshing || (m_error.isEmpty() && !m_answered) ? i18n("Listing the sessions…")
            : !m_error.isEmpty()                                            ? i18n("No sessions: %1", m_error)
            : m_serverAgents                                                ? i18n("No session on a computer can be woken now")
                                                                            : i18n("No session can be woken now");
        QAction *none = menu->addAction(why);
        none->setObjectName(QStringLiteral("sendToAgentNone"));
        none->setEnabled(false);
        addNew();
        return;
    }
    const QString last = lastSession();
    const QHash<QString, AgentNotes::ProposalCounts> counts = AgentNotes::proposalCounts(m_proposals, document ? document() : AgentNotes::DocumentSources{});
    const AgentNotes::SessionMenu order = AgentNotes::sessionMenu(m_sessions, counts, last);
    const auto add = [&](QMenu *into, const AgentNotes::Recipient &session) {
        const QString count = AgentNotes::countLabel(counts.value(session.sessionId.toLower()));
        QAction *action = into->addAction(count.isEmpty() ? session.choiceText() : session.choiceText() + QLatin1Char(' ') + count);
        action->setObjectName(QStringLiteral("sendToAgentSession"));
        action->setData(session.sessionId);
        // One session gets each send, so no tick marks the last one (20 November): its tip says it.
        QString tip = i18n("Send the page on screen and what Copy for agent copies to %1", session.label());
        if (session.sessionId == last) tip += QLatin1Char('\n') + i18n("Sent to last: Send to Last Agent (%1) sends here.", QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_A).toString(QKeySequence::NativeText));
        if (!session.live) tip += QLatin1Char('\n') + i18n("Its machine is offline: it is woken when the machine is back, or another agent answers.");
        else if (session.state == QLatin1String("busy")) tip += QLatin1Char('\n') + i18n("Working now: it reads the page when it is done.");
        else if (session.state == QLatin1String("closed")) tip += QLatin1Char('\n') + i18n("Not running: it is started again to read the page.");
        action->setToolTip(tip);
        connect(action, &QAction::triggered, menu, [send, session] {
            if (send) send(session);
        });
    };
    for (const AgentNotes::Recipient &session : order.shown) add(menu, session);
    if (!order.more.isEmpty()) {
        if (!order.shown.isEmpty()) menu->addSeparator();
        auto *more = new QMenu(i18n("More Sessions"), menu);
        more->setObjectName(QStringLiteral("sendToAgentMore"));
        menu->addMenu(more);
        for (const AgentNotes::Recipient &session : order.more) add(more, session);
    }
    addNew();
}

}
