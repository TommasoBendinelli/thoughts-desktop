// SPDX-License-Identifier: GPL-2.0-or-later
#include "todos.h"

#include <KLocalizedString>

#include <QJsonArray>
#include <QLocale>
#include <QTime>
#include <QTimeZone>

#include <algorithm>

namespace
{
const QString commentPrefix = QStringLiteral("logical_comment\ncomments\n");
const QString reminderMarker = QStringLiteral("Reminder from Thoughts");
const QString todoCopyMarker = QStringLiteral("thoughts-todo:");

QString text(const QJsonObject &payload, const QString &key)
{
    return payload.value(key).toString();
}

QTime minuteTime(const QString &value)
{
    return QTime::fromString(value, QStringLiteral("HH:mm"));
}
}

QString Thoughts::Todos::Todo::title() const
{
    return text.section(QLatin1Char('\n'), 0, 0).trimmed();
}

bool Thoughts::Todos::Todo::hiddenOn(const QDate &today) const
{
    return hiddenUntil.isValid() && hiddenUntil > today;
}

QDateTime Thoughts::Todos::Todo::dueLocal() const
{
    const QTime time = minuteTime(dueTime);
    if (!dueDate.isValid() || !time.isValid()) return {};
    const QTimeZone zone(dueZone.toUtf8());
    const QDateTime there = zone.isValid() ? QDateTime(dueDate, time, zone) : QDateTime(dueDate, time);
    return there.toLocalTime();
}

QDate Thoughts::Todos::Todo::dueLocalDate() const
{
    const QDateTime local = dueLocal();
    return local.isValid() ? local.date() : dueDate;
}

bool Thoughts::Todos::isTodo(const QJsonObject &payload)
{
    return text(payload, QStringLiteral("subtype")) == QLatin1String("Note") && !payload.value(QStringLiteral("deleted")).toBool()
        && text(payload, QStringLiteral("parent_id")).isEmpty() && text(payload, QStringLiteral("entry_kind")) != QLatin1String("diary");
}

Thoughts::Todos::Todo Thoughts::Todos::fromPayload(const QJsonObject &payload)
{
    Todo todo;
    todo.id = text(payload, QStringLiteral("comment_id"));
    todo.revision = payload.value(QStringLiteral("revision")).toInteger();
    todo.text = text(payload, QStringLiteral("contents"));
    todo.dueDate = QDate::fromString(text(payload, QStringLiteral("calendar_date")), Qt::ISODate);
    todo.dueTime = todo.dueDate.isValid() && minuteTime(text(payload, QStringLiteral("calendar_time"))).isValid() ? text(payload, QStringLiteral("calendar_time")) : QString();
    todo.dueZone = text(payload, QStringLiteral("calendar_zone_id"));
    todo.hiddenUntil = QDate::fromString(text(payload, QStringLiteral("visible_from")), Qt::ISODate);
    todo.where = text(payload, QStringLiteral("check_where")).trimmed();
    todo.high = text(payload, QStringLiteral("priority")).compare(QLatin1String("high"), Qt::CaseInsensitive) == 0;
    todo.color = colorFrom(payload.value(QStringLiteral("color")));
    todo.author = text(payload, QStringLiteral("author"));
    todo.created = QDateTime::fromString(text(payload, QStringLiteral("created_at")), Qt::ISODateWithMs);
    todo.updated = QDateTime::fromString(text(payload, QStringLiteral("updated_at")), Qt::ISODateWithMs);
    if (!todo.updated.isValid()) todo.updated = todo.created;
    todo.payload = payload;
    return todo;
}

QList<Thoughts::Todos::Todo> Thoughts::Todos::fromProjections(const QJsonObject &projections)
{
    QList<Todo> todos;
    for (auto it = projections.begin(); it != projections.end(); ++it) {
        if (!it.key().startsWith(commentPrefix)) continue;
        const QJsonObject payload = it.value().toObject();
        if (isTodo(payload) && !text(payload, QStringLiteral("comment_id")).isEmpty()) todos.append(fromPayload(payload));
    }
    return todos;
}

