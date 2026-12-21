// SPDX-License-Identifier: GPL-2.0-or-later
// The To-dos tab: the to-do rules (shell/todos.h), calendar addresses (shell/icscalendar.h) and the page.

#include "../shell/icscalendar.h"
#include "../shell/todaycalendar.h"
#include "../shell/todos.h"
#include "../shell/todospage.h"

#include <KMessageWidget>

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QTimer>
#include <QComboBox>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>
#include <QTimeZone>
#include <QToolButton>

using namespace Thoughts;

namespace
{
const QString prefix = QStringLiteral("logical_comment\ncomments\n");

QJsonObject note(const QString &id, const QString &text, const QJsonObject &extra = {})
{
    QJsonObject payload {{QStringLiteral("schema_version"), 1},
                         {QStringLiteral("comment_id"), id},
                         {QStringLiteral("thread_root_id"), id},
                         {QStringLiteral("parent_id"), QJsonValue(QJsonValue::Null)},
                         {QStringLiteral("revision"), 3},
                         {QStringLiteral("created_at"), QStringLiteral("2026-12-01T10:00:00.000Z")},
                         {QStringLiteral("updated_at"), QStringLiteral("2026-12-01T10:00:00.000Z")},
                         {QStringLiteral("origin_id"), QStringLiteral("thoughts-android")},
                         {QStringLiteral("deleted"), false},
                         {QStringLiteral("contents"), text},
                         {QStringLiteral("author"), QStringLiteral("alex")},
                         {QStringLiteral("subtype"), QStringLiteral("Note")},
                         {QStringLiteral("priority"), QStringLiteral("normal")},
                         {QStringLiteral("origin"), QJsonValue(QJsonValue::Null)},
                         {QStringLiteral("project"), QJsonValue(QJsonValue::Null)},
                         {QStringLiteral("scope"), QJsonObject {{QStringLiteral("state"), QStringLiteral("standalone")}}}};
    for (auto it = extra.begin(); it != extra.end(); ++it) payload.insert(it.key(), it.value());
    return payload;
}

// A Mac calendar that said yes, with the entries a test gives it.
class FakeCalendar : public TodayCalendar
{
public:
    using TodayCalendar::TodayCalendar;
    Access access() const override
    {
        return Access::Granted;
    }
    QList<Calendar> calendars() const override
    {
        return {{QStringLiteral("work"), QStringLiteral("Work"), QStringLiteral("Google"), QColor(Qt::blue), true}};
    }
    QList<Todos::CalendarEvent> eventsOn(const QDate &day, const QSet<QString> &) const override
    {
        return day == shownDay ? events : QList<Todos::CalendarEvent>();
    }
    bool addReminder(const Reminder &reminder, QString *) override
    {
        added.append(reminder);
        return true;
    }
    QDate shownDay;
    QList<Todos::CalendarEvent> events;
    QList<Reminder> added;
};

CalendarAddressFeed *memoryFeed(QObject *parent)
{
    auto addresses = std::make_shared<QStringList>();
    return new CalendarAddressFeed(
        parent, [addresses] { return *addresses; },
        [addresses](const QStringList &list, QString *) {
            *addresses = list;
            return true;
        });
}

QStringList listedIds(QListView *list)
{
    QStringList ids;
    for (int row = 0; row < list->model()->rowCount(); ++row) ids << list->model()->index(row, 0).data(Qt::UserRole + 1).toString();
    return ids;
}
}

// The expected local times are Paris's.
static void parisTime()
{
    qputenv("TZ", "Europe/Paris");
}
Q_CONSTRUCTOR_FUNCTION(parisTime)

class TodosPageTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedKingdom));
        QCOMPARE(QTimeZone::systemTimeZoneId(), QByteArray("Europe/Paris"));
    }

    void changedIsTheNextRevision()
    {
        const QJsonObject previous = note(QStringLiteral("a"), QStringLiteral("Buy milk"), {{QStringLiteral("project_name"), QStringLiteral("old")}});
        const QDateTime now(QDate(2026, 12, 17), QTime(9, 30), QTimeZone::UTC);
        const QJsonObject dated = Todos::changed(previous, {{QStringLiteral("calendar_date"), QStringLiteral("2026-12-20")}}, QStringLiteral("desktop"), now, QStringLiteral("Europe/Paris"));
        QCOMPARE(dated.value(QStringLiteral("revision")).toInteger(), 4);
        QCOMPARE(dated.value(QStringLiteral("calendar_zone_id")).toString(), QStringLiteral("Europe/Paris"));
        QCOMPARE(dated.value(QStringLiteral("calendar_time")).toString(), QString());
        QCOMPARE(dated.value(QStringLiteral("origin_id")).toString(), QStringLiteral("desktop"));
        QCOMPARE(dated.value(QStringLiteral("updated_at")).toString(), QStringLiteral("2026-12-17T09:30:00.000Z"));
        QVERIFY(!dated.contains(QStringLiteral("project_name")));
        QCOMPARE(dated.value(QStringLiteral("check_where")).toString(), QString());

        // A date keeps the zone it was set in; clearing it clears time and zone.
        QJsonObject timed = Todos::changed(dated, {{QStringLiteral("calendar_time"), QStringLiteral("18:30")}}, QStringLiteral("desktop"), now, QStringLiteral("America/New_York"));
        QCOMPARE(timed.value(QStringLiteral("calendar_zone_id")).toString(), QStringLiteral("Europe/Paris"));
        const QJsonObject cleared = Todos::changed(timed, {{QStringLiteral("calendar_date"), QString()}}, QStringLiteral("desktop"), now, QStringLiteral("Europe/Paris"));
        QCOMPARE(cleared.value(QStringLiteral("calendar_time")).toString(), QString());
        QCOMPARE(cleared.value(QStringLiteral("calendar_zone_id")).toString(), QString());

        // Done is the phone's delete; Undo brings it back.
        const QJsonObject done = Todos::changed(timed, {{QStringLiteral("deleted"), true}}, QStringLiteral("desktop"), now, QString());
        QVERIFY(done.value(QStringLiteral("deleted")).toBool());
        QCOMPARE(done.value(QStringLiteral("deletion_reason")).toString(), QStringLiteral("user_deleted"));
        const QJsonObject back = Todos::changed(done, {{QStringLiteral("deleted"), false}}, QStringLiteral("desktop"), now, QString());
        QVERIFY(!back.value(QStringLiteral("deleted")).toBool());
        QVERIFY(!back.contains(QStringLiteral("deletion_reason")));
        QCOMPARE(back.value(QStringLiteral("revision")).toInteger(), done.value(QStringLiteral("revision")).toInteger() + 1);

        // Nothing to change: nothing to save.
        QVERIFY(Todos::changed(back, {{QStringLiteral("contents"), back.value(QStringLiteral("contents"))}}, QStringLiteral("desktop"), now, QString()).isEmpty());
    }

    void createdAsThePhoneWritesIt()
    {
        const QJsonObject blank = note(QStringLiteral("new"), QString(), {{QStringLiteral("revision"), 1}});
        const QJsonObject payload = Todos::created(blank, {{QStringLiteral("contents"), QStringLiteral("Call Sam")}, {QStringLiteral("calendar_date"), QStringLiteral("2026-12-18")},
                                                           {QStringLiteral("calendar_time"), QStringLiteral("09:00")}, {QStringLiteral("priority"), QStringLiteral("high")}},
                                                   QStringLiteral("Europe/Paris"));
        QCOMPARE(payload.value(QStringLiteral("revision")).toInteger(), 1);
        QCOMPARE(payload.value(QStringLiteral("calendar_zone_id")).toString(), QStringLiteral("Europe/Paris"));
        QCOMPARE(payload.value(QStringLiteral("priority")).toString(), QStringLiteral("high"));
        QCOMPARE(payload.value(QStringLiteral("visible_from")).toString(), QString());
        const Todos::Todo todo = Todos::fromPayload(payload);
        QCOMPARE(todo.dueLocal(), QDateTime(QDate(2026, 12, 18), QTime(9, 0)));
        QVERIFY(todo.high);
    }

    void listsOnlyTodos()
    {
        QJsonObject projections;
        projections.insert(prefix + QStringLiteral("a"), note(QStringLiteral("a"), QStringLiteral("To-do")));
        projections.insert(prefix + QStringLiteral("b"), note(QStringLiteral("b"), QStringLiteral("Diary"), {{QStringLiteral("entry_kind"), QStringLiteral("diary")}}));
        projections.insert(prefix + QStringLiteral("c"), note(QStringLiteral("c"), QStringLiteral("Done"), {{QStringLiteral("deleted"), true}}));
        projections.insert(prefix + QStringLiteral("d"), note(QStringLiteral("d"), QStringLiteral("Reply"), {{QStringLiteral("parent_id"), QStringLiteral("a")}}));
        projections.insert(prefix + QStringLiteral("e"), note(QStringLiteral("e"), QStringLiteral("Comment"), {{QStringLiteral("subtype"), QStringLiteral("Text")}}));
        projections.insert(QStringLiteral("review_card\ncards\nx"), QJsonObject {{QStringLiteral("subtype"), QStringLiteral("Note")}});
        const QList<Todos::Todo> todos = Todos::fromProjections(projections);
        QCOMPARE(todos.size(), 1);
        QCOMPARE(todos.first().id, QStringLiteral("a"));
    }

    void todayInThePhonesOrder()
    {
        const QDate today(2026, 12, 17);
        Todos::CalendarEvent allDay;
        allDay.title = QStringLiteral("Holiday");
        allDay.allDay = true;
        allDay.start = QDateTime(today, QTime(0, 0));
        Todos::CalendarEvent meeting;
        meeting.title = QStringLiteral("Meeting");
        meeting.start = QDateTime(today, QTime(14, 0));
        meeting.end = QDateTime(today, QTime(15, 0));
        Todos::CalendarEvent reminder;
        reminder.title = QStringLiteral("Stretch");
        reminder.notes = QStringLiteral("Reminder from Thoughts");
        reminder.start = reminder.end = QDateTime(today, QTime(9, 0));
        Todos::CalendarEvent copy;
        copy.title = QStringLiteral("☐ Call");
        copy.notes = QStringLiteral("To-do from Thoughts…\n\nthoughts-todo:x");
        copy.start = QDateTime(today, QTime(10, 0));
        const QList<Todos::Todo> todos {
            Todos::fromPayload(note(QStringLiteral("late"), QStringLiteral("Fix the bike"), {{QStringLiteral("calendar_date"), QStringLiteral("2026-12-11")}})),
            Todos::fromPayload(note(QStringLiteral("timed"), QStringLiteral("Call Sam\nabout the present"),
                                    {{QStringLiteral("calendar_date"), QStringLiteral("2026-12-17")}, {QStringLiteral("calendar_time"), QStringLiteral("11:30")},
                                     {QStringLiteral("calendar_zone_id"), QStringLiteral("Europe/Paris")}})),
            Todos::fromPayload(note(QStringLiteral("later"), QStringLiteral("Next week"), {{QStringLiteral("calendar_date"), QStringLiteral("2026-12-24")}})),
            Todos::fromPayload(note(QStringLiteral("hidden"), QStringLiteral("Hidden"),
                                    {{QStringLiteral("calendar_date"), QStringLiteral("2026-12-10")}, {QStringLiteral("visible_from"), QStringLiteral("2026-12-20")}})),
        };
        const QList<Todos::TodayItem> items = Todos::todayItems({meeting, reminder, copy, allDay}, todos, today);
        QStringList titles;
        for (const Todos::TodayItem &item : items) titles << item.title;
        QCOMPARE(titles, QStringList({QStringLiteral("Holiday"), QStringLiteral("Fix the bike"), QStringLiteral("Stretch"), QStringLiteral("Call Sam"), QStringLiteral("Meeting")}));
        QCOMPARE(items.at(1).detail, QStringLiteral("since Fri 11 Dec"));
        QCOMPARE(items.at(2).kind, Todos::TodayItem::Reminder);
        QCOMPARE(items.at(3).time, QStringLiteral("11:30"));
        QCOMPARE(items.at(4).time, QStringLiteral("14:00–15:00"));
    }

    void calendarAddressEntriesOfTheDay()
    {
        const QByteArray ics =
            "BEGIN:VCALENDAR\r\nX-WR-CALNAME:Alex Example\r\n"
            // A zoned meeting with an escaped, folded title.
            "BEGIN:VEVENT\r\nUID:one\r\nDTSTART;TZID=Europe/Paris:20261217T090000\r\nDTEND;TZID=Europe/Paris:20261217T100000\r\nSUMMARY:Stand\\, up\r\n  meeting\r\nEND:VEVENT\r\n"
            // A UTC call (15:00 in Paris) with an alarm inside.
            "BEGIN:VEVENT\r\nUID:two\r\nDTSTART:20261217T140000Z\r\nDURATION:PT30M\r\nSUMMARY:Call\r\nBEGIN:VALARM\r\nTRIGGER:-PT10M\r\nSUMMARY:not this\r\nEND:VALARM\r\nEND:VEVENT\r\n"
            // A three-day trip, all day.
            "BEGIN:VEVENT\r\nUID:three\r\nDTSTART;VALUE=DATE:20261216\r\nDTEND;VALUE=DATE:20261219\r\nSUMMARY:Trip\r\nEND:VEVENT\r\n"
            // Every Monday and Thursday, not on 10 Dec; 17 Dec moved to 08:00.
            "BEGIN:VEVENT\r\nUID:four\r\nDTSTART;TZID=Europe/Paris:20261130T073000\r\nDTEND;TZID=Europe/Paris:20261130T080000\r\nRRULE:FREQ=WEEKLY;BYDAY=MO,TH\r\n"
            "EXDATE;TZID=Europe/Paris:20261210T073000\r\nSUMMARY:Gym\r\nEND:VEVENT\r\n"
            "BEGIN:VEVENT\r\nUID:four\r\nRECURRENCE-ID;TZID=Europe/Paris:20261217T073000\r\nDTSTART;TZID=Europe/Paris:20261217T080000\r\nDTEND;TZID=Europe/Paris:20261217T083000\r\n"
            "SUMMARY:Gym (later)\r\nEND:VEVENT\r\n"
            // The third Thursday of every month, for three months from October.
            "BEGIN:VEVENT\r\nUID:five\r\nDTSTART;TZID=Europe/Paris:20261015T180000\r\nRRULE:FREQ=MONTHLY;BYDAY=3TH;COUNT=3\r\nSUMMARY:Club\r\nEND:VEVENT\r\n"
            // Daily until yesterday: not today.
            "BEGIN:VEVENT\r\nUID:six\r\nDTSTART;TZID=Europe/Paris:20261201T120000\r\nRRULE:FREQ=DAILY;UNTIL=20261216T230000Z\r\nSUMMARY:Lunch\r\nEND:VEVENT\r\n"
            // A cancelled one.
            "BEGIN:VEVENT\r\nUID:seven\r\nDTSTART:20261217T100000Z\r\nSTATUS:CANCELLED\r\nSUMMARY:Cancelled\r\nEND:VEVENT\r\n"
            // A yearly birthday.
            "BEGIN:VEVENT\r\nUID:eight\r\nDTSTART;VALUE=DATE:19901217\r\nRRULE:FREQ=YEARLY\r\nSUMMARY:Birthday\r\nEND:VEVENT\r\n"
            "END:VCALENDAR\r\n";
        QString title;
        const QList<Todos::CalendarEvent> events = Ics::eventsOn(ics, QDate(2026, 12, 17), &title);
        QCOMPARE(title, QStringLiteral("Alex Example"));
        QMap<QString, Todos::CalendarEvent> byTitle;
        for (const Todos::CalendarEvent &event : events) byTitle.insert(event.title, event);
        QCOMPARE(byTitle.keys(), QStringList({QStringLiteral("Birthday"), QStringLiteral("Call"), QStringLiteral("Club"), QStringLiteral("Gym (later)"), QStringLiteral("Stand, up meeting"), QStringLiteral("Trip")}));
        QCOMPARE(byTitle.value(QStringLiteral("Stand, up meeting")).start, QDateTime(QDate(2026, 12, 17), QTime(9, 0)));
        QCOMPARE(byTitle.value(QStringLiteral("Call")).start, QDateTime(QDate(2026, 12, 17), QTime(15, 0)));
        QCOMPARE(byTitle.value(QStringLiteral("Call")).end, QDateTime(QDate(2026, 12, 17), QTime(15, 30)));
        QVERIFY(byTitle.value(QStringLiteral("Trip")).allDay);
        QCOMPARE(byTitle.value(QStringLiteral("Club")).start, QDateTime(QDate(2026, 12, 17), QTime(18, 0)));
        // The excluded Thursday and the month after the count ran out.
        const QList<Todos::CalendarEvent> excluded = Ics::eventsOn(ics, QDate(2026, 12, 10));
        QVERIFY(std::none_of(excluded.cbegin(), excluded.cend(), [](const auto &event) { return event.title == QLatin1String("Gym"); }));
        const QList<Todos::CalendarEvent> january = Ics::eventsOn(ics, QDate(2027, 1, 21));
        QVERIFY(std::none_of(january.cbegin(), january.cend(), [](const auto &event) { return event.title == QLatin1String("Club"); }));
        const QList<Todos::CalendarEvent> monday = Ics::eventsOn(ics, QDate(2026, 12, 14));
        QVERIFY(std::any_of(monday.cbegin(), monday.cend(), [](const auto &event) { return event.title == QLatin1String("Gym") && event.start.time() == QTime(7, 30); }));
        QVERIFY(std::any_of(monday.cbegin(), monday.cend(), [](const auto &event) { return event.title == QLatin1String("Lunch"); }));

        QCOMPARE(Ics::feedUrl(QStringLiteral(" webcal://calendar.example/basic.ics ")), QStringLiteral("https://calendar.example/basic.ics"));
        QCOMPARE(Ics::feedUrl(QStringLiteral("file:///etc/passwd")), QString());
    }

    void pageListsAddsAndMarksDone()
    {
        auto *calendar = new FakeCalendar;
        TodosPage page(calendar, memoryFeed(calendar));
        calendar->setParent(&page);
        const QDate today(2026, 12, 17);
        calendar->shownDay = today;
        page.setToday(today);
        page.resize(1100, 800);
        page.show();

        QJsonObject projections;
        projections.insert(prefix + QStringLiteral("old"), note(QStringLiteral("old"), QStringLiteral("Fix the bike")));
        projections.insert(prefix + QStringLiteral("new"), note(QStringLiteral("new"), QStringLiteral("Call Sam"),
                                                             {{QStringLiteral("updated_at"), QStringLiteral("2026-12-12T13:14:42.000Z")},
                                                              {QStringLiteral("calendar_date"), QStringLiteral("2026-12-17")}}));
        projections.insert(prefix + QStringLiteral("hidden"), note(QStringLiteral("hidden"), QStringLiteral("Later"), {{QStringLiteral("visible_from"), QStringLiteral("2026-12-20")}}));
        page.setProjections(projections);

        auto *list = page.findChild<QListView *>(QStringLiteral("todosList"));
        QVERIFY(list);
        QCOMPARE(listedIds(list), QStringList({QStringLiteral("new"), QStringLiteral("old")}));
        QCOMPARE(page.findChild<QLabel *>(QStringLiteral("todosSummary"))->text(), QStringLiteral("2 to-dos · 1 hidden until later"));
        auto *showHidden = page.findChild<QToolButton *>(QStringLiteral("todosShowHidden"));
        QVERIFY(showHidden->isVisible());
        showHidden->click();
        QCOMPARE(listedIds(list).size(), 3);
        showHidden->click();

        // By date: dated ones first.
        auto *sort = page.findChild<QComboBox *>(QStringLiteral("todosSort"));
        sort->setCurrentIndex(sort->findData(QStringLiteral("date")));
        Q_EMIT sort->activated(sort->currentIndex());
        QCOMPARE(listedIds(list).first(), QStringLiteral("new"));

        // The Today card lists the calendar's entries and the to-do due today.
        Todos::CalendarEvent meeting;
        meeting.title = QStringLiteral("Meeting");
        meeting.start = QDateTime(today, QTime(14, 0));
        meeting.end = QDateTime(today, QTime(15, 0));
        calendar->events = {meeting};
        Q_EMIT calendar->changed();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QStringList rows;
        for (QWidget *row : page.findChildren<QWidget *>(QStringLiteral("todosTodayRow"))) rows << row->accessibleName();
        QCOMPARE(rows, QStringList({QStringLiteral("Call Sam"), QStringLiteral("14:00–15:00 Meeting")}));
        auto *fold = page.findChild<QToolButton *>(QStringLiteral("todosTodayFold"));
        fold->click();
        QCOMPARE(page.findChild<QToolButton *>(QStringLiteral("todosTodayTitle"))->text(), QStringLiteral("Today · 1 event · 1 to-do"));
        fold->click();

        // Search.
        auto *search = page.findChild<QLineEdit *>(QStringLiteral("todosSearch"));
        search->setText(QStringLiteral("bike"));
        QCOMPARE(listedIds(list), QStringList({QStringLiteral("old")}));
        search->clear();

        // Adding: the text and its date go to the overview.
        QSignalSpy created(&page, &TodosPage::createRequested);
        auto *add = page.findChild<QLineEdit *>(QStringLiteral("todosAddText"));
        add->setText(QStringLiteral("  Buy a bigger pot "));
        QTest::keyClick(add, Qt::Key_Return);
        QCOMPARE(created.size(), 1);
        const QJsonObject values = created.first().first().toJsonObject();
        QCOMPARE(values.value(QStringLiteral("contents")).toString(), QStringLiteral("Buy a bigger pot"));
        QCOMPARE(values.value(QStringLiteral("priority")).toString(), QStringLiteral("normal"));
        QVERIFY(!values.contains(QStringLiteral("calendar_date")));
        QVERIFY(add->text().isEmpty());

        // Choosing one shows its details; a change goes to the overview.
        QSignalSpy changes(&page, &TodosPage::changeRequested);
        page.selectTodo(QStringLiteral("old"));
        QCOMPARE(page.findChild<QPlainTextEdit *>(QStringLiteral("todosDetailText"))->toPlainText(), QStringLiteral("Fix the bike"));
        auto *priority = page.findChild<QComboBox *>(QStringLiteral("todosDetailPriority"));
        priority->setCurrentIndex(1);
        Q_EMIT priority->activated(1);
        QCOMPARE(changes.size(), 1);
        QCOMPARE(changes.last().at(0).toString(), QStringLiteral("old"));
        QCOMPARE(changes.last().at(1).toJsonObject().value(QStringLiteral("priority")).toString(), QStringLiteral("high"));

        // Done, then Undo.
        page.findChild<QPushButton *>(QStringLiteral("todosDetailDone"))->click();
        QCOMPARE(changes.last().at(0).toString(), QStringLiteral("old"));
        QCOMPARE(changes.last().at(1).toJsonObject(), QJsonObject({{QStringLiteral("deleted"), true}}));
        auto *notice = page.findChild<KMessageWidget *>(QStringLiteral("todosNotice"));
        QVERIFY(notice->text().contains(QStringLiteral("Fix the bike")));
        QAction *undo = notice->findChild<QAction *>(QStringLiteral("todosUndoDone"));
        QVERIFY(undo);
        undo->trigger();
        QCOMPARE(changes.last().at(0).toString(), QStringLiteral("old"));
        QCOMPARE(changes.last().at(1).toJsonObject(), QJsonObject({{QStringLiteral("deleted"), false}}));
    }

    void reminderGoesToTheCalendar()
    {
        auto *calendar = new FakeCalendar;
        TodosPage page(calendar, memoryFeed(calendar));
        calendar->setParent(&page);
        QTimer::singleShot(0, &page, [&page] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            dialog->findChild<QComboBox *>(QStringLiteral("todosReminderRepeat"))->setCurrentIndex(2);
            dialog->accept();
        });
        page.addReminder(QStringLiteral("Stretch"), QDateTime::currentDateTime().addDays(1));
        QCOMPARE(calendar->added.size(), 1);
        QCOMPARE(calendar->added.first().title, QStringLiteral("Stretch"));
        QCOMPARE(calendar->added.first().repeat, Todos::Repeat::Weekdays);
        QCOMPARE(calendar->added.first().calendarId, QStringLiteral("work"));
        QVERIFY(page.findChild<KMessageWidget *>(QStringLiteral("todosNotice"))->text().startsWith(QStringLiteral("Reminder saved")));
    }
};

QTEST_MAIN(TodosPageTest)
#include "todospagetest.moc"
