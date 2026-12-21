// SPDX-License-Identifier: GPL-2.0-or-later
// The Mac's calendars for the To-dos page (EventKit). Built with ARC.
#include "todaycalendar.h"

#include <KLocalizedString>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QMetaObject>
#include <QPointer>
#include <QTimeZone>
#include <QUrl>

#import <AppKit/AppKit.h>
#import <EventKit/EventKit.h>

namespace
{
QString text(NSString *value)
{
    return value ? QString::fromNSString(value) : QString();
}

QColor colorOf(NSColor *color)
{
    NSColor *rgb = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!rgb) return {};
    return QColor::fromRgbF(float(rgb.redComponent), float(rgb.greenComponent), float(rgb.blueComponent), float(rgb.alphaComponent));
}

// EventKit's weekday numbers start with Sunday = 1; Qt's with Monday = 1.
EKRecurrenceDayOfWeek *weekday(int qtDayOfWeek)
{
    return [EKRecurrenceDayOfWeek dayOfWeek:EKWeekday(qtDayOfWeek % 7 + 1)];
}

EKRecurrenceRule *ruleFor(Thoughts::Todos::Repeat repeat, const QDate &start)
{
    using Thoughts::Todos::Repeat;
    switch (repeat) {
    case Repeat::None:
        return nil;
    case Repeat::Daily:
        return [[EKRecurrenceRule alloc] initRecurrenceWithFrequency:EKRecurrenceFrequencyDaily interval:1 end:nil];
    case Repeat::Weekdays:
        return [[EKRecurrenceRule alloc] initRecurrenceWithFrequency:EKRecurrenceFrequencyWeekly
                                                            interval:1
                                                       daysOfTheWeek:@[weekday(1), weekday(2), weekday(3), weekday(4), weekday(5)]
                                                      daysOfTheMonth:nil
                                                     monthsOfTheYear:nil
                                                      weeksOfTheYear:nil
                                                       daysOfTheYear:nil
                                                        setPositions:nil
                                                                 end:nil];
    case Repeat::Weekly:
        return [[EKRecurrenceRule alloc] initRecurrenceWithFrequency:EKRecurrenceFrequencyWeekly
                                                            interval:1
                                                       daysOfTheWeek:@[weekday(start.dayOfWeek())]
                                                      daysOfTheMonth:nil
                                                     monthsOfTheYear:nil
                                                      weeksOfTheYear:nil
                                                       daysOfTheYear:nil
                                                        setPositions:nil
                                                                 end:nil];
    case Repeat::Monthly:
        return [[EKRecurrenceRule alloc] initRecurrenceWithFrequency:EKRecurrenceFrequencyMonthly
                                                            interval:1
                                                       daysOfTheWeek:nil
                                                      daysOfTheMonth:@[@(start.day())]
                                                     monthsOfTheYear:nil
                                                      weeksOfTheYear:nil
                                                       daysOfTheYear:nil
                                                        setPositions:nil
                                                                 end:nil];
    }
    return nil;
}

// Whether the person said no to the invitation: the card leaves those out, as the phone does.
bool declined(EKEvent *event)
{
    for (EKParticipant *attendee in event.attendees) {
        if (attendee.isCurrentUser) return attendee.participantStatus == EKParticipantStatusDeclined;
    }
    return false;
}

class MacTodayCalendar final : public Thoughts::TodayCalendar
{
public:
    explicit MacTodayCalendar(QObject *parent)
        : TodayCalendar(parent)
        , m_store([[EKEventStore alloc] init])
    {
        QPointer<MacTodayCalendar> self(this);
        m_observer = [[NSNotificationCenter defaultCenter] addObserverForName:EKEventStoreChangedNotification
                                                                      object:nil
                                                                       queue:[NSOperationQueue mainQueue]
                                                                  usingBlock:^(NSNotification *) {
                                                                      if (self) Q_EMIT self->changed();
                                                                  }];
    }

    ~MacTodayCalendar() override
    {
        [[NSNotificationCenter defaultCenter] removeObserver:m_observer];
    }

    Access access() const override
    {
        // 3 is FullAccess (macOS 14) and Authorized (earlier); 4, WriteOnly, cannot read the day.
        switch (NSInteger([EKEventStore authorizationStatusForEntityType:EKEntityTypeEvent])) {
        case 0:
            return Access::NotDetermined;
        case 3:
            return Access::Granted;
        default:
            return Access::Denied;
        }
    }

    void requestAccess() override
    {
        QPointer<MacTodayCalendar> self(this);
        void (^answered)(BOOL, NSError *) = ^(BOOL, NSError *) {
            QMetaObject::invokeMethod(
                qApp,
                [self] {
                    if (!self) return;
                    // A store made before the answer does not see the calendars.
                    self->m_store = [[EKEventStore alloc] init];
                    Q_EMIT self->changed();
                },
                Qt::QueuedConnection);
        };
        if (@available(macOS 14.0, *)) {
            [m_store requestFullAccessToEventsWithCompletion:answered];
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [m_store requestAccessToEntityType:EKEntityTypeEvent completion:answered];
#pragma clang diagnostic pop
        }
    }

