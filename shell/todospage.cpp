// SPDX-License-Identifier: GPL-2.0-or-later
#include "todospage.h"

#include "../part/noteattachment.h"

#include "icscalendar.h"
#include "thoughtsicons.h"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KMessageWidget>
#include <KSharedConfig>

#include <QAction>
#include <QApplication>
#include <QCalendarWidget>
#include <QClipboard>
#include <QComboBox>
#include <QDateEdit>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QShortcut>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTextLayout>
#include <QTimeEdit>
#include <QTimeZone>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>

namespace
{
const int TodoIdRole = Qt::UserRole + 1;
const int MaximumTodayRows = 6;
const char *const configGroup = "Todos";

KConfigGroup settings()
{
    return KConfigGroup(KSharedConfig::openConfig(), QLatin1String(configGroup));
}

QColor mix(const QColor &a, const QColor &b, qreal t)
{
    return QColor::fromRgbF(float(a.redF() * (1 - t) + b.redF() * t), float(a.greenF() * (1 - t) + b.greenF() * t), float(a.blueF() * (1 - t) + b.blueF() * t));
}

bool darkPalette(const QPalette &palette)
{
    return palette.color(QPalette::Base).lightnessF() < 0.5;
}

// The page's colours, from the palette so that dark mode follows.
struct Colors {
    QColor text, muted, faint, border, surface, hover, accent, red;
    explicit Colors(const QPalette &palette)
    {
        text = palette.color(QPalette::Text);
        const QColor base = palette.color(QPalette::Base);
        muted = mix(text, base, 0.42);
        faint = mix(text, base, 0.62);
        border = mix(text, base, 0.84);
        surface = mix(text, base, 0.965);
        hover = mix(text, base, 0.92);
        accent = palette.color(QPalette::Highlight);
        red = darkPalette(palette) ? QColor(0xF2, 0x8B, 0x82) : QColor(0xC5, 0x22, 0x1F);
    }
};

QString ago(const QDateTime &when)
{
    if (!when.isValid()) return {};
    const qint64 seconds = when.secsTo(QDateTime::currentDateTimeUtc());
    if (seconds < 60) return i18nc("@info time", "just now");
    if (seconds < 3600) return i18nc("@info time", "%1 min ago", seconds / 60);
    if (seconds < 86400) return i18nc("@info time", "%1 h ago", seconds / 3600);
    const qint64 days = seconds / 86400;
    if (days == 1) return i18nc("@info time", "yesterday");
    if (days < 31) return i18ncp("@info time", "%1 day ago", "%1 days ago", days);
    if (days < 365) return i18ncp("@info time", "%1 month ago", "%1 months ago", days / 30);
    return QLocale().toString(when.toLocalTime().date(), QLocale::ShortFormat);
}

QDate nextMonday(const QDate &today)
{
    return today.addDays(8 - today.dayOfWeek());
}

QPixmap dot(const QColor &color, int size, qreal ratio)
{
    QPixmap pixmap(qRound(size * ratio), qRound(size * ratio));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color.isValid() ? color : QColor(Qt::gray));
    painter.drawEllipse(QRectF(size * 0.2, size * 0.2, size * 0.6, size * 0.6));
    return pixmap;
}

// The phone's highlight colours (HighlightPalette.kt), for a to-do's colour.
const QList<QColor> &swatches()
{
    static const QList<QColor> colors {QColor(0xFFF176), QColor(0xFFB74D), QColor(0xF06292), QColor(0x64B5F6), QColor(0x81C784), QColor(0xB39DDB),
                                       QColor(0x4DB6AC), QColor(0xA1887F), QColor(0x4DD0E1), QColor(0xE57373), QColor(0xBDBDBD)};
    return colors;
}

// The phone reads a to-do without a colour as yellow, and writes that yellow at its first edit.
bool defaultColor(const QColor &color)
{
    return !color.isValid() || color.rgb() == QColor(Qt::yellow).rgb();
}

// A rounded panel in the page's colours (the Today card, the add bar).
class Card : public QFrame
{
public:
    explicit Card(QWidget *parent)
        : QFrame(parent)
    {
        setAttribute(Qt::WA_StyledBackground, false);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        const Colors colors(palette());
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(colors.border, 1));
        painter.setBrush(colors.surface);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);
    }
};

// One line of the Today card: icon, time, title.
class TodayRow : public QWidget
{
public:
    TodayRow(const QPixmap &icon, const QString &time, const QString &title, const QString &detail, const QString &tooltip, QWidget *parent)
        : QWidget(parent)
        , m_icon(icon)
        , m_time(time)
        , m_title(title)
        , m_detail(detail)
    {
        setToolTip(tooltip);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setAccessibleName(time.isEmpty() ? title : time + QLatin1Char(' ') + title);
    }
    std::function<void()> clicked;

    QSize sizeHint() const override
    {
        return {200, fontMetrics().height() + 10};
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        const Colors colors(palette());
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (underMouse()) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(colors.hover);
            painter.drawRoundedRect(QRectF(rect()), 6, 6);
        }
        const QFontMetrics metrics = fontMetrics();
        int x = 8;
        painter.drawPixmap(QPoint(x, (height() - 16) / 2), m_icon);
        x += 24;
        const int timeWidth = metrics.horizontalAdvance(QStringLiteral("00:00–00:00")) + 12;
        painter.setPen(colors.muted);
        painter.drawText(QRect(x, 0, timeWidth, height()), Qt::AlignVCenter | Qt::AlignLeft, m_time);
        x += timeWidth;
        const int detailWidth = m_detail.isEmpty() ? 0 : metrics.horizontalAdvance(QStringLiteral(" · ") + m_detail);
        const int titleRoom = qMax(20, width() - x - 8 - detailWidth);
        const QString title = metrics.elidedText(m_title, Qt::ElideRight, titleRoom);
        painter.setPen(colors.text);
        painter.drawText(QRect(x, 0, titleRoom, height()), Qt::AlignVCenter | Qt::AlignLeft, title);
        if (!m_detail.isEmpty()) {
            painter.setPen(colors.red);
            painter.drawText(QRect(x + metrics.horizontalAdvance(title), 0, detailWidth, height()), Qt::AlignVCenter | Qt::AlignLeft, QStringLiteral(" · ") + m_detail);
        }
    }
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && rect().contains(event->position().toPoint()) && clicked) clicked();
    }
    void enterEvent(QEnterEvent *) override
    {
        update();
    }
    void leaveEvent(QEvent *) override
    {
        update();
    }

private:
    QPixmap m_icon;
    QString m_time;
    QString m_title;
    QString m_detail;
};

QString chipStyle(const Colors &colors)
{
    return QStringLiteral(
               "QToolButton { border: 1px solid %1; border-radius: 13px; padding: 3px 10px 3px 8px; color: %2; background: transparent; }"
               "QToolButton:hover { background: %3; }"
               "QToolButton:checked { background: %4; border-color: %4; color: %5; }"
               "QToolButton:disabled { color: %6; }"
               "QToolButton::menu-indicator { image: none; width: 0px; }")
        .arg(colors.border.name(), colors.text.name(), colors.hover.name(), colors.red.name(), QColor(Qt::white).name(), colors.faint.name());
}
}

