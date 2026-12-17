// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "todaycalendar.h"
#include "todos.h"

#include <QDate>
#include <QHash>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QWidget>

#include <optional>

class KMessageWidget;
class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListView;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QStandardItemModel;
class QTimer;
class QToolButton;
class QVBoxLayout;

namespace Thoughts
{
class CalendarAddressFeed;
class DatePickerButton;
class TimePickerButton;
class TodoCardDelegate;

/**
 * The Library window's To-dos tab, as the phone's: a Today card (the day's calendar entries,
 * reminders and the to-dos due), a box to add a to-do with its date, the to-dos as cards with a
 * circle to mark one done, and the chosen to-do's details. It only shows and asks: the overview
 * turns createRequested and changeRequested into logical comments and gives the result back
 * through setProjections.
 */
class TodosPage : public QWidget
{
    Q_OBJECT
public:
    TodosPage(TodayCalendar *calendar, CalendarAddressFeed *feed, QWidget *parent = nullptr);
    ~TodosPage() override;

    // The logical comments (keys "logical_comment\ncomments\n<id>"); the to-dos among them are shown.
    void setProjections(const QJsonObject &projections);
    void selectTodo(const QString &id);
    // A change that could not be saved.
    void showProblem(const QString &message);
    // The tab came forward: the calendar is read again and the add box takes the keyboard.
    void activate();
    // Tests: the day the page takes as today.
    void setToday(const QDate &today);

    // Opens Add Reminder (with @p title and @p at filled in when given).
    void addReminder(const QString &title = QString(), const QDateTime &at = QDateTime());

Q_SIGNALS:
    // A new to-do with these payload keys (contents, calendar_date, calendar_time, priority).
    void createRequested(const QJsonObject &values);
    // Payload keys of to-do @p id to change; "deleted" true marks it done, false brings it back.
    void changeRequested(const QString &id, const QJsonObject &values);
    // One of a to-do's attachments (a picture from the phone, a file): its payload entry.
    void attachmentOpenRequested(const QJsonObject &attachment);

protected:
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;

private:
    QDate today() const;
    void buildTodayCard();
    void buildAddBar();
    void buildDetails();
    void refreshIcons();
    void refreshList();
    void refreshToday();
    void refreshDetails();
    void showAttachments(const Todos::Todo &todo);
    void addFromBar();
    void markDone(QString id); // By value: callers pass the selection, which this moves on.
    void change(const QString &id, const QJsonObject &values);
    void saveDetailText();
    QString selectedId() const;
    void showCalendarsMenu();
    void editCalendarAddresses();
    void openCalendarDay();
    QSet<QString> shownCalendarIds() const;
    void saveReminder(const TodayCalendar::Reminder &reminder);
    void openGoogleReminder(const TodayCalendar::Reminder &reminder);
    void notify(const QString &text, bool undoDone);

    TodayCalendar *m_calendar;
    CalendarAddressFeed *m_feed;
    QDate m_testToday;
    QDate m_shownDay;
    QList<Todos::Todo> m_todos;
    QHash<QString, Todos::Todo> m_byId;
    QString m_detailId;
    bool m_todayFolded = false;
    bool m_todayExpanded = false;
    QString m_doneId;
    std::optional<TodayCalendar::Reminder> m_pendingReminder;

    // Today card.
    QFrame *m_todayCard = nullptr;
    QToolButton *m_todayTitle = nullptr;
    QToolButton *m_reminderButton = nullptr;
    QToolButton *m_openCalendarButton = nullptr;
    QToolButton *m_foldButton = nullptr;
    QWidget *m_todayBody = nullptr;
    QVBoxLayout *m_todayRows = nullptr;
    // Add bar.
    QLineEdit *m_addText = nullptr;
    DatePickerButton *m_addDate = nullptr;
    TimePickerButton *m_addTime = nullptr;
    QToolButton *m_addHigh = nullptr;
    QPushButton *m_addButton = nullptr;
    // List.
    QLabel *m_summary = nullptr;
    QToolButton *m_showHidden = nullptr;
    QComboBox *m_sort = nullptr;
    QLineEdit *m_search = nullptr;
    QListView *m_list = nullptr;
    QStandardItemModel *m_model = nullptr;
    TodoCardDelegate *m_delegate = nullptr;
    QLabel *m_empty = nullptr;
    KMessageWidget *m_notice = nullptr;
    // Details.
    QStackedWidget *m_detailStack = nullptr;
    QLabel *m_detailMeta = nullptr;
    QWidget *m_detailAttachments = nullptr;
    QPlainTextEdit *m_detailText = nullptr;
    DatePickerButton *m_detailDate = nullptr;
    TimePickerButton *m_detailTime = nullptr;
    DatePickerButton *m_detailHidden = nullptr;
    QLineEdit *m_detailWhere = nullptr;
    QComboBox *m_detailPriority = nullptr;
    QWidget *m_detailColors = nullptr;
    QPushButton *m_detailDone = nullptr;
    QPushButton *m_detailRemind = nullptr;
    QTimer *m_textTimer = nullptr;
    QTimer *m_clock = nullptr;
};
}
