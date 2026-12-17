// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "todos.h"

#include <QByteArray>
#include <QDate>
#include <QHash>
#include <QList>
#include <QObject>
#include <QStringList>

#include <functional>

class QNetworkAccessManager;

/**
 * Calendar addresses: the secret iCal address of a Google calendar (or any .ics feed). Read on
 * the Mac and on Windows alike; Windows has no calendar a desktop app can read, and a Mac may
 * not have the Google calendar in its Calendar app.
 */
namespace Thoughts::Ics
{
/**
 * The entries of @p ics that take place on @p day in this computer's zone, repeating ones included
 * (RRULE with FREQ DAILY/WEEKLY/MONTHLY/YEARLY, INTERVAL, COUNT, UNTIL, BYDAY, BYMONTHDAY, BYMONTH;
 * EXDATE; RECURRENCE-ID replacements; cancelled entries left out). @p calendarTitle gets
 * X-WR-CALNAME.
 */
QList<Todos::CalendarEvent> eventsOn(const QByteArray &ics, const QDate &day, QString *calendarTitle = nullptr);

// "webcal://…" as "https://…"; empty for anything that is not an http(s) or webcal address.
QString feedUrl(const QString &address);
}

namespace Thoughts
{
// Fetches the calendar addresses now and then and keeps their last answers.
class CalendarAddressFeed : public QObject
{
    Q_OBJECT
public:
    using Store = std::function<QStringList()>;
    using Save = std::function<bool(const QStringList &, QString *)>;
    // Without @p load / @p save, the addresses are kept in the Keychain (Windows: Credential Manager).
    explicit CalendarAddressFeed(QObject *parent = nullptr, Store load = {}, Save save = {});

    QStringList addresses() const;
    bool setAddresses(const QStringList &addresses, QString *error);
    // Fetches every address again unless it was fetched in the last @p maxAgeSeconds.
    void refresh(int maxAgeSeconds = 15 * 60);
    QList<Todos::CalendarEvent> eventsOn(const QDate &day) const;
    // What went wrong fetching the addresses, if anything.
    QString problem() const;
    // Tests: an answer as if fetched.
    void setFetched(const QString &address, const QByteArray &ics);

Q_SIGNALS:
    void changed();

private:
    Store m_load;
    Save m_save;
    QStringList m_addresses;
    QHash<QString, QByteArray> m_bodies;
    QHash<QString, qint64> m_fetchedAt;
    QHash<QString, QString> m_problems;
    QNetworkAccessManager *m_network = nullptr;
    // Today's entries are read again only after an answer changed (a feed can hold years of them).
    mutable QDate m_cachedDay;
    mutable QList<Todos::CalendarEvent> m_cached;
    mutable bool m_cacheValid = false;
};
}