namespace Thoughts
{
// A date chip: quick choices, a calendar, and a way to clear it.
class DatePickerButton : public QToolButton
{
    Q_OBJECT
public:
    struct Choice {
        QString text;
        std::function<QDate()> date;
    };
    DatePickerButton(const QString &emptyText, const QString &clearText, QList<Choice> choices, std::function<QDate()> today, QWidget *parent)
        : QToolButton(parent)
        , m_emptyText(emptyText)
        , m_today(std::move(today))
    {
        setPopupMode(QToolButton::InstantPopup);
        setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        auto *menu = new QMenu(this);
        for (const Choice &choice : choices) {
            menu->addAction(choice.text, this, [this, choice] { choose(choice.date()); });
        }
        if (!choices.isEmpty()) menu->addSeparator();
        auto *calendar = new QCalendarWidget(menu);
        calendar->setGridVisible(false);
        calendar->setVerticalHeaderFormat(QCalendarWidget::NoVerticalHeader);
        auto *calendarAction = new QWidgetAction(menu);
        calendarAction->setDefaultWidget(calendar);
        menu->addAction(calendarAction);
        connect(calendar, &QCalendarWidget::clicked, this, [this, menu](QDate date) {
            menu->close();
            choose(date);
        });
        connect(menu, &QMenu::aboutToShow, calendar, [this, calendar] {
            calendar->setSelectedDate(m_value.isValid() ? m_value : m_today());
        });
        if (!clearText.isEmpty()) {
            menu->addSeparator();
            m_clear = menu->addAction(clearText, this, [this] { choose(QDate()); });
        }
        setMenu(menu);
        refresh();
    }
    QDate value() const
    {
        return m_value;
    }
    void setValue(const QDate &value)
    {
        m_value = value;
        refresh();
    }
    void refresh()
    {
        const QDate today = m_today();
        QString shown = m_emptyText;
        if (m_value.isValid()) {
            if (m_value == today) shown = i18nc("@action date chip", "Today");
            else if (m_value == today.addDays(1)) shown = i18nc("@action date chip", "Tomorrow");
            else shown = Todos::shortDate(m_value, today);
            if (!m_prefix.isEmpty()) shown = m_prefix.arg(shown);
        }
        setText(shown);
        if (m_clear) m_clear->setVisible(m_value.isValid());
    }
    // "Until %1" for Hide until.
    void setPrefix(const QString &prefix)
    {
        m_prefix = prefix;
        refresh();
    }

Q_SIGNALS:
    void dateChosen(const QDate &date);

private:
    void choose(const QDate &date)
    {
        m_value = date;
        refresh();
        Q_EMIT dateChosen(date);
    }
    QString m_emptyText;
    QString m_prefix;
    std::function<QDate()> m_today;
    QDate m_value;
    QAction *m_clear = nullptr;
};

// A time chip: common times, another one, or none.
class TimePickerButton : public QToolButton
{
    Q_OBJECT
public:
    explicit TimePickerButton(QWidget *parent)
        : QToolButton(parent)
    {
        setPopupMode(QToolButton::InstantPopup);
        setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        auto *menu = new QMenu(this);
        for (const char *time : {"08:00", "09:00", "10:00", "12:00", "14:00", "16:00", "18:00", "20:00"}) {
            const QString value = QLatin1String(time);
            menu->addAction(value, this, [this, value] { choose(value); });
        }
        menu->addSeparator();
        menu->addAction(i18nc("@action", "Other Time…"), this, [this] {
            bool accepted = false;
            const QString typed = QInputDialog::getText(window(), i18nc("@title:window", "Time"), i18n("Time (HH:MM):"), QLineEdit::Normal,
                                                        m_value.isEmpty() ? QStringLiteral("09:00") : m_value, &accepted)
                                      .trimmed();
            if (!accepted) return;
            const QTime time = QTime::fromString(typed.size() == 4 ? QLatin1Char('0') + typed : typed, QStringLiteral("HH:mm"));
            if (!time.isValid()) {
                QMessageBox::warning(window(), i18nc("@title:window", "Time"), i18n("Enter a time as HH:MM, for example 18:30."));
                return;
            }
            choose(time.toString(QStringLiteral("HH:mm")));
        });
        m_clear = menu->addAction(i18nc("@action", "No Time"), this, [this] { choose(QString()); });
        setMenu(menu);
        refresh();
    }
    QString value() const
    {
        return m_value;
    }
    void setValue(const QString &value)
    {
        m_value = value;
        refresh();
    }

Q_SIGNALS:
    void timeChosen(const QString &time);

private:
    void refresh()
    {
        setText(m_value.isEmpty() ? i18nc("@action time chip", "Time") : m_value);
        m_clear->setVisible(!m_value.isEmpty());
    }
    void choose(const QString &value)
    {
        m_value = value;
        refresh();
        Q_EMIT timeChosen(value);
    }
    QString m_value;
    QAction *m_clear = nullptr;
};

// The to-dos as cards: a circle to mark one done, its text, and chips for its date, place and more.
class TodoCardDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    TodoCardDelegate(QListView *view, const QHash<QString, Todos::Todo> *todos, std::function<QDate()> today)
        : QStyledItemDelegate(view)
        , m_view(view)
        , m_todos(todos)
        , m_today(std::move(today))
    {
        view->viewport()->installEventFilter(this);
    }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const override
    {
        const auto todo = m_todos->constFind(index.data(TodoIdRole).toString());
        if (todo == m_todos->cend()) return {100, 40};
        const int width = qMax(200, m_view->viewport()->width());
        const Geometry geometry = layoutFor(QRect(0, 0, width, 0), *todo);
        return {width, qCeil(geometry.height)};
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const auto found = m_todos->constFind(index.data(TodoIdRole).toString());
        if (found == m_todos->cend()) return;
        const Todos::Todo &todo = *found;
        const Colors colors(option.palette);
        const Geometry geometry = layoutFor(option.rect, todo);
        const bool selected = option.state & QStyle::State_Selected;
        const bool hovered = option.state & QStyle::State_MouseOver;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        // The card.
        QColor fill = option.palette.color(QPalette::Base);
        if (selected) fill = mix(fill, colors.accent, darkPalette(option.palette) ? 0.28 : 0.14);
        else if (hovered) fill = colors.surface;
        painter->setPen(QPen(selected ? mix(colors.accent, fill, 0.3) : colors.border, 1));
        painter->setBrush(fill);
        painter->drawRoundedRect(geometry.card, 10, 10);
        if (!defaultColor(todo.color)) {
            QPainterPath stripe;
            stripe.addRoundedRect(QRectF(geometry.card.left() + 1, geometry.card.top() + 6, 4, geometry.card.height() - 12), 2, 2);
            painter->fillPath(stripe, todo.color);
        }
        // The circle that marks it done.
        const QPoint mouse = m_view->viewport()->mapFromGlobal(QCursor::pos());
        const bool overCircle = hovered && geometry.circle.adjusted(-5, -5, 5, 5).contains(mouse);
        painter->setPen(QPen(overCircle ? colors.accent : colors.faint, 1.6));
        painter->setBrush(overCircle ? mix(fill, colors.accent, 0.18) : Qt::transparent);
        painter->drawEllipse(geometry.circle);
        if (overCircle) {
            const QPixmap check = Icons::pixmap(Icons::Name::Check, colors.accent, 14, painter->device()->devicePixelRatioF());
            painter->drawPixmap(geometry.circle.center() - QPointF(7, 7), check);
        }
        // The text, up to three lines.
        painter->setPen(colors.text);
        painter->setFont(titleFont());
        for (const Line &line : geometry.lines) painter->drawText(line.position, line.text);
        // The chips, and who wrote it and when.
        painter->setFont(metaFont());
        const QFontMetricsF metrics(metaFont());
        qreal x = geometry.meta.left();
        const qreal chipHeight = geometry.meta.height();
        const qreal ratio = painter->device()->devicePixelRatioF();
        for (const Chip &chip : chips(todo, colors)) {
            const qreal textWidth = qMin<qreal>(metrics.horizontalAdvance(chip.text), 220);
            const qreal width = 8 + 14 + 4 + textWidth + 8;
            if (x + width > geometry.meta.right()) break;
            const QRectF box(x, geometry.meta.top(), width, chipHeight);
            painter->setPen(Qt::NoPen);
            painter->setBrush(chip.background);
            painter->drawRoundedRect(box, chipHeight / 2, chipHeight / 2);
            painter->drawPixmap(QPointF(x + 8, box.center().y() - 7), Icons::pixmap(chip.icon, chip.color, 14, ratio));
            painter->setPen(chip.color);
            painter->drawText(QRectF(x + 26, box.top(), textWidth + 1, chipHeight), Qt::AlignVCenter | Qt::AlignLeft,
                              metrics.elidedText(chip.text, Qt::ElideRight, textWidth));
            x += width + 6;
        }
        const QString byline = todo.author.isEmpty() ? ago(todo.updated) : i18nc("@info author · time", "%1 · %2", todo.author, ago(todo.updated));
        const qreal bylineWidth = metrics.horizontalAdvance(byline);
        if (geometry.meta.right() - bylineWidth > x + 8) {
            painter->setPen(colors.faint);
            painter->drawText(QRectF(geometry.meta.right() - bylineWidth, geometry.meta.top(), bylineWidth + 1, chipHeight), Qt::AlignVCenter | Qt::AlignRight, byline);
        }
        painter->restore();
    }

    bool editorEvent(QEvent *event, QAbstractItemModel *model, const QStyleOptionViewItem &option, const QModelIndex &index) override
    {
        if (event->type() == QEvent::MouseButtonRelease || event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            const auto found = m_todos->constFind(index.data(TodoIdRole).toString());
            if (mouse->button() == Qt::LeftButton && found != m_todos->cend()
                && layoutFor(option.rect, *found).circle.adjusted(-5, -5, 5, 5).contains(mouse->position())) {
                if (event->type() == QEvent::MouseButtonRelease) Q_EMIT doneClicked(found->id);
                return true;
            }
        }
        return QStyledItemDelegate::editorEvent(event, model, option, index);
    }

Q_SIGNALS:
    void doneClicked(const QString &id);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::MouseMove || event->type() == QEvent::Leave) m_view->viewport()->update();
        return QStyledItemDelegate::eventFilter(watched, event);
    }