namespace
{
// What every saved to-do looks like (NoteDetails.applyTo and the to-do editor): without a date
// there is no time or zone, a date keeps its zone, and a note belongs to no project or source.
void normalize(QJsonObject *payload, const QString &zoneId)
{
    for (const QString &key : {QStringLiteral("check_where"), QStringLiteral("visible_from")}) {
        if (!payload->value(key).isString()) payload->insert(key, QString());
    }
    if (text(*payload, QStringLiteral("calendar_date")).isEmpty()) {
        payload->insert(QStringLiteral("calendar_date"), QString());
        payload->insert(QStringLiteral("calendar_time"), QString());
        payload->insert(QStringLiteral("calendar_zone_id"), QString());
    } else if (text(*payload, QStringLiteral("calendar_zone_id")).isEmpty()) {
        payload->insert(QStringLiteral("calendar_zone_id"), zoneId);
    }
    // A done to-do is deleted, as the phone's Delete does; Undo brings it back.
    if (payload->value(QStringLiteral("deleted")).toBool()) payload->insert(QStringLiteral("deletion_reason"), QStringLiteral("user_deleted"));
    else payload->remove(QStringLiteral("deletion_reason"));
    payload->insert(QStringLiteral("project"), QJsonValue(QJsonValue::Null));
    for (const QString &key : {QStringLiteral("project_name"), QStringLiteral("locations"), QStringLiteral("source_file"), QStringLiteral("source_line"), QStringLiteral("source_sha256")}) {
        payload->remove(key);
    }
}
}

QJsonObject Thoughts::Todos::changed(const QJsonObject &previous, const QJsonObject &values, const QString &originId, const QDateTime &now, const QString &zoneId)
{
    if (previous.value(QStringLiteral("schema_version")).toInt() != 1 || text(previous, QStringLiteral("comment_id")).isEmpty()) return {};
    QJsonObject before = previous;
    normalize(&before, zoneId);
    QJsonObject payload = previous;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it.value().isNull() || it.value().isUndefined()) payload.remove(it.key());
        else payload.insert(it.key(), it.value());
    }
    normalize(&payload, zoneId);
    if (payload == before) return {};
    payload.insert(QStringLiteral("revision"), previous.value(QStringLiteral("revision")).toInteger() + 1);
    payload.insert(QStringLiteral("updated_at"), now.toUTC().toString(Qt::ISODateWithMs));
    payload.insert(QStringLiteral("origin_id"), originId);
    return payload;
}

QJsonObject Thoughts::Todos::created(const QJsonObject &blank, const QJsonObject &values, const QString &zoneId)
{
    QJsonObject payload = blank;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it.key() != QLatin1String("deleted") && !it.value().isNull() && !it.value().isUndefined()) payload.insert(it.key(), it.value());
    }
    normalize(&payload, zoneId);
    return payload;
}

QJsonValue Thoughts::Todos::colorValue(const QColor &color)
{
    if (!color.isValid()) return QJsonValue(QJsonValue::Null);
    return QJsonArray {color.redF(), color.greenF(), color.blueF(), color.alphaF()};
}

QColor Thoughts::Todos::colorFrom(const QJsonValue &value)
{
    const QJsonArray parts = value.toArray();
    if (parts.size() < 3) return {};
    QColor color;
    color.setRgbF(qBound(0.0, parts.at(0).toDouble(), 1.0), qBound(0.0, parts.at(1).toDouble(), 1.0), qBound(0.0, parts.at(2).toDouble(), 1.0),
                  parts.size() > 3 ? qBound(0.0, parts.at(3).toDouble(1.0), 1.0) : 1.0);
    return color;
}

Thoughts::Todos::Due Thoughts::Todos::dueState(const Todo &todo, const QDate &today)
{
    const QDate date = todo.dueLocalDate();
    if (!date.isValid()) return Due::None;
    if (date < today) return Due::Overdue;
    if (date == today) {
        const QDateTime at = todo.dueLocal();
        return at.isValid() && at < QDateTime::currentDateTime().addSecs(-60) ? Due::Overdue : Due::Today;
    }
    if (date == today.addDays(1)) return Due::Tomorrow;
    return Due::Later;
}

QString Thoughts::Todos::shortDate(const QDate &date, const QDate &today)
{
    const QLocale locale;
    if (date.year() == today.year()) return locale.toString(date, QStringLiteral("ddd d MMM"));
    return locale.toString(date, QStringLiteral("ddd d MMM yyyy"));
}

QString Thoughts::Todos::dueLabel(const Todo &todo, const QDate &today)
{
    const QDate date = todo.dueLocalDate();
    if (!date.isValid()) return {};
    const QDateTime at = todo.dueLocal();
    const QString time = at.isValid() ? QLocale().toString(at.time(), QStringLiteral("HH:mm")) : QString();
    QString day;
    if (date < today) day = i18nc("@info a to-do whose date has passed", "Since %1", shortDate(date, today));
    else if (date == today) day = i18nc("@info due date", "Today");
    else if (date == today.addDays(1)) day = i18nc("@info due date", "Tomorrow");
    else day = shortDate(date, today);
    return time.isEmpty() ? day : i18nc("@info due date and time", "%1 · %2", day, time);
}

