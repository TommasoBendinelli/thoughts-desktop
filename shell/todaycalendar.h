// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "todos.h"

#include <QColor>
#include <QDate>
#include <QDateTime>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>

namespace Thoughts
{
/**
 * The computer's own calendar for the To-dos page: on the Mac the calendars of the Calendar app
 * (EventKit), Google ones included when the account is added there. Windows gives desktop apps no
 * calendar, so there this one is Unavailable and the page reads calendar addresses only.
 */
class TodayCalendar : public QObject
{
    Q_OBJECT
public:
    enum class Access { Unavailable, NotDetermined, Denied, Granted };
    struct Calendar {
        QString id;
        QString title;
        QString source; // The account, e.g. "Google" or "iCloud".
        QColor color;
        bool writable = false;
    };
    struct Reminder {
        QString title;
        QDateTime at;
        Todos::Repeat repeat = Todos::Repeat::None;
        QString calendarId;
    };

    // This computer's calendar: what the app registered (EventKit on the Mac), else an Unavailable one.
    static TodayCalendar *create(QObject *parent);
    static void setFactory(std::function<TodayCalendar *(QObject *)> factory);
    explicit TodayCalendar(QObject *parent = nullptr);

    virtual Access access() const;
    // Asks the person (macOS shows its prompt); changed() follows the answer.
    virtual void requestAccess();
    virtual QList<Calendar> calendars() const;
    // The entries of @p day in the calendars of @p calendarIds (all of them when empty).
    virtual QList<Todos::CalendarEvent> eventsOn(const QDate &day, const QSet<QString> &calendarIds) const;
    // A reminder as the phone writes one: an entry of no length with an alert at its time,
    // "Reminder from Thoughts" in its notes. Returns false with @p error when it was not saved.
    virtual bool addReminder(const Reminder &reminder, QString *error);
    // Shows the entry in the Calendar app.
    virtual void openEvent(const Todos::CalendarEvent &event);
    // Where the person can turn calendar access back on (macOS Privacy settings).
    virtual void openAccessSettings();

Q_SIGNALS:
    void changed();
};
}