private:
    struct Line {
        QPointF position;
        QString text;
    };
    struct Geometry {
        QRectF card;
        QRectF circle;
        QList<Line> lines;
        QRectF meta;
        qreal height = 0;
    };
    struct Chip {
        Icons::Name icon;
        QString text;
        QColor color;
        QColor background;
    };

    QFont titleFont() const
    {
        QFont font = m_view->font();
        font.setPointSizeF(font.pointSizeF() + 1);
        return font;
    }
    QFont metaFont() const
    {
        QFont font = m_view->font();
        font.setPointSizeF(qMax(9.0, font.pointSizeF() - 1));
        return font;
    }

    Geometry layoutFor(const QRect &rect, const Todos::Todo &todo) const
    {
        Geometry geometry;
        const qreal left = rect.left() + 6;
        const qreal width = rect.width() - 12;
        const qreal top = rect.top() + 3;
        const qreal textLeft = left + 42;
        const qreal textWidth = qMax<qreal>(60, width - 42 - 14);
        // Up to three lines of the text, the last one cut short when there is more.
        QString text = todo.text.trimmed();
        if (text.isEmpty()) text = i18n("(Empty to-do)");
        text.replace(QLatin1Char('\n'), QChar::LineSeparator);
        const QFont font = titleFont();
        const QFontMetricsF metrics(font);
        QTextLayout layout(text, font);
        QTextOption textOption;
        textOption.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(textOption);
        layout.beginLayout();
        qreal y = top + 10;
        int lines = 0;
        while (true) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(textWidth);
            QString lineText = text.mid(line.textStart(), line.textLength());
            lineText.remove(QChar::LineSeparator);
            ++lines;
            const bool more = lines == 3 && line.textStart() + line.textLength() < text.size();
            if (more) lineText = metrics.elidedText(lineText + QStringLiteral(" …"), Qt::ElideRight, textWidth);
            geometry.lines.append({QPointF(textLeft, y + metrics.ascent()), lineText});
            y += metrics.lineSpacing();
            if (lines == 3) break;
        }
        layout.endLayout();
        const qreal firstLine = metrics.lineSpacing();
        geometry.circle = QRectF(left + 13, top + 10 + firstLine / 2 - 9, 18, 18);
        const qreal chipHeight = QFontMetricsF(metaFont()).height() + 6;
        geometry.meta = QRectF(textLeft, y + 6, textWidth, chipHeight);
        const qreal bottom = geometry.meta.bottom() + 10;
        geometry.card = QRectF(left + 0.5, top + 0.5, width - 1, bottom - top - 1);
        geometry.height = bottom - rect.top() + 3;
        return geometry;
    }

    QList<Chip> chips(const Todos::Todo &todo, const Colors &colors) const
    {
        QList<Chip> chips;
        const QDate today = m_today();
        const QColor neutralBackground = colors.hover;
        if (todo.dueDate.isValid()) {
            const Todos::Due due = Todos::dueState(todo, today);
            QColor color = colors.muted;
            if (due == Todos::Due::Overdue) color = colors.red;
            else if (due == Todos::Due::Today) color = colors.accent;
            chips.append({Icons::Name::Calendar, Todos::dueLabel(todo, today), color, due == Todos::Due::None || due == Todos::Due::Later || due == Todos::Due::Tomorrow ? neutralBackground : mix(colors.surface, color, 0.14)});
        }
        if (todo.high) chips.append({Icons::Name::Flag, i18nc("@info priority", "High"), colors.red, mix(colors.surface, colors.red, 0.14)});
        if (todo.hiddenOn(today)) chips.append({Icons::Name::Hidden, i18nc("@info hidden until", "Until %1", Todos::shortDate(todo.hiddenUntil, today)), colors.muted, neutralBackground});
        if (!todo.where.isEmpty()) chips.append({Icons::Name::Place, todo.where, colors.muted, neutralBackground});
        if (const qsizetype files = todo.payload.value(QStringLiteral("attachments")).toArray().size()) {
            chips.append({Icons::Name::Attachment, i18ncp("@info attachments of a to-do", "1 attachment", "%1 attachments", files), colors.muted, neutralBackground});
        }
        return chips;
    }

    QListView *m_view;
    const QHash<QString, Todos::Todo> *m_todos;
    std::function<QDate()> m_today;
};

// Add Reminder, as on the phone: what, when, how often and in which calendar.
class ReminderDialog : public QDialog
{
public:
    ReminderDialog(const QList<TodayCalendar::Calendar> &calendars, const QString &title, const QDateTime &at, const QString &lastCalendar, QWidget *parent)
        : QDialog(parent)
    {
        setWindowTitle(i18nc("@title:window", "Reminder"));
        auto *form = new QFormLayout;
        m_title = new QLineEdit(title, this);
        m_title->setObjectName(QStringLiteral("todosReminderTitle"));
        m_title->setPlaceholderText(i18n("Remind me to…"));
        form->addRow(i18n("Remind me to:"), m_title);
        m_date = new QDateEdit(at.date(), this);
        m_date->setObjectName(QStringLiteral("todosReminderDate"));
        m_date->setCalendarPopup(true);
        m_date->setDisplayFormat(QLocale().dateFormat(QLocale::LongFormat));
        m_time = new QTimeEdit(at.time(), this);
        m_time->setObjectName(QStringLiteral("todosReminderTime"));
        m_time->setDisplayFormat(QStringLiteral("HH:mm"));
        auto *when = new QHBoxLayout;
        when->addWidget(m_date, 1);
        when->addWidget(m_time);
        form->addRow(i18n("When:"), when);
        m_repeat = new QComboBox(this);
        m_repeat->setObjectName(QStringLiteral("todosReminderRepeat"));
        form->addRow(i18n("Repeat:"), m_repeat);
        m_calendar = new QComboBox(this);
        m_calendar->setObjectName(QStringLiteral("todosReminderCalendar"));
        for (const TodayCalendar::Calendar &calendar : calendars) {
            if (!calendar.writable) continue;
            const QString name = calendar.source.isEmpty() ? calendar.title : i18nc("@item calendar (account)", "%1 (%2)", calendar.title, calendar.source);
            m_calendar->addItem(QIcon(dot(calendar.color, 16, devicePixelRatioF())), name, calendar.id);
        }
        const int last = m_calendar->findData(lastCalendar);
        if (last >= 0) m_calendar->setCurrentIndex(last);
        if (m_calendar->count() > 1) form->addRow(i18n("Calendar:"), m_calendar);
        else m_calendar->hide();
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
        connect(buttons, &QDialogButtonBox::accepted, this, [this] {
            if (m_title->text().trimmed().isEmpty()) {
                m_title->setFocus();
                return;
            }
            accept();
        });
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        auto *layout = new QVBoxLayout(this);
        layout->addLayout(form);
        if (calendars.isEmpty()) {
            auto *note = new QLabel(i18n("Thoughts opens Google Calendar with the reminder filled in: check it and click Save there."), this);
            note->setWordWrap(true);
            layout->addWidget(note);
        }
        layout->addWidget(buttons);
        const auto fillRepeat = [this] {
            const int current = qMax(0, m_repeat->currentIndex());
            m_repeat->clear();
            for (const Todos::Repeat repeat : {Todos::Repeat::None, Todos::Repeat::Daily, Todos::Repeat::Weekdays, Todos::Repeat::Weekly, Todos::Repeat::Monthly}) {
                m_repeat->addItem(Todos::repeatLabel(repeat, m_date->date()), int(repeat));
            }
            m_repeat->setCurrentIndex(current);
        };
        fillRepeat();
        connect(m_date, &QDateEdit::dateChanged, this, fillRepeat);
        resize(qMax(sizeHint().width(), 440), sizeHint().height());
    }

    TodayCalendar::Reminder reminder() const
    {
        TodayCalendar::Reminder reminder;
        reminder.title = m_title->text().trimmed();
        reminder.at = QDateTime(m_date->date(), QTime(m_time->time().hour(), m_time->time().minute()));
        reminder.repeat = Todos::Repeat(m_repeat->currentData().toInt());
        reminder.calendarId = m_calendar->currentData().toString();
        return reminder;
    }

private:
    QLineEdit *m_title;
    QDateEdit *m_date;
    QTimeEdit *m_time;
    QComboBox *m_repeat;
    QComboBox *m_calendar;
};
}

using namespace Thoughts;

