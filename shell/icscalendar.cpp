// SPDX-License-Identifier: GPL-2.0-or-later
#include "icscalendar.h"

#include "../part/thoughtsplatform.h"

#include <KLocalizedString>

#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <QUrl>

#include <algorithm>

namespace
{
const QString secretService = QStringLiteral("Thoughts calendar addresses");
const QString secretAccount = QStringLiteral("ical");
const int maximumPeriods = 40000;

struct Property {
    QString name;
    QHash<QString, QString> params;
    QString value;
};

// One instant or day of an iCal file: a DATE, a floating or zoned local time, or UTC.
struct Stamp {
    QDate date;
    QTime time;
    bool allDay = false;
    QTimeZone zone;

    bool valid() const
    {
        return date.isValid() && (allDay || time.isValid());
    }
    QDateTime at() const
    {
        return QDateTime(date, allDay ? QTime(0, 0) : time, zone);
    }
};

struct Rule {
    QString freq;
    int interval = 1;
    int count = 0;
    Stamp until;
    QList<QPair<int, int>> byDay; // (ordinal or 0, weekday 1–7)
    QList<int> byMonthDay;
    QList<int> byMonth;
};

struct VEvent {
    QString uid;
    QString summary;
    QString description;
    QString status;
    Stamp start;
    Stamp end;
    qint64 durationSeconds = -1;
    int durationDays = -1;
    QString rrule;
    QList<Stamp> exdates;
    Stamp recurrenceId;
};

QString unescaped(const QString &value)
{
    QString out;
    out.reserve(value.size());
    for (int i = 0; i < value.size(); ++i) {
        const QChar c = value.at(i);
        if (c == QLatin1Char('\\') && i + 1 < value.size()) {
            const QChar next = value.at(++i);
            out += next == QLatin1Char('n') || next == QLatin1Char('N') ? QChar(QLatin1Char('\n')) : next;
        } else {
            out += c;
        }
    }
    return out;
}

Property parseLine(const QString &line)
{
    Property property;
    bool quoted = false;
    int colon = -1;
    for (int i = 0; i < line.size(); ++i) {
        if (line.at(i) == QLatin1Char('"')) quoted = !quoted;
        else if (line.at(i) == QLatin1Char(':') && !quoted) {
            colon = i;
            break;
        }
    }
    if (colon < 0) return property;
    const QStringList head = line.left(colon).split(QLatin1Char(';'));
    property.name = head.value(0).trimmed().toUpper();
    for (int i = 1; i < head.size(); ++i) {
        const int equals = head.at(i).indexOf(QLatin1Char('='));
        if (equals <= 0) continue;
        QString value = head.at(i).mid(equals + 1);
        if (value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')) && value.size() >= 2) value = value.mid(1, value.size() - 2);
        property.params.insert(head.at(i).left(equals).trimmed().toUpper(), value);
    }
    property.value = line.mid(colon + 1);
    return property;
}

QTimeZone zoneNamed(const QString &tzid)
{
    if (tzid.isEmpty()) return QTimeZone::systemTimeZone();
    QTimeZone zone(tzid.toUtf8());
    if (zone.isValid()) return zone;
    const QByteArray iana = QTimeZone::windowsIdToDefaultIanaId(tzid.toUtf8());
    if (!iana.isEmpty()) zone = QTimeZone(iana);
    return zone.isValid() ? zone : QTimeZone::systemTimeZone();
}

Stamp parseStamp(const QString &value, const QString &tzid, bool dateOnly)
{
    Stamp stamp;
    const QString text = value.trimmed();
    stamp.date = QDate::fromString(text.left(8), QStringLiteral("yyyyMMdd"));
    if (dateOnly || text.size() == 8) {
        stamp.allDay = true;
        stamp.zone = QTimeZone::systemTimeZone();
        return stamp;
    }
    if (text.size() < 15 || text.at(8) != QLatin1Char('T')) return {};
    stamp.time = QTime::fromString(text.mid(9, 6), QStringLiteral("HHmmss"));
    stamp.zone = text.endsWith(QLatin1Char('Z')) ? QTimeZone::UTC : zoneNamed(tzid);
    return stamp;
}

Stamp stampOf(const Property &property)
{
    return parseStamp(property.value, property.params.value(QStringLiteral("TZID")), property.params.value(QStringLiteral("VALUE")).compare(QLatin1String("DATE"), Qt::CaseInsensitive) == 0);
}

// "P1D", "PT1H30M", "P1W", "-PT15M": seconds and whole days (days only when there is no time part).
void parseDuration(const QString &value, qint64 *seconds, int *days)
{
    static const QRegularExpression pattern(QStringLiteral("^([+-])?P(?:(\\d+)W)?(?:(\\d+)D)?(?:T(?:(\\d+)H)?(?:(\\d+)M)?(?:(\\d+)S)?)?$"));
    const auto match = pattern.match(value.trimmed().toUpper());
    if (!match.hasMatch()) return;
    const qint64 sign = match.captured(1) == QLatin1String("-") ? -1 : 1;
    const qint64 wholeDays = match.captured(2).toLongLong() * 7 + match.captured(3).toLongLong();
    const qint64 time = match.captured(4).toLongLong() * 3600 + match.captured(5).toLongLong() * 60 + match.captured(6).toLongLong();
    *seconds = sign * (wholeDays * 86400 + time);
    *days = time == 0 ? int(sign * wholeDays) : -1;
}

int weekdayNumber(const QString &code)
{
    static const QStringList codes {QStringLiteral("MO"), QStringLiteral("TU"), QStringLiteral("WE"), QStringLiteral("TH"), QStringLiteral("FR"), QStringLiteral("SA"), QStringLiteral("SU")};
    return codes.indexOf(code.toUpper()) + 1;
}

Rule parseRule(const QString &value, const QTimeZone &zone)
{
    Rule rule;
    for (const QString &part : value.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const QString key = part.section(QLatin1Char('='), 0, 0).trimmed().toUpper();
        const QString val = part.section(QLatin1Char('='), 1).trimmed();
        if (key == QLatin1String("FREQ")) rule.freq = val.toUpper();
        else if (key == QLatin1String("INTERVAL")) rule.interval = qMax(1, val.toInt());
        else if (key == QLatin1String("COUNT")) rule.count = qMax(0, val.toInt());
        else if (key == QLatin1String("UNTIL")) {
            rule.until = parseStamp(val, QString(), false);
            if (!rule.until.allDay && !val.endsWith(QLatin1Char('Z'))) rule.until.zone = zone;
        } else if (key == QLatin1String("BYDAY")) {
            static const QRegularExpression day(QStringLiteral("^([+-]?\\d{1,2})?([A-Za-z]{2})$"));
            for (const QString &item : val.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                const auto match = day.match(item.trimmed());
                const int weekday = match.hasMatch() ? weekdayNumber(match.captured(2)) : 0;
                if (weekday > 0) rule.byDay.append({match.captured(1).toInt(), weekday});
            }
        } else if (key == QLatin1String("BYMONTHDAY")) {
            for (const QString &item : val.split(QLatin1Char(','), Qt::SkipEmptyParts)) rule.byMonthDay.append(item.toInt());
        } else if (key == QLatin1String("BYMONTH")) {
            for (const QString &item : val.split(QLatin1Char(','), Qt::SkipEmptyParts)) rule.byMonth.append(item.toInt());
        }
    }
    return rule;
}

// The days of a month that match BYMONTHDAY or BYDAY, else @p fallbackDay.
QList<QDate> daysOfMonth(int year, int month, const Rule &rule, int fallbackDay)
{
    QList<QDate> days;
    const QDate first(year, month, 1);
    if (!first.isValid()) return days;
    const int length = first.daysInMonth();
    if (!rule.byMonthDay.isEmpty()) {
        for (const int value : rule.byMonthDay) {
            const int day = value > 0 ? value : length + value + 1;
            if (day >= 1 && day <= length) days.append(QDate(year, month, day));
        }
    } else if (!rule.byDay.isEmpty()) {
        for (const auto &[ordinal, weekday] : rule.byDay) {
            QList<QDate> matching;
            for (int day = 1; day <= length; ++day) {
                if (QDate(year, month, day).dayOfWeek() == weekday) matching.append(QDate(year, month, day));
            }
            if (ordinal == 0) days += matching;
            else if (ordinal > 0 && ordinal <= matching.size()) days.append(matching.at(ordinal - 1));
            else if (ordinal < 0 && -ordinal <= matching.size()) days.append(matching.at(matching.size() + ordinal));
        }
    } else if (fallbackDay <= length) {
        days.append(QDate(year, month, fallbackDay));
    }
    std::sort(days.begin(), days.end());
    days.erase(std::unique(days.begin(), days.end()), days.end());
    return days;
}

// The start days of a repeating entry, in its own zone's calendar, up to @p last. Calls @p take
// for each in order; it returns false to stop.
void repeatDays(const Rule &rule, const QDate &start, const QDate &last, const std::function<bool(const QDate &)> &take)
{
    int periods = 0;
    if (rule.freq == QLatin1String("DAILY")) {
        for (QDate day = start; day <= last && periods++ < maximumPeriods; day = day.addDays(rule.interval)) {
            if (!rule.byMonth.isEmpty() && !rule.byMonth.contains(day.month())) continue;
            if (!take(day)) return;
        }
    } else if (rule.freq == QLatin1String("WEEKLY")) {
        QList<int> weekdays;
        for (const auto &entry : rule.byDay) weekdays.append(entry.second);
        if (weekdays.isEmpty()) weekdays.append(start.dayOfWeek());
        std::sort(weekdays.begin(), weekdays.end());
        for (QDate monday = start.addDays(1 - start.dayOfWeek()); monday <= last && periods++ < maximumPeriods; monday = monday.addDays(7 * rule.interval)) {
            for (const int weekday : std::as_const(weekdays)) {
                const QDate day = monday.addDays(weekday - 1);
                if (day < start || day > last) continue;
                if (!take(day)) return;
            }
        }
    } else if (rule.freq == QLatin1String("MONTHLY")) {
        for (QDate month(start.year(), start.month(), 1); month <= last && periods++ < maximumPeriods; month = month.addMonths(rule.interval)) {
            for (const QDate &day : daysOfMonth(month.year(), month.month(), rule, start.day())) {
                if (day < start || day > last) continue;
                if (!take(day)) return;
            }
        }
    } else if (rule.freq == QLatin1String("YEARLY")) {
        const QList<int> months = rule.byMonth.isEmpty() ? QList<int> {start.month()} : rule.byMonth;
        for (int year = start.year(); year <= last.year() && periods++ < maximumPeriods; year += rule.interval) {
            for (const int month : months) {
                Rule inMonth = rule;
                // A yearly BYDAY without BYMONTH would mean every such weekday of the year: rare, read as the start's month.
                for (const QDate &day : daysOfMonth(year, month, inMonth, start.day())) {
                    if (day < start || day > last) continue;
                    if (!take(day)) return;
                }
            }
        }
    }
}

bool sameStart(const Stamp &a, const QDateTime &start, bool allDay)
{
    if (allDay || a.allDay) return a.date == start.date();
    return a.at().toUTC() == start.toUTC();
}

QList<VEvent> parseEvents(const QByteArray &ics, QString *calendarTitle)
{
    QString text = QString::fromUtf8(ics);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    text.replace(QStringLiteral("\n "), QString());
    text.replace(QStringLiteral("\n\t"), QString());
    QList<VEvent> events;
    VEvent current;
    int depth = 0; // 1 inside a VEVENT, more inside its VALARM.
    for (const QString &line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const Property property = parseLine(line);
        if (property.name == QLatin1String("BEGIN")) {
            if (depth > 0) ++depth;
            else if (property.value.trimmed().compare(QLatin1String("VEVENT"), Qt::CaseInsensitive) == 0) {
                current = VEvent();
                depth = 1;
            }
            continue;
        }
        if (property.name == QLatin1String("END")) {
            if (depth == 1 && property.value.trimmed().compare(QLatin1String("VEVENT"), Qt::CaseInsensitive) == 0) {
                if (current.start.valid()) events.append(current);
                depth = 0;
            } else if (depth > 1) {
                --depth;
            }
            continue;
        }
        if (depth == 0) {
            if (calendarTitle && property.name == QLatin1String("X-WR-CALNAME")) *calendarTitle = unescaped(property.value).trimmed();
            continue;
        }
        if (depth != 1) continue;
        if (property.name == QLatin1String("UID")) current.uid = property.value.trimmed();
        else if (property.name == QLatin1String("SUMMARY")) current.summary = unescaped(property.value);
        else if (property.name == QLatin1String("DESCRIPTION")) current.description = unescaped(property.value);
        else if (property.name == QLatin1String("STATUS")) current.status = property.value.trimmed().toUpper();
        else if (property.name == QLatin1String("DTSTART")) current.start = stampOf(property);
        else if (property.name == QLatin1String("DTEND")) current.end = stampOf(property);
        else if (property.name == QLatin1String("DURATION")) parseDuration(property.value, &current.durationSeconds, &current.durationDays);
        else if (property.name == QLatin1String("RRULE")) current.rrule = property.value.trimmed();
        else if (property.name == QLatin1String("RECURRENCE-ID")) current.recurrenceId = stampOf(property);
        else if (property.name == QLatin1String("EXDATE")) {
            Property each = property;
            for (const QString &value : property.value.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                each.value = value;
                const Stamp stamp = stampOf(each);
                if (stamp.date.isValid()) current.exdates.append(stamp);
            }
        }
    }
    return events;
}
}

QList<Thoughts::Todos::CalendarEvent> Thoughts::Ics::eventsOn(const QByteArray &ics, const QDate &day, QString *calendarTitle)
{
    QString title;
    const QList<VEvent> events = parseEvents(ics, &title);
    if (calendarTitle) *calendarTitle = title;
    // Replaced occurrences of repeating entries, by UID.
    QHash<QString, QList<Stamp>> replaced;
    for (const VEvent &event : events) {
        if (event.recurrenceId.valid()) replaced[event.uid].append(event.recurrenceId);
    }
    const QDateTime dayStart(day, QTime(0, 0));
    const QDateTime dayEnd(day.addDays(1), QTime(0, 0));
    QList<Todos::CalendarEvent> found;
    for (const VEvent &event : events) {
        if (event.status == QLatin1String("CANCELLED")) continue;
        const bool allDay = event.start.allDay;
        // How long each occurrence lasts.
        int spanDays = 1;
        qint64 spanSeconds = 0;
        if (allDay) {
            if (event.end.valid()) spanDays = qMax(1, int(event.start.date.daysTo(event.end.date)));
            else if (event.durationDays > 0) spanDays = event.durationDays;
        } else if (event.end.valid()) {
            spanSeconds = qMax<qint64>(0, event.start.at().secsTo(event.end.at()));
        } else if (event.durationSeconds > 0) {
            spanSeconds = event.durationSeconds;
        }
        const auto occursOn = [&](const QDate &startDay, QDateTime *start, QDateTime *end) {
            if (allDay) {
                if (!(startDay <= day && day < startDay.addDays(spanDays))) return false;
                *start = QDateTime(startDay, QTime(0, 0));
                *end = QDateTime(startDay.addDays(spanDays), QTime(0, 0));
                return true;
            }
            const QDateTime from = QDateTime(startDay, event.start.time, event.start.zone);
            const QDateTime to = from.addSecs(spanSeconds);
            const QDateTime localFrom = from.toLocalTime();
            const QDateTime localTo = to.toLocalTime();
            // A moment (zero length) counts on its day; anything longer while it overlaps the day.
            const bool overlaps = spanSeconds == 0 ? localFrom >= dayStart && localFrom < dayEnd : localFrom < dayEnd && localTo > dayStart;
            if (!overlaps) return false;
            *start = localFrom;
            *end = localTo;
            return true;
        };
        const auto add = [&](const QDateTime &start, const QDateTime &end) {
            Todos::CalendarEvent entry;
            entry.id = event.uid + QLatin1Char('@') + start.toUTC().toString(Qt::ISODate);
            entry.title = event.summary.trimmed();
            entry.notes = event.description;
            entry.calendarTitle = title;
            entry.start = start;
            entry.end = end;
            entry.allDay = allDay;
            found.append(entry);
        };
        QDateTime start;
        QDateTime end;
        if (event.rrule.isEmpty() || event.recurrenceId.valid()) {
            if (occursOn(event.start.date, &start, &end)) add(start, end);
            continue;
        }
        const Rule rule = parseRule(event.rrule, event.start.zone);
        if (rule.freq.isEmpty()) {
            if (occursOn(event.start.date, &start, &end)) add(start, end);
            continue;
        }
        // Occurrences that started up to a few days before still overlap a long entry.
        const QDate last = day.addDays(1);
        const QDate first = day.addDays(-qMax(spanDays, int(spanSeconds / 86400) + 2));
        const QList<Stamp> replacedHere = replaced.value(event.uid);
        int counted = 0;
        repeatDays(rule, event.start.date, last, [&](const QDate &startDay) {
            if (rule.count > 0 && ++counted > rule.count) return false;
            const QDateTime occurrence = allDay ? QDateTime(startDay, QTime(0, 0)) : QDateTime(startDay, event.start.time, event.start.zone);
            if (rule.until.valid()) {
                const bool after = rule.until.allDay ? startDay > rule.until.date : occurrence.toUTC() > rule.until.at().toUTC();
                if (after) return false;
            }
            if (startDay < first) return true;
            for (const Stamp &excluded : event.exdates) {
                if (sameStart(excluded, occurrence, allDay)) return true;
            }
            for (const Stamp &replacement : replacedHere) {
                if (sameStart(replacement, occurrence, allDay)) return true;
            }
            if (occursOn(startDay, &start, &end)) add(start, end);
            return true;
        });
    }
    return found;
}

QString Thoughts::Ics::feedUrl(const QString &address)
{
    QUrl url(address.trimmed());
    if (url.scheme().compare(QLatin1String("webcal"), Qt::CaseInsensitive) == 0) url.setScheme(QStringLiteral("https"));
    if (!url.isValid() || url.host().isEmpty() || (url.scheme() != QLatin1String("https") && url.scheme() != QLatin1String("http"))) return {};
    return url.toString();
}

Thoughts::CalendarAddressFeed::CalendarAddressFeed(QObject *parent, Store load, Save save)
    : QObject(parent)
    , m_load(std::move(load))
    , m_save(std::move(save))
{
    if (!m_load) {
        m_load = [] {
            return QString::fromUtf8(Thoughts::Platform::readSecret(secretService, secretAccount)).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        };
    }
    if (!m_save) {
        m_save = [](const QStringList &addresses, QString *error) {
            if (addresses.isEmpty()) return Thoughts::Platform::deleteSecret(secretService, secretAccount, error);
            return Thoughts::Platform::writeSecret(secretService, secretAccount, addresses.join(QLatin1Char('\n')).toUtf8(), error);
        };
    }
    m_addresses = m_load();
}

QStringList Thoughts::CalendarAddressFeed::addresses() const
{
    return m_addresses;
}

bool Thoughts::CalendarAddressFeed::setAddresses(const QStringList &addresses, QString *error)
{
    QStringList clean;
    for (const QString &address : addresses) {
        const QString url = Ics::feedUrl(address);
        if (url.isEmpty()) {
            if (error) *error = i18n("“%1” is not a calendar address. It starts with https:// or webcal://.", address.trimmed());
            return false;
        }
        if (!clean.contains(url)) clean.append(url);
    }
    if (!m_save(clean, error)) return false;
    m_addresses = clean;
    m_cacheValid = false;
    for (const QString &known : m_bodies.keys()) {
        if (!clean.contains(known)) m_bodies.remove(known);
    }
    m_fetchedAt.clear();
    m_problems.clear();
    refresh(0);
    Q_EMIT changed();
    return true;
}

void Thoughts::CalendarAddressFeed::refresh(int maxAgeSeconds)
{
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const QString &address : std::as_const(m_addresses)) {
        if (m_fetchedAt.contains(address) && now - m_fetchedAt.value(address) < maxAgeSeconds) continue;
        if (!m_network) m_network = new QNetworkAccessManager(this);
        m_fetchedAt.insert(address, now);
        QNetworkRequest request {QUrl(address)};
        request.setTransferTimeout(30000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply *reply = m_network->get(request);
        connect(reply, &QNetworkReply::finished, this, [this, reply, address] {
            reply->deleteLater();
            if (!m_addresses.contains(address)) return;
            const QByteArray body = reply->readAll();
            if (reply->error() == QNetworkReply::NoError && body.contains("BEGIN:VCALENDAR")) {
                if (m_bodies.value(address) != body) m_cacheValid = false;
                m_bodies.insert(address, body);
                m_problems.remove(address);
            } else {
                m_problems.insert(address, reply->error() == QNetworkReply::NoError ? i18n("The calendar address did not answer with a calendar.") : reply->errorString());
            }
            Q_EMIT changed();
        });
    }
}

QList<Thoughts::Todos::CalendarEvent> Thoughts::CalendarAddressFeed::eventsOn(const QDate &day) const
{
    if (m_cacheValid && m_cachedDay == day) return m_cached;
    QList<Todos::CalendarEvent> events;
    for (const QString &address : m_addresses) {
        const auto body = m_bodies.constFind(address);
        if (body == m_bodies.cend()) continue;
        QString title;
        QList<Todos::CalendarEvent> found = Ics::eventsOn(*body, day, &title);
        for (Todos::CalendarEvent &event : found) {
            event.calendarId = address;
            if (event.calendarTitle.isEmpty()) event.calendarTitle = title;
        }
        events += found;
    }
    m_cachedDay = day;
    m_cached = events;
    m_cacheValid = true;
    return events;
}

QString Thoughts::CalendarAddressFeed::problem() const
{
    return m_problems.isEmpty() ? QString() : m_problems.cbegin().value();
}

void Thoughts::CalendarAddressFeed::setFetched(const QString &address, const QByteArray &ics)
{
    if (!m_addresses.contains(address)) m_addresses.append(address);
    m_bodies.insert(address, ics);
    m_cacheValid = false;
    m_fetchedAt.insert(address, QDateTime::currentSecsSinceEpoch());
    Q_EMIT changed();
}
