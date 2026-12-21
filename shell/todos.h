// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QColor>
#include <QDate>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>

/**
 * To-dos as the phone keeps them: logical comments of subtype "Note" that are not diary entries.
 *
 * The keys are the phone's (NoteDetails, NotePayload): contents, calendar_date (YYYY-MM-DD),
 * calendar_time (HH:mm, only with a date), calendar_zone_id (the zone the date was set in),
 * visible_from (hidden from the list until that day), check_where, priority (normal or high) and
 * color ([r, g, b, a] from 0 to 1). A to-do that is done is deleted, as on the phone.
 */
namespace Thoughts::Todos
{
struct Todo {
    QString id;
    qint64 revision = 0;
    QString text;
    QDate dueDate;
    QString dueTime; // "HH:mm" or empty
    QString dueZone;
    QDate hiddenUntil;
    QString where;
    bool high = false;
    QColor color; // invalid when the to-do has none
    QString author;
    QDateTime created;
    QDateTime updated;
    QJsonObject payload;

    QString title() const; // The first line of the text.
    bool hiddenOn(const QDate &today) const;
    // When it is due on this computer's clock: a time set in another zone is moved to this one.
    QDateTime dueLocal() const;
    QDate dueLocalDate() const;
};

// Every to-do of the projections (keys "logical_comment\ncomments\n<id>"), deleted ones left out.
QList<Todo> fromProjections(const QJsonObject &projections);
Todo fromPayload(const QJsonObject &payload);
bool isTodo(const QJsonObject &payload);

/**
 * @p previous with @p values (payload keys; "deleted" true marks it done, false brings it back) as
 * the next revision. As on the phone: without a date there is no time or zone, and a date keeps
 * the zone it was first set in (@p zoneId otherwise). Empty when @p values would change nothing.
 */
QJsonObject changed(const QJsonObject &previous, const QJsonObject &values, const QString &originId, const QDateTime &now, const QString &zoneId);
// A new to-do: @p blank (CommentsOverview::standaloneNotePayload) with @p values, as the phone writes one.
QJsonObject created(const QJsonObject &blank, const QJsonObject &values, const QString &zoneId);

QJsonValue colorValue(const QColor &color);
QColor colorFrom(const QJsonValue &value);

enum class Due { None, Overdue, Today, Tomorrow, Later };
Due dueState(const Todo &todo, const QDate &today);
// "Today · 09:00", "Tomorrow", "Wed 24 Dec", "Wed 24 Dec 2027 · 18:30", "Since Thu 11 Dec".
QString dueLabel(const Todo &todo, const QDate &today);
QString shortDate(const QDate &date, const QDate &today);

// A calendar entry of today, from the system calendar or a calendar address.
struct CalendarEvent {
    QString id;
    QString title;
    QString notes;
    QString calendarId;
    QString calendarTitle;
    QColor color;
    QDateTime start;
    QDateTime end;
    bool allDay = false;
    QString openUrl; // Where a click opens it; empty: the calendar of that day.
};

// The phone writes these into the calendar: a reminder ("Reminder from Thoughts…") and a copy of a
// dated to-do ("thoughts-todo:<id>", which the card leaves out because it lists the to-do itself).
bool isReminder(const CalendarEvent &event);
bool isTodoCopy(const CalendarEvent &event);

struct TodayItem {
    enum Kind { Event, Reminder, Todo };
    Kind kind = Event;
    QString time; // "09:00", "09:00–10:00", "All day" or empty
    QString title;
    QString detail; // "since Thu 11 Dec" for an overdue to-do
    QString todoId;
    CalendarEvent event;
    int minute = -1; // Minutes after midnight; -1 for all-day entries and untimed to-dos.
};

/**
 * Today's card, in the phone's order (TodayTodos.todayItems): all-day events, then to-dos without a
 * time and overdue ones, then events, reminders and timed to-dos by the minute. Hidden to-dos are
 * left out.
 */
QList<TodayItem> todayItems(const QList<CalendarEvent> &events, const QList<Todo> &todos, const QDate &today);

// Repeat rules of Add Reminder, as on the phone.
enum class Repeat { None, Daily, Weekdays, Weekly, Monthly };
QString repeatRule(Repeat repeat, const QDate &start); // "FREQ=WEEKLY;BYDAY=WE" or empty
QString repeatLabel(Repeat repeat, const QDate &start);
}