TodosPage::TodosPage(TodayCalendar *calendar, CalendarAddressFeed *feed, QWidget *parent)
    : QWidget(parent)
    , m_calendar(calendar)
    , m_feed(feed)
{
    setObjectName(QStringLiteral("todosPage"));
    m_todayFolded = settings().readEntry("TodayFolded", false);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 6);
    layout->setSpacing(10);

    buildTodayCard();
    layout->addWidget(m_todayCard);
    buildAddBar();
    layout->addWidget(m_addText->parentWidget());

    m_notice = new KMessageWidget(this);
    m_notice->setObjectName(QStringLiteral("todosNotice"));
    m_notice->setCloseButtonVisible(true);
    m_notice->setWordWrap(true);
    m_notice->hide();
    layout->addWidget(m_notice);

    // The list's header: how many, hidden ones, order and search.
    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    m_summary = new QLabel(this);
    m_summary->setObjectName(QStringLiteral("todosSummary"));
    QFont summaryFont = m_summary->font();
    summaryFont.setWeight(QFont::DemiBold);
    m_summary->setFont(summaryFont);
    header->addWidget(m_summary);
    m_showHidden = new QToolButton(this);
    m_showHidden->setObjectName(QStringLiteral("todosShowHidden"));
    m_showHidden->setCheckable(true);
    m_showHidden->setAutoRaise(true);
    m_showHidden->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    connect(m_showHidden, &QToolButton::toggled, this, [this] { refreshList(); });
    header->addWidget(m_showHidden);
    header->addStretch(1);
    m_sort = new QComboBox(this);
    m_sort->setObjectName(QStringLiteral("todosSort"));
    m_sort->addItem(i18nc("@item sort to-dos", "Newest first"), QStringLiteral("newest"));
    m_sort->addItem(i18nc("@item sort to-dos", "By date"), QStringLiteral("date"));
    m_sort->setCurrentIndex(qMax(0, m_sort->findData(settings().readEntry("Sort", QStringLiteral("newest")))));
    connect(m_sort, &QComboBox::activated, this, [this] {
        KConfigGroup group = settings();
        group.writeEntry("Sort", m_sort->currentData().toString());
        refreshList();
    });
    header->addWidget(m_sort);
    m_search = new QLineEdit(this);
    m_search->setObjectName(QStringLiteral("todosSearch"));
    m_search->setPlaceholderText(i18n("Search to-dos…"));
    m_search->setClearButtonEnabled(true);
    m_search->setMaximumWidth(260);
    connect(m_search, &QLineEdit::textChanged, this, [this] { refreshList(); });
    header->addWidget(m_search);

    // The cards and the chosen one's details.
    auto *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setObjectName(QStringLiteral("todosSplitter"));
    splitter->setChildrenCollapsible(false);
    auto *listColumn = new QWidget(splitter);
    auto *listLayout = new QVBoxLayout(listColumn);
    listLayout->setContentsMargins(0, 0, 0, 0);
    listLayout->setSpacing(6);
    listLayout->addLayout(header);
    m_list = new QListView(listColumn);
    m_list->setObjectName(QStringLiteral("todosList"));
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setResizeMode(QListView::Adjust);
    m_list->setUniformItemSizes(false);
    m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_list->setMouseTracking(true);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    m_list->viewport()->setAutoFillBackground(false);
    m_list->setAttribute(Qt::WA_MacShowFocusRect, false);
    m_model = new QStandardItemModel(this);
    m_list->setModel(m_model);
    m_delegate = new TodoCardDelegate(m_list, &m_byId, [this] { return today(); });
    m_list->setItemDelegate(m_delegate);
    connect(m_delegate, &TodoCardDelegate::doneClicked, this, &TodosPage::markDone);
    listLayout->addWidget(m_list, 1);
    m_empty = new QLabel(listColumn);
    m_empty->setObjectName(QStringLiteral("todosEmpty"));
    m_empty->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    m_empty->setWordWrap(true);
    m_empty->setContentsMargins(0, 24, 0, 0);
    listLayout->addWidget(m_empty, 1);
    connect(m_list->selectionModel(), &QItemSelectionModel::currentChanged, this, [this] {
        saveDetailText();
        m_detailId = selectedId();
        refreshDetails();
    });
    for (const QKeySequence &keys : {QKeySequence(QKeySequence::Delete), QKeySequence(Qt::Key_Backspace)}) {
        auto *shortcut = new QShortcut(keys, m_list, nullptr, nullptr, Qt::WidgetShortcut);
        connect(shortcut, &QShortcut::activated, this, [this] {
            if (!selectedId().isEmpty()) markDone(selectedId());
        });
    }
    connect(m_list, &QWidget::customContextMenuRequested, this, [this](const QPoint &position) {
        const QModelIndex index = m_list->indexAt(position);
        if (!index.isValid()) return;
        m_list->setCurrentIndex(index);
        const QString id = index.data(TodoIdRole).toString();
        const Todos::Todo todo = m_byId.value(id);
        QMenu menu(this);
        menu.addAction(Icons::icon(Icons::Name::Check, palette().color(QPalette::Text)), i18nc("@action", "Done"), this, [this, id] { markDone(id); });
        menu.addSeparator();
        const QDate day = today();
        menu.addAction(i18nc("@action", "Hide Until Tomorrow"), this, [this, id, day] { change(id, {{QStringLiteral("visible_from"), day.addDays(1).toString(Qt::ISODate)}}); });
        menu.addAction(i18nc("@action", "Hide Until Monday"), this, [this, id, day] { change(id, {{QStringLiteral("visible_from"), nextMonday(day).toString(Qt::ISODate)}}); });
        if (todo.hiddenOn(day)) menu.addAction(i18nc("@action", "Show Now"), this, [this, id] { change(id, {{QStringLiteral("visible_from"), QString()}}); });
        menu.addSeparator();
        menu.addAction(Icons::icon(Icons::Name::ReminderAdd, palette().color(QPalette::Text)), i18nc("@action", "Remind Me…"), this, [this, todo] {
            addReminder(todo.title(), todo.dueLocal());
        });
        menu.addAction(i18nc("@action", "Copy Text"), this, [todo] { QApplication::clipboard()->setText(todo.text); });
        menu.exec(m_list->viewport()->mapToGlobal(position));
    });

    buildDetails();
    splitter->addWidget(listColumn);
    splitter->addWidget(m_detailStack);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    splitter->setSizes({640, 380});
    layout->addWidget(splitter, 1);

    m_textTimer = new QTimer(this);
    m_textTimer->setSingleShot(true);
    m_textTimer->setInterval(700);
    connect(m_textTimer, &QTimer::timeout, this, &TodosPage::saveDetailText);
    // Overdue times and a new day.
    m_clock = new QTimer(this);
    m_clock->setInterval(60 * 1000);
    connect(m_clock, &QTimer::timeout, this, [this] {
        if (today() != m_shownDay) {
            refreshList();
            refreshDetails();
        }
        if (isVisible()) {
            m_feed->refresh();
            refreshToday();
            m_list->viewport()->update();
        }
    });
    m_clock->start();
    connect(m_calendar, &TodayCalendar::changed, this, [this] {
        if (m_pendingReminder && m_calendar->access() != TodayCalendar::Access::NotDetermined) {
            const TodayCalendar::Reminder reminder = *m_pendingReminder;
            m_pendingReminder.reset();
            saveReminder(reminder);
        }
        refreshToday();
    });
    connect(m_feed, &CalendarAddressFeed::changed, this, &TodosPage::refreshToday);

    refreshIcons();
    refreshList();
    refreshDetails();
    refreshToday();
}

TodosPage::~TodosPage() = default;

QDate TodosPage::today() const
{
    return m_testToday.isValid() ? m_testToday : QDate::currentDate();
}

void TodosPage::setToday(const QDate &today)
{
    m_testToday = today;
    m_addDate->refresh();
    m_detailDate->refresh();
    m_detailHidden->refresh();
    refreshList();
    refreshDetails();
    refreshToday();
}

void TodosPage::buildTodayCard()
{
    m_todayCard = new Card(this);
    m_todayCard->setObjectName(QStringLiteral("todosTodayCard"));
    auto *card = new QVBoxLayout(m_todayCard);
    card->setContentsMargins(10, 6, 8, 8);
    card->setSpacing(2);
    auto *header = new QHBoxLayout;
    header->setSpacing(4);
    m_todayTitle = new QToolButton(m_todayCard);
    m_todayTitle->setObjectName(QStringLiteral("todosTodayTitle"));
    m_todayTitle->setAutoRaise(true);
    m_todayTitle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_todayTitle->setPopupMode(QToolButton::InstantPopup);
    m_todayTitle->setToolTip(i18n("Calendars to show"));
    QFont titleFont = m_todayTitle->font();
    titleFont.setWeight(QFont::DemiBold);
    titleFont.setPointSizeF(titleFont.pointSizeF() + 1);
    m_todayTitle->setFont(titleFont);
    auto *calendarsMenu = new QMenu(m_todayTitle);
    connect(calendarsMenu, &QMenu::aboutToShow, this, &TodosPage::showCalendarsMenu);
    m_todayTitle->setMenu(calendarsMenu);
    header->addWidget(m_todayTitle);
    header->addStretch(1);
    m_reminderButton = new QToolButton(m_todayCard);
    m_reminderButton->setObjectName(QStringLiteral("todosAddReminder"));
    m_reminderButton->setAutoRaise(true);
    m_reminderButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_reminderButton->setText(i18nc("@action", "Reminder"));
    m_reminderButton->setToolTip(i18n("Add a reminder to your calendar"));
    connect(m_reminderButton, &QToolButton::clicked, this, [this] { addReminder(); });
    header->addWidget(m_reminderButton);
    m_openCalendarButton = new QToolButton(m_todayCard);
    m_openCalendarButton->setObjectName(QStringLiteral("todosOpenCalendar"));
    m_openCalendarButton->setAutoRaise(true);
    m_openCalendarButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_openCalendarButton->setText(i18nc("@action", "Open Calendar"));
    m_openCalendarButton->setToolTip(i18n("Open today in Google Calendar"));
    connect(m_openCalendarButton, &QToolButton::clicked, this, &TodosPage::openCalendarDay);
    header->addWidget(m_openCalendarButton);
    m_foldButton = new QToolButton(m_todayCard);
    m_foldButton->setObjectName(QStringLiteral("todosTodayFold"));
    m_foldButton->setAutoRaise(true);
    connect(m_foldButton, &QToolButton::clicked, this, [this] {
        m_todayFolded = !m_todayFolded;
        KConfigGroup group = settings();
        group.writeEntry("TodayFolded", m_todayFolded);
        refreshIcons();
        refreshToday();
    });
    header->addWidget(m_foldButton);
    card->addLayout(header);
    m_todayBody = new QWidget(m_todayCard);
    m_todayRows = new QVBoxLayout(m_todayBody);
    m_todayRows->setContentsMargins(0, 0, 0, 0);
    m_todayRows->setSpacing(0);
    card->addWidget(m_todayBody);
}

