// SPDX-License-Identifier: GPL-2.0-or-later
#include "todaycalendar.h"

#include <KLocalizedString>

Thoughts::TodayCalendar::TodayCalendar(QObject *parent)
    : QObject(parent)
{
}

Thoughts::TodayCalendar::Access Thoughts::TodayCalendar::access() const
{
    return Access::Unavailable;
}

void Thoughts::TodayCalendar::requestAccess()
{
}

QList<Thoughts::TodayCalendar::Calendar> Thoughts::TodayCalendar::calendars() const
{
    return {};
}

QList<Thoughts::Todos::CalendarEvent> Thoughts::TodayCalendar::eventsOn(const QDate &, const QSet<QString> &) const
{
    return {};
}

bool Thoughts::TodayCalendar::addReminder(const Reminder &, QString *error)
{
    if (error) *error = i18n("This computer has no calendar Thoughts can write to.");
    return false;
}

void Thoughts::TodayCalendar::openEvent(const Todos::CalendarEvent &)
{
}

void Thoughts::TodayCalendar::openAccessSettings()
{
}

namespace
{
std::function<Thoughts::TodayCalendar *(QObject *)> &factory()
{
    static std::function<Thoughts::TodayCalendar *(QObject *)> registered;
    return registered;
}
}

Thoughts::TodayCalendar *Thoughts::TodayCalendar::create(QObject *parent)
{
    return factory() ? factory()(parent) : new TodayCalendar(parent);
}

void Thoughts::TodayCalendar::setFactory(std::function<TodayCalendar *(QObject *)> made)
{
    factory() = std::move(made);
}