bool Thoughts::Todos::isReminder(const CalendarEvent &event)
{
    return event.notes.trimmed().startsWith(reminderMarker);
}

bool Thoughts::Todos::isTodoCopy(const CalendarEvent &event)
{
    return event.notes.contains(todoCopyMarker);
}

QList<Thoughts::Todos::TodayItem> Thoughts::Todos::todayItems(const QList<CalendarEvent> &events, const QList<Todo> &todos, const QDate &today)
{
    QList<TodayItem> allDay;
    QList<TodayItem> untimed;
    QList<TodayItem> timed;
    const QLocale locale;
    const QDateTime dayStart(today, QTime(0, 0));
    for (const CalendarEvent &event : events) {
        if (isTodoCopy(event)) continue;
        TodayItem item;
        item.kind = isReminder(event) ? TodayItem::Reminder : TodayItem::Event;
        item.title = event.title.trimmed().isEmpty() ? i18n("(No title)") : event.title.trimmed();
        item.event = event;
        const QDateTime start = event.start.toLocalTime();
        if (event.allDay) {
            item.time = i18nc("@info calendar entry lasting the whole day", "All day");
            allDay.append(item);
            continue;
        }
        // An entry that started before today counts from midnight.
        item.minute = start < dayStart ? 0 : start.time().hour() * 60 + start.time().minute();
        const QString from = locale.toString(start.time(), QStringLiteral("HH:mm"));
        const QDateTime end = event.end.toLocalTime();
        item.time = item.kind == TodayItem::Reminder || !end.isValid() || end <= start ? from
                                                                                       : i18nc("@info time range", "%1–%2", from, locale.toString(end.time(), QStringLiteral("HH:mm")));
        timed.append(item);
    }
    for (const Todo &todo : todos) {
        if (todo.hiddenOn(today)) continue;
        const QDate date = todo.dueLocalDate();
        if (!date.isValid() || date > today) continue;
        TodayItem item;
        item.kind = TodayItem::Todo;
        item.title = todo.title().isEmpty() ? i18n("To-do") : todo.title();
        item.todoId = todo.id;
        const QDateTime at = todo.dueLocal();
        if (date < today) {
            item.detail = i18nc("@info overdue to-do", "since %1", shortDate(date, today));
            untimed.append(item);
        } else if (at.isValid()) {
            item.minute = at.time().hour() * 60 + at.time().minute();
            item.time = locale.toString(at.time(), QStringLiteral("HH:mm"));
            timed.append(item);
        } else {
            untimed.append(item);
        }
    }
    std::stable_sort(allDay.begin(), allDay.end(), [](const TodayItem &a, const TodayItem &b) { return a.title.localeAwareCompare(b.title) < 0; });
    std::stable_sort(timed.begin(), timed.end(), [](const TodayItem &a, const TodayItem &b) { return a.minute < b.minute; });
    return allDay + untimed + timed;
}

QString Thoughts::Todos::repeatRule(Repeat repeat, const QDate &start)
{
    static const char *const days[] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
    switch (repeat) {
    case Repeat::None:
        return {};
    case Repeat::Daily:
        return QStringLiteral("FREQ=DAILY");
    case Repeat::Weekdays:
        return QStringLiteral("FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR");
    case Repeat::Weekly:
        return QStringLiteral("FREQ=WEEKLY;BYDAY=%1").arg(QLatin1String(days[qBound(1, start.dayOfWeek(), 7) - 1]));
    case Repeat::Monthly:
        return QStringLiteral("FREQ=MONTHLY;BYMONTHDAY=%1").arg(start.day());
    }
    return {};
}

QString Thoughts::Todos::repeatLabel(Repeat repeat, const QDate &start)
{
    switch (repeat) {
    case Repeat::None:
        return i18n("Does not repeat");
    case Repeat::Daily:
        return i18n("Every day");
    case Repeat::Weekdays:
        return i18n("Every weekday (Mon–Fri)");
    case Repeat::Weekly:
        return i18n("Every week on %1", QLocale().dayName(start.dayOfWeek()));
    case Repeat::Monthly:
        return i18n("Every month on day %1", start.day());
    }
    return {};
}