void TodosPage::buildAddBar()
{
    auto *bar = new Card(this);
    bar->setObjectName(QStringLiteral("todosAddBar"));
    auto *row = new QHBoxLayout(bar);
    row->setContentsMargins(12, 6, 8, 6);
    row->setSpacing(6);
    m_addText = new QLineEdit(bar);
    m_addText->setObjectName(QStringLiteral("todosAddText"));
    m_addText->setPlaceholderText(i18n("Add a to-do… (Enter adds it)"));
    m_addText->setAccessibleName(i18n("New to-do"));
    m_addText->setFrame(false);
    m_addText->setAttribute(Qt::WA_MacShowFocusRect, false);
    QFont font = m_addText->font();
    font.setPointSizeF(font.pointSizeF() + 1);
    m_addText->setFont(font);
    connect(m_addText, &QLineEdit::returnPressed, this, &TodosPage::addFromBar);
    connect(m_addText, &QLineEdit::textChanged, this, [this](const QString &text) { m_addButton->setEnabled(!text.trimmed().isEmpty()); });
    row->addWidget(m_addText, 1);
    const auto day = [this] { return today(); };
    m_addDate = new DatePickerButton(i18nc("@action date chip", "Date"), i18nc("@action", "No Date"),
                                     {{i18nc("@action", "Today"), day}, {i18nc("@action", "Tomorrow"), [this] { return today().addDays(1); }},
                                      {i18nc("@action", "Next Monday"), [this] { return nextMonday(today()); }}},
                                     day, bar);
    m_addDate->setObjectName(QStringLiteral("todosAddDate"));
    m_addDate->setToolTip(i18n("When it is due"));
    connect(m_addDate, &DatePickerButton::dateChosen, this, [this](const QDate &date) {
        m_addTime->setEnabled(date.isValid());
        if (!date.isValid()) m_addTime->setValue(QString());
    });
    row->addWidget(m_addDate);
    m_addTime = new TimePickerButton(bar);
    m_addTime->setObjectName(QStringLiteral("todosAddTime"));
    m_addTime->setToolTip(i18n("At what time (needs a date)"));
    m_addTime->setEnabled(false);
    row->addWidget(m_addTime);
    m_addHigh = new QToolButton(bar);
    m_addHigh->setObjectName(QStringLiteral("todosAddHigh"));
    m_addHigh->setCheckable(true);
    m_addHigh->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_addHigh->setText(i18nc("@action priority", "High"));
    m_addHigh->setToolTip(i18n("High priority"));
    row->addWidget(m_addHigh);
    m_addButton = new QPushButton(i18nc("@action", "Add"), bar);
    m_addButton->setObjectName(QStringLiteral("todosAdd"));
    m_addButton->setEnabled(false);
    m_addButton->setAutoDefault(false);
    connect(m_addButton, &QPushButton::clicked, this, &TodosPage::addFromBar);
    row->addWidget(m_addButton);
}

void TodosPage::buildDetails()
{
    m_detailStack = new QStackedWidget(this);
    m_detailStack->setObjectName(QStringLiteral("todosDetails"));
    m_detailStack->setMinimumWidth(300);
    auto *placeholder = new QLabel(i18n("Choose a to-do to see and change its date, place and more."), m_detailStack);
    placeholder->setObjectName(QStringLiteral("todosDetailsPlaceholder"));
    placeholder->setAlignment(Qt::AlignCenter);
    placeholder->setWordWrap(true);
    placeholder->setMargin(24);
    m_detailStack->addWidget(placeholder);

    auto *panel = new Card(m_detailStack);
    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(10);
    m_detailText = new QPlainTextEdit(panel);
    m_detailText->setObjectName(QStringLiteral("todosDetailText"));
    m_detailText->setPlaceholderText(i18n("Write a to-do…"));
    m_detailText->setFrameShape(QFrame::NoFrame);
    QFont font = m_detailText->font();
    font.setPointSizeF(font.pointSizeF() + 2);
    m_detailText->setFont(font);
    m_detailText->viewport()->setAutoFillBackground(false);
    m_detailText->setMinimumHeight(90);
    connect(m_detailText, &QPlainTextEdit::textChanged, this, [this] {
        if (!m_detailId.isEmpty() && m_detailText->hasFocus()) m_textTimer->start();
    });
    layout->addWidget(m_detailText, 1);
    m_detailMeta = new QLabel(panel);
    m_detailMeta->setObjectName(QStringLiteral("todosDetailMeta"));
    m_detailMeta->setWordWrap(true);
    layout->addWidget(m_detailMeta);
    m_detailAttachments = new QWidget(panel);
    m_detailAttachments->setObjectName(QStringLiteral("todosDetailAttachments"));
    auto *attachmentRows = new QVBoxLayout(m_detailAttachments);
    attachmentRows->setContentsMargins(0, 0, 0, 0);
    attachmentRows->setSpacing(4);
    m_detailAttachments->hide();
    layout->addWidget(m_detailAttachments);

    auto *form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(8);
    form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    const auto day = [this] { return today(); };
    m_detailDate = new DatePickerButton(i18nc("@action date chip", "Not set"), i18nc("@action", "No Date"),
                                        {{i18nc("@action", "Today"), day}, {i18nc("@action", "Tomorrow"), [this] { return today().addDays(1); }},
                                         {i18nc("@action", "Next Monday"), [this] { return nextMonday(today()); }}},
                                        day, panel);
    m_detailDate->setObjectName(QStringLiteral("todosDetailDate"));
    connect(m_detailDate, &DatePickerButton::dateChosen, this, [this](const QDate &date) {
        change(m_detailId, {{QStringLiteral("calendar_date"), date.isValid() ? date.toString(Qt::ISODate) : QString()}});
    });
    form->addRow(i18n("Date:"), m_detailDate);
    m_detailTime = new TimePickerButton(panel);
    m_detailTime->setObjectName(QStringLiteral("todosDetailTime"));
    connect(m_detailTime, &TimePickerButton::timeChosen, this, [this](const QString &time) { change(m_detailId, {{QStringLiteral("calendar_time"), time}}); });
    form->addRow(i18n("Time:"), m_detailTime);
    m_detailHidden = new DatePickerButton(i18nc("@action hide until", "Always shown"), i18nc("@action", "Show Now"),
                                          {{i18nc("@action", "Tomorrow"), [this] { return today().addDays(1); }},
                                           {i18nc("@action", "Next Monday"), [this] { return nextMonday(today()); }},
                                           {i18nc("@action", "In a Week"), [this] { return today().addDays(7); }}},
                                          day, panel);
    m_detailHidden->setObjectName(QStringLiteral("todosDetailHidden"));
    m_detailHidden->setPrefix(i18nc("@action hidden until a day", "Until %1"));
    m_detailHidden->setToolTip(i18n("Keep it off the list until that day"));
    connect(m_detailHidden, &DatePickerButton::dateChosen, this, [this](const QDate &date) {
        change(m_detailId, {{QStringLiteral("visible_from"), date.isValid() ? date.toString(Qt::ISODate) : QString()}});
    });
    form->addRow(i18n("Hide until:"), m_detailHidden);
    m_detailWhere = new QLineEdit(panel);
    m_detailWhere->setObjectName(QStringLiteral("todosDetailWhere"));
    m_detailWhere->setPlaceholderText(i18n("At the shop, at home, in a meeting…"));
    m_detailWhere->setClearButtonEnabled(true);
    m_detailWhere->setMinimumWidth(200);
    connect(m_detailWhere, &QLineEdit::editingFinished, this, [this] {
        if (!m_detailId.isEmpty() && m_detailWhere->text().trimmed() != m_byId.value(m_detailId).where) {
            change(m_detailId, {{QStringLiteral("check_where"), m_detailWhere->text().trimmed()}});
        }
    });
    form->addRow(i18n("Where:"), m_detailWhere);
    m_detailPriority = new QComboBox(panel);
    m_detailPriority->setObjectName(QStringLiteral("todosDetailPriority"));
    m_detailPriority->addItem(i18nc("@item priority", "Normal"), QStringLiteral("normal"));
    m_detailPriority->addItem(i18nc("@item priority", "High"), QStringLiteral("high"));
    connect(m_detailPriority, &QComboBox::activated, this, [this] {
        change(m_detailId, {{QStringLiteral("priority"), m_detailPriority->currentData().toString()}});
    });
    form->addRow(i18n("Priority:"), m_detailPriority);
    m_detailColors = new QWidget(panel);
    m_detailColors->setObjectName(QStringLiteral("todosDetailColors"));
    auto *colors = new QHBoxLayout(m_detailColors);
    colors->setContentsMargins(0, 0, 0, 0);
    colors->setSpacing(2);
    for (const QColor &color : swatches()) {
        auto *swatch = new QToolButton(m_detailColors);
        swatch->setAutoRaise(true);
        swatch->setCheckable(true);
        swatch->setIcon(QIcon(dot(color, 20, devicePixelRatioF())));
        swatch->setIconSize(QSize(20, 20));
        swatch->setProperty("todoColor", color);
        swatch->setToolTip(color.name());
        connect(swatch, &QToolButton::clicked, this, [this, color] { change(m_detailId, {{QStringLiteral("color"), Todos::colorValue(color)}}); });
        colors->addWidget(swatch);
    }
    colors->addStretch(1);
    form->addRow(i18n("Colour:"), m_detailColors);
    layout->addLayout(form);

    auto *actions = new QHBoxLayout;
    m_detailDone = new QPushButton(i18nc("@action", "Done"), panel);
    m_detailDone->setObjectName(QStringLiteral("todosDetailDone"));
    m_detailDone->setToolTip(i18n("Takes the to-do off the list (Undo brings it back)"));
    m_detailDone->setAutoDefault(false);
    connect(m_detailDone, &QPushButton::clicked, this, [this] { markDone(m_detailId); });
    actions->addWidget(m_detailDone);
    m_detailRemind = new QPushButton(i18nc("@action", "Remind Me…"), panel);
    m_detailRemind->setObjectName(QStringLiteral("todosDetailRemind"));
    m_detailRemind->setToolTip(i18n("Add a reminder for this to-do to your calendar"));
    m_detailRemind->setAutoDefault(false);
    connect(m_detailRemind, &QPushButton::clicked, this, [this] {
        const Todos::Todo todo = m_byId.value(m_detailId);
        addReminder(todo.title(), todo.dueLocal());
    });
    actions->addWidget(m_detailRemind);
    actions->addStretch(1);
    layout->addLayout(actions);
    m_detailStack->addWidget(panel);
}