    QList<Calendar> calendars() const override
    {
        QList<Calendar> found;
        if (access() != Access::Granted) return found;
        for (EKCalendar *calendar in [m_store calendarsForEntityType:EKEntityTypeEvent]) {
            Calendar entry;
            entry.id = text(calendar.calendarIdentifier);
            entry.title = text(calendar.title);
            entry.source = text(calendar.source.title);
            entry.color = colorOf(calendar.color);
            entry.writable = calendar.allowsContentModifications;
            found.append(entry);
        }
        return found;
    }

    QList<Thoughts::Todos::CalendarEvent> eventsOn(const QDate &day, const QSet<QString> &calendarIds) const override
    {
        QList<Thoughts::Todos::CalendarEvent> found;
        if (access() != Access::Granted) return found;
        NSMutableArray<EKCalendar *> *chosen = nil;
        if (!calendarIds.isEmpty()) {
            chosen = [NSMutableArray array];
            for (EKCalendar *calendar in [m_store calendarsForEntityType:EKEntityTypeEvent]) {
                if (calendarIds.contains(text(calendar.calendarIdentifier))) [chosen addObject:calendar];
            }
            if (chosen.count == 0) return found;
        }
        NSDate *from = QDateTime(day, QTime(0, 0)).toNSDate();
        NSDate *to = QDateTime(day.addDays(1), QTime(0, 0)).toNSDate();
        NSPredicate *predicate = [m_store predicateForEventsWithStartDate:from endDate:to calendars:chosen];
        for (EKEvent *event in [m_store eventsMatchingPredicate:predicate]) {
            if (event.status == EKEventStatusCanceled || declined(event)) continue;
            Thoughts::Todos::CalendarEvent entry;
            entry.id = text(event.eventIdentifier);
            entry.title = text(event.title);
            entry.notes = text(event.notes);
            entry.calendarId = text(event.calendar.calendarIdentifier);
            entry.calendarTitle = text(event.calendar.title);
            entry.color = colorOf(event.calendar.color);
            entry.allDay = event.allDay;
            entry.start = QDateTime::fromNSDate(event.startDate).toLocalTime();
            entry.end = QDateTime::fromNSDate(event.endDate).toLocalTime();
            if (!entry.id.isEmpty()) {
                entry.openUrl = QStringLiteral("ical://ekevent/%1?method=show&options=more").arg(QString::fromUtf8(QUrl::toPercentEncoding(entry.id)));
            }
            found.append(entry);
        }
        return found;
    }

    bool addReminder(const Reminder &reminder, QString *error) override
    {
        if (access() != Access::Granted) {
            if (error) *error = i18n("Thoughts may not use your calendars.");
            return false;
        }
        EKCalendar *calendar = reminder.calendarId.isEmpty() ? nil : [m_store calendarWithIdentifier:reminder.calendarId.toNSString()];
        if (!calendar || !calendar.allowsContentModifications) calendar = m_store.defaultCalendarForNewEvents;
        if (!calendar) {
            if (error) *error = i18n("There is no calendar to put the reminder in.");
            return false;
        }
        EKEvent *event = [EKEvent eventWithEventStore:m_store];
        event.calendar = calendar;
        event.title = reminder.title.toNSString();
        event.startDate = reminder.at.toNSDate();
        event.endDate = reminder.at.toNSDate();
        event.timeZone = [NSTimeZone localTimeZone];
        event.notes = @"Reminder from Thoughts";
        event.availability = EKEventAvailabilityFree;
        [event addAlarm:[EKAlarm alarmWithRelativeOffset:0]];
        if (EKRecurrenceRule *rule = ruleFor(reminder.repeat, reminder.at.date())) event.recurrenceRules = @[rule];
        NSError *failure = nil;
        if (![m_store saveEvent:event span:EKSpanFutureEvents commit:YES error:&failure]) {
            if (error) *error = failure ? text(failure.localizedDescription) : i18n("The calendar did not take the reminder.");
            return false;
        }
        return true;
    }

    void openEvent(const Thoughts::Todos::CalendarEvent &event) override
    {
        if (!event.openUrl.isEmpty() && QDesktopServices::openUrl(QUrl(event.openUrl))) return;
        [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:@"/System/Applications/Calendar.app"]];
    }

    void openAccessSettings() override
    {
        QDesktopServices::openUrl(QUrl(QStringLiteral("x-apple.systempreferences:com.apple.preference.security?Privacy_Calendars")));
    }

private:
    EKEventStore *m_store = nil;
    id m_observer = nil;
};
}

// The app's To-dos page reads the Mac's calendars (the library's tests and Windows have none).
namespace
{
const bool registered = [] {
    Thoughts::TodayCalendar::setFactory([](QObject *parent) -> Thoughts::TodayCalendar * { return new MacTodayCalendar(parent); });
    return true;
}();
}