void TodosPage::refreshIcons()
{
    const Colors colors(palette());
    m_reminderButton->setIcon(Icons::icon(Icons::Name::ReminderAdd, colors.text));
    m_openCalendarButton->setIcon(Icons::icon(Icons::Name::OpenExternal, colors.text));
    m_todayTitle->setIcon(Icons::icon(Icons::Name::Calendar, colors.accent));
    m_foldButton->setIcon(Icons::icon(m_todayFolded ? Icons::Name::FoldDown : Icons::Name::FoldUp, colors.text));
    m_foldButton->setToolTip(m_todayFolded ? i18n("Show today's events") : i18n("Hide today's events"));
    m_showHidden->setIcon(Icons::icon(Icons::Name::Hidden, colors.muted));
    m_detailDone->setIcon(Icons::icon(Icons::Name::Check, colors.text));
    m_detailRemind->setIcon(Icons::icon(Icons::Name::ReminderAdd, colors.text));
    m_addDate->setIcon(Icons::icon(Icons::Name::Calendar, colors.muted));
    m_addHigh->setIcon(Icons::icon(Icons::Name::Flag, colors.muted, QColor(Qt::white)));
    m_detailDate->setIcon(Icons::icon(Icons::Name::Calendar, colors.muted));
    m_detailHidden->setIcon(Icons::icon(Icons::Name::Hidden, colors.muted));
    m_addTime->setIcon(Icons::icon(Icons::Name::Clock, colors.muted));
    m_detailTime->setIcon(Icons::icon(Icons::Name::Clock, colors.muted));
    const QString chips = chipStyle(colors);
    for (QToolButton *chip : {static_cast<QToolButton *>(m_addDate), static_cast<QToolButton *>(m_addTime), m_addHigh, static_cast<QToolButton *>(m_detailDate),
                              static_cast<QToolButton *>(m_detailTime), static_cast<QToolButton *>(m_detailHidden)}) {
        chip->setStyleSheet(chips);
        chip->setIconSize(QSize(14, 14));
    }
    QPalette muted = m_detailMeta->palette();
    muted.setColor(QPalette::WindowText, colors.muted);
    m_detailMeta->setPalette(muted);
    m_empty->setPalette(muted);
}

void TodosPage::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange || event->type() == QEvent::StyleChange) {
        if (m_detailRemind) {
            refreshIcons();
            refreshToday();
        }
    }
}

void TodosPage::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    m_feed->refresh();
    refreshToday();
}

void TodosPage::activate()
{
    m_feed->refresh();
    refreshToday();
    if (!m_detailText->hasFocus()) m_addText->setFocus(Qt::OtherFocusReason);
}

void TodosPage::setProjections(const QJsonObject &projections)
{
    m_todos = Todos::fromProjections(projections);
    m_byId.clear();
    for (const Todos::Todo &todo : std::as_const(m_todos)) m_byId.insert(todo.id, todo);
    refreshList();
    refreshDetails();
    refreshToday();
}

QString TodosPage::selectedId() const
{
    return m_list->currentIndex().data(TodoIdRole).toString();
}

void TodosPage::refreshList()
{
    const QDate day = today();
    m_shownDay = day;
    const QString keep = m_detailId.isEmpty() ? selectedId() : m_detailId;
    const QString search = m_search->text().trimmed();
    int hidden = 0;
    QList<Todos::Todo> shown;
    for (const Todos::Todo &todo : std::as_const(m_todos)) {
        if (todo.hiddenOn(day)) {
            ++hidden;
            if (!m_showHidden->isChecked()) continue;
        }
        if (!search.isEmpty() && !todo.text.contains(search, Qt::CaseInsensitive) && !todo.where.contains(search, Qt::CaseInsensitive)
            && !Todos::dueLabel(todo, day).contains(search, Qt::CaseInsensitive)) {
            continue;
        }
        shown.append(todo);
    }
    const bool byDate = m_sort->currentData().toString() == QLatin1String("date");
    std::stable_sort(shown.begin(), shown.end(), [byDate](const Todos::Todo &a, const Todos::Todo &b) {
        if (byDate && a.dueDate.isValid() != b.dueDate.isValid()) return a.dueDate.isValid();
        if (byDate && a.dueDate.isValid()) {
            const QDateTime left = a.dueLocal().isValid() ? a.dueLocal() : QDateTime(a.dueLocalDate(), QTime(23, 59, 59));
            const QDateTime right = b.dueLocal().isValid() ? b.dueLocal() : QDateTime(b.dueLocalDate(), QTime(23, 59, 59));
            if (left != right) return left < right;
        }
        if (a.updated != b.updated) return a.updated > b.updated;
        return a.id > b.id;
    });
    {
        const QSignalBlocker blocker(m_list->selectionModel());
        m_model->clear();
        QModelIndex reselect;
        for (const Todos::Todo &todo : std::as_const(shown)) {
            auto *item = new QStandardItem(todo.title());
            item->setData(todo.id, TodoIdRole);
            item->setToolTip(todo.text);
            m_model->appendRow(item);
            if (todo.id == keep) reselect = item->index();
        }
        if (reselect.isValid()) m_list->setCurrentIndex(reselect);
        else m_list->clearSelection();
    }
    if (!m_byId.contains(m_detailId) || selectedId() != m_detailId) {
        m_detailId = selectedId();
        refreshDetails();
    }
    const int total = m_todos.size();
    QString summary = i18ncp("@info", "%1 to-do", "%1 to-dos", total - hidden);
    if (hidden > 0) summary = i18nc("@info to-dos, hidden ones", "%1 · %2", summary, i18ncp("@info", "%1 hidden until later", "%1 hidden until later", hidden));
    m_summary->setText(summary);
    m_showHidden->setVisible(hidden > 0 || m_showHidden->isChecked());
    m_showHidden->setText(m_showHidden->isChecked() ? i18nc("@action", "Hide Later Ones") : i18nc("@action", "Show Hidden"));
    if (shown.isEmpty()) {
        m_empty->setText(total == 0 && hidden == 0 ? i18n("No to-dos yet.\nWrite one above and press Enter.")
                         : !search.isEmpty()       ? i18n("No to-do matches “%1”.", search)
                                                   : i18n("Nothing to do today. The hidden ones come back on their day."));
    }
    m_empty->setVisible(shown.isEmpty());
    m_list->setVisible(!shown.isEmpty());
}

void TodosPage::refreshDetails()
{
    const auto found = m_byId.constFind(m_detailId);
    if (m_detailId.isEmpty() || found == m_byId.cend()) {
        m_detailStack->setCurrentIndex(0);
        return;
    }
    const Todos::Todo &todo = *found;
    m_detailStack->setCurrentIndex(1);
    // While the person types, the text stays theirs.
    if (!m_detailText->hasFocus() && !m_textTimer->isActive() && m_detailText->toPlainText() != todo.text) {
        const QSignalBlocker blocker(m_detailText);
        m_detailText->setPlainText(todo.text);
    }
    if (m_detailText->property("todoId").toString() != todo.id) {
        const QSignalBlocker blocker(m_detailText);
        m_detailText->setPlainText(todo.text);
        m_detailText->setProperty("todoId", todo.id);
    }
    const QLocale locale;
    QStringList meta;
    if (!todo.author.isEmpty()) meta << todo.author;
    if (todo.created.isValid()) meta << i18nc("@info", "added %1", locale.toString(todo.created.toLocalTime().date(), QLocale::ShortFormat));
    if (todo.updated.isValid() && todo.updated != todo.created) meta << i18nc("@info", "changed %1", ago(todo.updated));
    m_detailMeta->setText(meta.join(QStringLiteral(" · ")));
    showAttachments(todo);
    m_detailDate->setValue(todo.dueDate);
    m_detailTime->setValue(todo.dueTime);
    m_detailTime->setEnabled(todo.dueDate.isValid());
    m_detailHidden->setValue(todo.hiddenUntil);
    if (!m_detailWhere->hasFocus()) m_detailWhere->setText(todo.where);
    m_detailPriority->setCurrentIndex(todo.high ? 1 : 0);
    for (QToolButton *swatch : m_detailColors->findChildren<QToolButton *>()) {
        swatch->setChecked(!defaultColor(todo.color) && swatch->property("todoColor").value<QColor>().rgb() == todo.color.rgb());
    }
}

void TodosPage::showAttachments(const Todos::Todo &todo)
{
    const QJsonArray attachments = todo.payload.value(QStringLiteral("attachments")).toArray();
    const QByteArray shown = todo.id.toUtf8() + '\n' + QJsonDocument(attachments).toJson(QJsonDocument::Compact);
    if (m_detailAttachments->property("shown").toByteArray() == shown) return;
    m_detailAttachments->setProperty("shown", shown);
    while (QLayoutItem *item = m_detailAttachments->layout()->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    for (const QJsonValue &value : attachments) {
        const QJsonObject attachment = value.toObject();
        // The name came from another device: shown without invisible or direction-changing
        // characters, and the button says what a click does (part/noteattachment.h).
        const QString name = attachment.value(QStringLiteral("name")).toString();
        const bool opens = NoteAttachment::actionFor(name) == NoteAttachment::Action::Open;
        auto *button = new QPushButton(Icons::icon(Icons::Name::Attachment, palette().color(QPalette::WindowText)),
                                       opens ? i18n("Open %1", NoteAttachment::displayName(name)) : i18n("Show %1", NoteAttachment::displayName(name)), m_detailAttachments);
        button->setObjectName(QStringLiteral("todosDetailAttachment"));
        button->setToolTip(opens ? i18n("Download and open this attachment. Downloaded files remain available offline.")
                                 : i18n("Download this attachment and show the file in its folder. Thoughts opens only documents, pictures and text itself."));
        button->setAutoDefault(false);
        button->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        connect(button, &QPushButton::clicked, this, [this, attachment] { Q_EMIT attachmentOpenRequested(attachment); });
        m_detailAttachments->layout()->addWidget(button);
    }
    m_detailAttachments->setVisible(!attachments.isEmpty());
}

void TodosPage::selectTodo(const QString &id)
{
    if (!m_byId.contains(id)) return;
    if (m_byId.value(id).hiddenOn(today()) && !m_showHidden->isChecked()) m_showHidden->setChecked(true);
    if (!m_search->text().isEmpty()) m_search->clear();
    m_detailId = id;
    refreshList();
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const QModelIndex index = m_model->index(row, 0);
        if (index.data(TodoIdRole).toString() != id) continue;
        m_list->setCurrentIndex(index);
        m_list->scrollTo(index);
        m_list->setFocus(Qt::OtherFocusReason);
        break;
    }
    refreshDetails();
}

void TodosPage::addFromBar()
{
    const QString text = m_addText->text().trimmed();
    if (text.isEmpty()) return;
    QJsonObject values {{QStringLiteral("contents"), text}, {QStringLiteral("priority"), m_addHigh->isChecked() ? QStringLiteral("high") : QStringLiteral("normal")}};
    if (m_addDate->value().isValid()) {
        values.insert(QStringLiteral("calendar_date"), m_addDate->value().toString(Qt::ISODate));
        values.insert(QStringLiteral("calendar_time"), m_addTime->value());
    }
    m_addText->clear();
    m_addDate->setValue(QDate());
    m_addTime->setValue(QString());
    m_addTime->setEnabled(false);
    m_addHigh->setChecked(false);
    Q_EMIT createRequested(values);
}

void TodosPage::change(const QString &id, const QJsonObject &values)
{
    if (id.isEmpty() || !m_byId.contains(id)) return;
    // A copy: callers pass m_detailId, which the answer (setProjections) can move.
    const QString target = id;
    Q_EMIT changeRequested(target, values);
}

void TodosPage::saveDetailText()
{
    m_textTimer->stop();
    const QString id = m_detailText->property("todoId").toString();
    const auto found = m_byId.constFind(id);
    if (found == m_byId.cend()) return;
    const QString text = m_detailText->toPlainText();
    // A to-do keeps some text; emptying it is undone when the field is left.
    if (text.trimmed().isEmpty() || text == found->text) return;
    change(id, {{QStringLiteral("contents"), text}});
}

void TodosPage::markDone(QString id)
{
    const auto found = m_byId.constFind(id);
    if (found == m_byId.cend()) return;
    saveDetailText();
    const QString title = found->title();
    // The next card is chosen, so that several can be done one after another.
    if (selectedId() == id) {
        const int row = m_list->currentIndex().row();
        const QModelIndex next = m_model->index(row + 1 < m_model->rowCount() ? row + 1 : row - 1, 0);
        m_detailId = next.isValid() ? next.data(TodoIdRole).toString() : QString();
    }
    m_doneId = id;
    change(id, {{QStringLiteral("deleted"), true}});
    notify(i18nc("@info a to-do was marked done", "Done: “%1”", title.isEmpty() ? i18n("To-do") : title), true);
}

void TodosPage::notify(const QString &text, bool undoDone)
{
    for (QAction *action : m_notice->actions()) {
        m_notice->removeAction(action);
        action->deleteLater();
    }
    m_notice->setMessageType(KMessageWidget::Positive);
    m_notice->setText(text);
    if (undoDone) {
        auto *undo = new QAction(i18nc("@action", "Undo"), m_notice);
        undo->setObjectName(QStringLiteral("todosUndoDone"));
        const QString id = m_doneId;
        connect(undo, &QAction::triggered, this, [this, id] {
            m_notice->animatedHide();
            Q_EMIT changeRequested(id, {{QStringLiteral("deleted"), false}});
            QTimer::singleShot(0, this, [this, id] { selectTodo(id); });
        });
        m_notice->addAction(undo);
    }
    m_notice->animatedShow();
    QTimer::singleShot(12000, m_notice, [notice = QPointer<KMessageWidget>(m_notice), text] {
        if (notice && notice->text() == text) notice->animatedHide();
    });
}

void TodosPage::showProblem(const QString &message)
{
    for (QAction *action : m_notice->actions()) {
        m_notice->removeAction(action);
        action->deleteLater();
    }
    m_notice->setMessageType(KMessageWidget::Error);
    m_notice->setText(message);
    m_notice->animatedShow();
}

QSet<QString> TodosPage::shownCalendarIds() const
{
    const QStringList hidden = settings().readEntry("HiddenCalendars", QStringList());
    QSet<QString> ids;
    for (const TodayCalendar::Calendar &calendar : m_calendar->calendars()) {
        if (!hidden.contains(calendar.id)) ids.insert(calendar.id);
    }
    return ids;
}

void TodosPage::refreshToday()
{
    if (!m_todayRows) return;
    const QDate day = today();
    const Colors colors(palette());
    const QLocale locale;
    QList<Todos::CalendarEvent> events;
    if (m_calendar->access() == TodayCalendar::Access::Granted) {
        const QSet<QString> shown = shownCalendarIds();
        if (!shown.isEmpty()) events += m_calendar->eventsOn(day, shown);
    }
    events += m_feed->eventsOn(day);
    const QList<Todos::TodayItem> items = Todos::todayItems(events, m_todos, day);
    int eventCount = 0;
    int todoCount = 0;
    for (const Todos::TodayItem &item : items) (item.kind == Todos::TodayItem::Todo ? todoCount : eventCount)++;

    QString title = i18nc("@title today's date", "Today · %1", locale.toString(day, QStringLiteral("dddd d MMMM")));
    if (m_todayFolded) {
        QStringList parts {i18nc("@title", "Today")};
        parts << (eventCount ? i18ncp("@info", "%1 event", "%1 events", eventCount) : i18nc("@info", "no events"));
        if (todoCount) parts << i18ncp("@info", "%1 to-do", "%1 to-dos", todoCount);
        title = parts.join(QStringLiteral(" · "));
    }
    m_todayTitle->setText(title);
    m_todayBody->setVisible(!m_todayFolded);

    while (QLayoutItem *child = m_todayRows->takeAt(0)) {
        if (child->widget()) child->widget()->deleteLater();
        delete child;
    }
    if (m_todayFolded) return;
    const qreal ratio = devicePixelRatioF();
    const int limit = m_todayExpanded ? int(items.size()) : MaximumTodayRows;
    for (int i = 0; i < items.size() && i < limit; ++i) {
        const Todos::TodayItem &item = items.at(i);
        QPixmap icon;
        if (item.kind == Todos::TodayItem::Todo) icon = Icons::pixmap(Icons::Name::TodayTodo, colors.accent, 16, ratio);
        else if (item.kind == Todos::TodayItem::Reminder) icon = Icons::pixmap(Icons::Name::Reminder, colors.muted, 16, ratio);
        else icon = dot(item.event.color.isValid() ? item.event.color : colors.accent, 16, ratio);
        const QString tooltip = item.kind == Todos::TodayItem::Todo ? i18n("To-do: show it in the list") : item.event.calendarTitle;
        auto *row = new TodayRow(icon, item.time, item.title, item.detail, tooltip, m_todayBody);
        row->setObjectName(QStringLiteral("todosTodayRow"));
        const Todos::TodayItem copy = item;
        row->clicked = [this, copy] {
            if (copy.kind == Todos::TodayItem::Todo) {
                selectTodo(copy.todoId);
            } else if (copy.event.calendarId.startsWith(QLatin1String("http"))) {
                openCalendarDay();
            } else {
                m_calendar->openEvent(copy.event);
            }
        };
        m_todayRows->addWidget(row);
    }
    const auto addLink = [this, &colors](const QString &text, const QString &name, bool accent, std::function<void()> action) {
        auto *link = new QToolButton(m_todayBody);
        link->setObjectName(name);
        link->setAutoRaise(true);
        link->setText(text);
        link->setCursor(Qt::PointingHandCursor);
        QPalette palette = link->palette();
        palette.setColor(QPalette::ButtonText, accent ? colors.accent : colors.muted);
        link->setPalette(palette);
        connect(link, &QToolButton::clicked, this, std::move(action));
        m_todayRows->addWidget(link, 0, Qt::AlignLeft);
    };
    if (items.size() > limit) {
        addLink(i18ncp("@action", "%1 more…", "%1 more…", int(items.size()) - limit), QStringLiteral("todosTodayMore"), true, [this] {
            m_todayExpanded = true;
            refreshToday();
        });
    }
    switch (m_calendar->access()) {
    case TodayCalendar::Access::NotDetermined:
        addLink(i18n("Show today's events from your calendar"), QStringLiteral("todosCalendarAccess"), true, [this] { m_calendar->requestAccess(); });
        break;
    case TodayCalendar::Access::Denied:
        addLink(i18n("Thoughts may not read your calendars: allow it in System Settings"), QStringLiteral("todosCalendarAccess"), true,
                [this] { m_calendar->openAccessSettings(); });
        break;
    case TodayCalendar::Access::Unavailable:
        if (m_feed->addresses().isEmpty()) {
            addLink(i18n("Show events from your Google Calendar…"), QStringLiteral("todosCalendarAddress"), true, [this] { editCalendarAddresses(); });
        }
        break;
    case TodayCalendar::Access::Granted:
        break;
    }
    if (!m_feed->problem().isEmpty()) {
        auto *problem = new QLabel(i18n("Calendar address: %1", m_feed->problem()), m_todayBody);
        problem->setWordWrap(true);
        QPalette palette = problem->palette();
        palette.setColor(QPalette::WindowText, colors.red);
        problem->setPalette(palette);
        m_todayRows->addWidget(problem);
    }
    if (items.isEmpty()) {
        auto *nothing = new QLabel(i18n("Nothing in your calendar today"), m_todayBody);
        nothing->setObjectName(QStringLiteral("todosTodayNothing"));
        nothing->setContentsMargins(8, 4, 0, 2);
        QPalette palette = nothing->palette();
        palette.setColor(QPalette::WindowText, colors.muted);
        nothing->setPalette(palette);
        m_todayRows->addWidget(nothing);
    }
}

void TodosPage::showCalendarsMenu()
{
    QMenu *menu = m_todayTitle->menu();
    menu->clear();
    const QStringList hidden = settings().readEntry("HiddenCalendars", QStringList());
    switch (m_calendar->access()) {
    case TodayCalendar::Access::Granted: {
        menu->addSection(i18n("Calendars to show"));
        QList<TodayCalendar::Calendar> calendars = m_calendar->calendars();
        std::sort(calendars.begin(), calendars.end(), [](const auto &a, const auto &b) {
            return a.source != b.source ? a.source.localeAwareCompare(b.source) < 0 : a.title.localeAwareCompare(b.title) < 0;
        });
        for (const TodayCalendar::Calendar &calendar : std::as_const(calendars)) {
            const QString name = calendar.source.isEmpty() ? calendar.title : i18nc("@item calendar (account)", "%1 (%2)", calendar.title, calendar.source);
            QAction *action = menu->addAction(QIcon(dot(calendar.color, 16, devicePixelRatioF())), name);
            action->setCheckable(true);
            action->setChecked(!hidden.contains(calendar.id));
            const QString id = calendar.id;
            connect(action, &QAction::toggled, this, [this, id](bool shown) {
                QStringList ids = settings().readEntry("HiddenCalendars", QStringList());
                ids.removeAll(id);
                if (!shown) ids.append(id);
                KConfigGroup group = settings();
                group.writeEntry("HiddenCalendars", ids);
                refreshToday();
            });
        }
        break;
    }
    case TodayCalendar::Access::NotDetermined:
        menu->addAction(i18n("Show Events From This Computer's Calendars"), this, [this] { m_calendar->requestAccess(); });
        break;
    case TodayCalendar::Access::Denied:
        menu->addAction(i18n("Allow Thoughts to Read Your Calendars…"), this, [this] { m_calendar->openAccessSettings(); });
        break;
    case TodayCalendar::Access::Unavailable:
        break;
    }
    menu->addSeparator();
    const int addresses = m_feed->addresses().size();
    menu->addAction(addresses ? i18np("Calendar Address (%1)…", "Calendar Addresses (%1)…", addresses) : i18n("Add a Calendar Address…"), this, &TodosPage::editCalendarAddresses);
}

void TodosPage::editCalendarAddresses()
{
#ifdef Q_OS_MACOS
    const QString store = i18n("They are kept in the Keychain.");
#else
    const QString store = i18n("They are kept in Windows' Credential Manager.");
#endif
    bool accepted = false;
    const QString text = QInputDialog::getMultiLineText(
        this, i18nc("@title:window", "Calendar Addresses"),
        i18n("Paste the secret iCal address of each calendar to show, one per line.\n"
             "In Google Calendar: Settings › choose the calendar › “Secret address in iCal format”.\n%1",
             store),
        m_feed->addresses().join(QLatin1Char('\n')), &accepted);
    if (!accepted) return;
    QString error;
    if (!m_feed->setAddresses(text.split(QLatin1Char('\n'), Qt::SkipEmptyParts), &error)) {
        QMessageBox::warning(this, i18nc("@title:window", "Calendar Addresses"), error);
        return;
    }
    refreshToday();
}

void TodosPage::openCalendarDay()
{
    const QDate day = today();
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://calendar.google.com/calendar/r/day/%1/%2/%3").arg(day.year()).arg(day.month()).arg(day.day())));
}

void TodosPage::addReminder(const QString &title, const QDateTime &at)
{
    QDateTime when = at;
    if (!when.isValid() || when < QDateTime::currentDateTime()) {
        // The next full hour, or tomorrow morning late in the evening.
        const QDateTime now = QDateTime::currentDateTime();
        when = QDateTime(now.date(), QTime(now.time().hour(), 0)).addSecs(3600);
        if (when.time().hour() >= 22 || when.date() != now.date()) when = QDateTime(now.date().addDays(1), QTime(8, 0));
    }
    const QList<TodayCalendar::Calendar> calendars = m_calendar->access() == TodayCalendar::Access::Granted ? m_calendar->calendars() : QList<TodayCalendar::Calendar>();
    ReminderDialog dialog(calendars, title, when, settings().readEntry("ReminderCalendar", QString()), this);
    if (dialog.exec() != QDialog::Accepted) return;
    const TodayCalendar::Reminder reminder = dialog.reminder();
    if (!reminder.calendarId.isEmpty()) {
        KConfigGroup group = settings();
        group.writeEntry("ReminderCalendar", reminder.calendarId);
    }
    if (m_calendar->access() == TodayCalendar::Access::NotDetermined) {
        // Asked first; the reminder is saved when the answer comes (calendar or Google Calendar).
        m_pendingReminder = reminder;
        m_calendar->requestAccess();
        return;
    }
    saveReminder(reminder);
}

void TodosPage::saveReminder(const TodayCalendar::Reminder &reminder)
{
    if (m_calendar->access() != TodayCalendar::Access::Granted) {
        openGoogleReminder(reminder);
        return;
    }
    QString error;
    if (!m_calendar->addReminder(reminder, &error)) {
        showProblem(i18n("The reminder was not saved: %1", error));
        return;
    }
    QString calendarTitle;
    for (const TodayCalendar::Calendar &calendar : m_calendar->calendars()) {
        if (calendar.id == reminder.calendarId) calendarTitle = calendar.title;
    }
    const QLocale locale;
    const QString date = locale.toString(reminder.at.date(), QLocale::ShortFormat);
    const QString time = locale.toString(reminder.at.time(), QStringLiteral("HH:mm"));
    notify(calendarTitle.isEmpty() ? i18n("Reminder saved: %1 at %2.", date, time) : i18n("Reminder saved: %1 at %2, in %3.", date, time, calendarTitle), false);
    refreshToday();
}

void TodosPage::openGoogleReminder(const TodayCalendar::Reminder &reminder)
{
    const QString at = reminder.at.toString(QStringLiteral("yyyyMMdd'T'HHmmss"));
    QString query = QStringLiteral("action=TEMPLATE&text=%1&dates=%2/%2&ctz=%3&details=%4")
                        .arg(QString::fromUtf8(QUrl::toPercentEncoding(reminder.title)), at, QString::fromUtf8(QUrl::toPercentEncoding(QString::fromUtf8(QTimeZone::systemTimeZoneId()))),
                             QString::fromUtf8(QUrl::toPercentEncoding(QStringLiteral("Reminder from Thoughts"))));
    const QString rule = Todos::repeatRule(reminder.repeat, reminder.at.date());
    if (!rule.isEmpty()) query += QStringLiteral("&recur=") + QString::fromUtf8(QUrl::toPercentEncoding(QStringLiteral("RRULE:") + rule));
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://calendar.google.com/calendar/render?") + query, QUrl::StrictMode));
    notify(i18n("Google Calendar opens with the reminder filled in: check it and click Save there."), false);
}

#include "todospage.moc"
