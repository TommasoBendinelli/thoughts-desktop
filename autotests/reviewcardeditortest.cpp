/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../shell/reviewcardeditor.h"
#include "reviewlinkeddocument.h"
#include <QTest>
#include <QJsonObject>
#include <QJsonDocument>
#include <QDir>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QFile>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QJsonArray>
#include <QListWidget>
#include <QToolButton>
#include <QApplication>
#include <QMessageBox>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <algorithm>

using namespace Thoughts;
using ReviewTestFixtures::LinkedDocument;
class ReviewCardEditorTest : public QObject
{
    Q_OBJECT
private:
    const QString path = QStringLiteral(KDESRCDIR "data/simple-multipage.pdf");
    ReviewCard card() {
        QFile pdf(path);
        if (!pdf.open(QIODevice::ReadOnly)) return {};
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(pdf.readAll(), QCryptographicHash::Sha256).toHex());
        return {QJsonObject{{QStringLiteral("schema_version"), 4}, {QStringLiteral("status"), QStringLiteral("approved")},
            {QStringLiteral("primary"), QJsonObject{{QStringLiteral("page"), 1}, {QStringLiteral("pdf_sha256"), hash},
                {QStringLiteral("question"), QStringLiteral("What is on these pages?")},
                {QStringLiteral("regions"), QJsonArray{QJsonObject{{QStringLiteral("page"), 1}, {QStringLiteral("rect"), QJsonArray{.1, .2, .5, .4}}},
                                                       QJsonObject{{QStringLiteral("page"), 2}, {QStringLiteral("rect"), QJsonArray{.1, .1, .7, .3}}}}}}}}};
    }
    QPoint point(QWidget *canvas, double x, double y) {
        QSizeF size(595.276, 841.89);
        size.scale(QSizeF(canvas->width() - 24, canvas->height() - 24), Qt::KeepAspectRatio);
        return QPoint(qRound((canvas->width() - size.width()) / 2 + x * size.width()), qRound((canvas->height() - size.height()) / 2 + y * size.height()));
    }
    void drag(QWidget *canvas, QPoint from, QPoint to) {
        QTest::mousePress(canvas, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(canvas, to);
        QTest::mouseRelease(canvas, Qt::LeftButton, Qt::NoModifier, to);
    }
    // The selected part's bin on the page: beside its top-right corner.
    QPoint binPoint(QWidget *canvas, const QVariant &area) {
        const auto rect = area.toMap().value(QStringLiteral("rect")).toList();
        return point(canvas, rect[2].toDouble(), rect[1].toDouble()) + QPoint(8 + 13, 13);
    }
    QString partLabel(QListWidget *parts, int row) {
        auto *label = parts->itemWidget(parts->item(row))->findChild<QLabel *>();
        return label ? label->text() : QString();
    }
    // A card marked in a note over two pages; line 7 runs on past the page break.
    struct MarkedNote {
        QTemporaryDir dir;
        LinkedDocument doc;
        QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QByteArray unmarked = QByteArray("\\documentclass{article}\n\\begin{document}\nOpening sentence outside the card.\nAlpha bravo charlie delta.\n\n"
                                         "Echo foxtrot golf hotel, which runs on past the page break.\n\nIndia juliet kilo lima.\nClosing sentence after the card.\n\\end{document}\n");
        QByteArray marked;
        bool build() {
            const QByteArray start = "\\ReviewCardMaskStart{" + id.toUtf8() + "}{0}%\n", end = "\\ReviewCardMaskEnd{" + id.toUtf8() + "}{0}%\n";
            marked = QByteArray("\\documentclass{article}\n\\begin{document}\nOpening sentence outside the card.\n") + start + "Alpha bravo charlie delta.\n\n"
                     "Echo foxtrot golf hotel, which runs on past the page break.\n\nIndia juliet kilo lima.\n" + end
                     + "Closing sentence after the card.\n\\end{document}\n";
            const QList<QList<LinkedDocument::Line>> pages {
                {{QStringLiteral("Opening sentence outside the card."), 3, 100}, {QStringLiteral("Alpha bravo charlie delta."), 5, 200},
                 {QStringLiteral("Echo foxtrot golf hotel,"), 7, 300}},
                {{QStringLiteral("which runs on past the page break."), 7, 100}, {QStringLiteral("India juliet kilo lima."), 9, 200},
                 {QStringLiteral("Closing sentence after the card."), 11, 300}}};
            if (!dir.isValid() || !doc.build(dir.path(), marked, pages)) return false;
            // Tight regions, as the server draws them: their right edge cuts words.
            const auto region = [](int page, double from, double to) {
                return QJsonObject{{QStringLiteral("page"), page}, {QStringLiteral("rect"), QJsonArray{0.0, (from - 18) / 842.0, 0.2, (to + 8) / 842.0}}};
            };
            const QJsonArray regions{region(1, 200, 300), region(2, 100, 100), region(2, 200, 200)};
            const QJsonObject record{{QStringLiteral("schema_version"), 4}, {QStringLiteral("card_type"), QStringLiteral("visual_region")},
                {QStringLiteral("card_id"), id}, {QStringLiteral("status"), QStringLiteral("approved")}, {QStringLiteral("revision"), 1},
                {QStringLiteral("primary"), QJsonObject{{QStringLiteral("pdf_stem"), QStringLiteral("paper")}, {QStringLiteral("pdf_sha256"), doc.pdfSha},
                    {QStringLiteral("page"), 1}, {QStringLiteral("rect"), regions.first().toObject().value(QStringLiteral("rect"))},
                    {QStringLiteral("regions"), regions}, {QStringLiteral("page_visual_sha256"), QString(64, QLatin1Char('b'))},
                    {QStringLiteral("question"), QStringLiteral("What runs on?")},
                    {QStringLiteral("source_anchor"), readReviewSourceAnchor(doc.sourceId, marked, id).anchor}}}};
            return ReviewTestFixtures::writeFixtureObject(dir.filePath(QStringLiteral("reviews/cards/%1.json").arg(id)), record);
        }
        ReviewCard card(ReviewStore &store) const {
            const auto cards = store.cards();
            return *std::find_if(cards.cbegin(), cards.cend(), [this](const ReviewCard &card) { return card.id() == id; });
        }
    };
private Q_SLOTS:
    // The bin (30 Nov 2026): on the selected part, on every row of the parts list, Remove Part and
    // Delete. Without a part the card has no answer: the last one is not removed without asking.
    void binRemovesAnyPartAndAsksBeforeTheLast() {
        ReviewCardEditorOptions options;
        int removals = 0;
        bool retired = true;
        options.removeCard = [&](bool retire, QString *) { ++removals; retired = retire; return true; };
        ReviewCardEditor editor(card(), path, [](const QVariantList &, const QString &, int, QString *) { return true; }, options);
        editor.show();
        QVERIFY(QTest::qWaitForWindowExposed(&editor));
        auto *canvas = editor.findChild<QWidget *>(QStringLiteral("reviewCardRegionCanvas"));
        auto *parts = editor.findChild<QListWidget *>(QStringLiteral("reviewCardParts"));
        auto *remove = editor.findChild<QPushButton *>(QStringLiteral("reviewCardRemoveArea"));
        QVERIFY(canvas && parts && remove);
        QCOMPARE(remove->text(), QStringLiteral("Remove Part"));
        QVERIFY(!remove->icon().isNull());
        QCOMPARE(parts->count(), 2);
        QCOMPARE(partLabel(parts, 0), QStringLiteral("Page 1"));
        QCOMPARE(partLabel(parts, 1), QStringLiteral("Page 2"));
        QCOMPARE(parts->currentRow(), 0);
        QVERIFY(!editor.onlyRemoved());
        if (const QString screenshot = qEnvironmentVariable("THOUGHTS_CARD_EDITOR_BIN_SCREENSHOT"); !screenshot.isEmpty()) QVERIFY(editor.grab().save(screenshot));
        // The bin beside the selected part on the page.
        QTest::mouseClick(canvas, Qt::LeftButton, Qt::NoModifier, binPoint(canvas, editor.areas().first()));
        QCOMPARE(editor.areas().size(), 1);
        QCOMPARE(editor.removedAreas().size(), 1);
        QCOMPARE(editor.removedAreas().first().toMap().value(QStringLiteral("page")).toInt(), 1);
        QVERIFY(editor.onlyRemoved());
        QCOMPARE(parts->count(), 1);
        QCOMPARE(partLabel(parts, 0), QStringLiteral("Page 2"));
        QVERIFY(editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->isEnabled());

        QStringList asked;
        int step = 0;
        QTimer driver;
        driver.setInterval(30);
        QObject::connect(&driver, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || box->objectName() != QLatin1String("reviewCardLastPart") || asked.size() > step) return;
            asked.append(box->text());
            QMetaObject::invokeMethod(box->findChild<QPushButton *>(step == 0 ? QStringLiteral("reviewCardLastPartCancel") : QStringLiteral("reviewCardLastPartDelete")),
                                      "click", Qt::QueuedConnection);
        });
        driver.start();
        // The last part's bin in the list (its page is not shown): asked first; Cancel keeps it.
        parts->itemWidget(parts->item(0))->findChild<QToolButton *>(QStringLiteral("reviewCardRemovePart"))->click();
        QTRY_COMPARE(asked.size(), 1);
        QVERIFY(asked.first().contains(QStringLiteral("last part")));
        QTRY_VERIFY(!qobject_cast<QMessageBox *>(QApplication::activeModalWidget()));
        QCOMPARE(editor.areas().size(), 1);
        QCOMPARE(removals, 0);
        QVERIFY(editor.isVisible());
        // Delete on the page asks again; Delete Card removes the card and closes the editor.
        step = 1;
        editor.showArea(0);
        canvas->setFocus();
        QTest::keyClick(canvas, Qt::Key_Delete);
        QTRY_COMPARE(editor.result(), int(QDialog::Accepted));
        driver.stop();
        QCOMPARE(asked.size(), 2);
        QCOMPARE(removals, 1);
        QVERIFY(!retired);
        QVERIFY(editor.removedCard());

        // A new card's editor (no card to remove) removes its last area without asking; an area
        // drawn, moved or resized is no longer a removal only.
        ReviewCardEditor fresh(card(), path, {});
        fresh.show();
        QVERIFY(QTest::qWaitForWindowExposed(&fresh));
        auto *freshCanvas = fresh.findChild<QWidget *>(QStringLiteral("reviewCardRegionCanvas"));
        fresh.findChild<QPushButton *>(QStringLiteral("reviewCardRemoveArea"))->click();
        QVERIFY(fresh.onlyRemoved());
        drag(freshCanvas, point(freshCanvas, .2, .6), point(freshCanvas, .6, .7));
        QVERIFY(!fresh.onlyRemoved());
        fresh.showArea(1);
        fresh.findChild<QPushButton *>(QStringLiteral("reviewCardRemoveArea"))->click();
        fresh.showArea(0);
        fresh.findChild<QPushButton *>(QStringLiteral("reviewCardRemoveArea"))->click();
        QCOMPARE(fresh.areas().size(), 0);
        QVERIFY(!fresh.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->isEnabled());
        QVERIFY(!fresh.findChild<QPushButton *>(QStringLiteral("reviewCardEditSource")));
    }
    // Saving after a part of a card marked in a note was removed moves the card's markers off that
    // part's lines (the kept parts cut words, which linking them again refused).
    void removingAPartOfAMarkedCardMovesItsMarkers() {
        MarkedNote note;
        QVERIFY(note.build());
        ReviewStore store(note.dir.path());
        const ReviewCard card = note.card(store);
        QCOMPARE(card.regions().size(), 3);
        bool removed = false, saved = false;
        QTimer driver;
        driver.setInterval(30);
        QObject::connect(&driver, &QTimer::timeout, this, [&] {
            auto *editor = qobject_cast<ReviewCardEditor *>(QApplication::activeModalWidget());
            if (!editor || !editor->isVisible() || saved) return;
            auto *parts = editor->findChild<QListWidget *>(QStringLiteral("reviewCardParts"));
            if (!removed) {
                // The part at the bottom of page 2: "India juliet kilo lima."
                QVERIFY(parts->count() >= 2);
                QVERIFY(partLabel(parts, parts->count() - 1).startsWith(QStringLiteral("Page 2")));
                removed = true;
                parts->itemWidget(parts->item(parts->count() - 1))->findChild<QToolButton *>(QStringLiteral("reviewCardRemovePart"))->click();
                return;
            }
            if (!editor->onlyRemoved()) return;
            saved = true;
            QMetaObject::invokeMethod(editor->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save), "click", Qt::QueuedConnection);
        });
        driver.start();
        const bool edited = editReviewCardAreas(nullptr, store, note.dir.path(), card, note.doc.pdfPath, false, false, true, note.doc.bundle);
        driver.stop();
        QVERIFY(edited);
        QCOMPARE(note.doc.current(), markReviewSourceRanges(note.doc.sourceId, note.unmarked, {{4, 6}}, note.id).replacement);
        const ReviewCard changed = note.card(store);
        QCOMPARE(changed.question(), QStringLiteral("What runs on?"));
        QCOMPARE(changed.regions().size(), card.regions().size() - 1);
        QCOMPARE(changed.linkingState(), QStringLiteral("linked"));
    }
    // Edit in VS Code opens the note's source at the card's start marker; a card on a PDF without
    // source has the button disabled, saying why.
    void editInVsCodeOpensTheCardsMarkers() {
        MarkedNote note;
        QVERIFY(note.build());
        ReviewStore store(note.dir.path());
        QStringList opened;
        setReviewSourceOpener([&opened](const QString &path, int line, QString *) { opened.append(QStringLiteral("%1:%2").arg(path).arg(line)); return true; });
        QString tooltip, notice;
        bool enabled = false;
        QTimer driver;
        driver.setInterval(30);
        QObject::connect(&driver, &QTimer::timeout, this, [&] {
            auto *editor = qobject_cast<ReviewCardEditor *>(QApplication::activeModalWidget());
            if (!editor || !editor->isVisible()) return;
            auto *button = editor->findChild<QPushButton *>(QStringLiteral("reviewCardEditSource"));
            if (!button) { editor->reject(); return; }
            tooltip = button->toolTip();
            enabled = button->isEnabled();
            if (enabled) button->click();
            notice = editor->findChild<QLabel *>(QStringLiteral("reviewCardEditError"))->text();
            editor->reject();
        });
        driver.start();
        QVERIFY(!editReviewCardAreas(nullptr, store, note.dir.path(), note.card(store), note.doc.pdfPath, false, false, true, note.doc.bundle));
        QTRY_VERIFY(!tooltip.isEmpty());
        QVERIFY(enabled);
        QCOMPARE(opened, QStringList{QStringLiteral("%1:4").arg(note.doc.sourcePath)});
        QVERIFY2(tooltip.contains(QStringLiteral("main.tex, line 4")), qPrintable(tooltip));
        QVERIFY2(notice.contains(QStringLiteral("Opened main.tex, line 4 in VS Code")), qPrintable(notice));
        // The editor stays open after it (the user may still change the question), and VS Code saves on its own.
        QCOMPARE(note.doc.current(), note.marked);

        // A card on a PDF without source.
        QTemporaryDir docs;
        QFile pdf(path);
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(pdf.readAll(), QCryptographicHash::Sha256).toHex());
        const QString cardId = QStringLiteral("00000000-0000-4000-8000-0000000000d2");
        QVERIFY(ReviewTestFixtures::writeFixtureObject(docs.filePath(QStringLiteral("reviews/cards/%1.json").arg(cardId)), QJsonObject{
            {QStringLiteral("schema_version"), 3}, {QStringLiteral("card_type"), QStringLiteral("visual_region")}, {QStringLiteral("card_id"), cardId},
            {QStringLiteral("status"), QStringLiteral("approved")}, {QStringLiteral("revision"), 1},
            {QStringLiteral("primary"), QJsonObject{{QStringLiteral("pdf_stem"), QStringLiteral("simple-multipage")}, {QStringLiteral("pdf_sha256"), hash},
                {QStringLiteral("page"), 1}, {QStringLiteral("rect"), QJsonArray{.1, .2, .5, .4}},
                {QStringLiteral("page_visual_sha256"), QString(64, QLatin1Char('b'))}, {QStringLiteral("question"), QStringLiteral("What is on this page?")}}}}));
        ReviewStore pdfStore(docs.path());
        tooltip.clear();
        opened.clear();
        QVERIFY(!editReviewCardAreas(nullptr, pdfStore, docs.path(), pdfStore.cards().first(), path, false, false, true));
        driver.stop();
        setReviewSourceOpener({});
        QVERIFY(!enabled);
        QVERIFY(opened.isEmpty());
        QVERIFY2(tooltip.contains(QStringLiteral("no text to edit")), qPrintable(tooltip));
    }
    void editQuestionAndResizeAcrossPages() {
        const auto original = card();
        int saves = 0;
        QVariantList savedRegions;
        QString savedQuestion;
        ReviewCardEditor editor(original, path, [&](const auto &regions, const auto &question, int pages, QString *) {
            ++saves; savedRegions = regions; savedQuestion = question; return pages >= 2;
        });
        editor.show();
        QVERIFY(QTest::qWaitForWindowExposed(&editor));
        auto *canvas = editor.findChild<QWidget *>(QStringLiteral("reviewCardRegionCanvas"));
        auto *question = editor.findChild<QPlainTextEdit *>(QStringLiteral("reviewCardQuestion"));
        auto *save = editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save);
        QVERIFY(canvas && question && save->isEnabled());
        QCOMPARE(editor.regions(), original.regions());
        question->setPlainText(QString());
        QVERIFY(!save->isEnabled());
        question->setPlainText(QStringLiteral("Revised question?"));
        drag(canvas, point(canvas, .5, .4), point(canvas, .65, .5));
        const auto edited = editor.regions().first().toMap().value(QStringLiteral("rect")).toList();
        QVERIFY(qAbs(edited[2].toDouble() - .65) < .004);
        QVERIFY(qAbs(edited[3].toDouble() - .5) < .004);
        QCOMPARE(editor.regions().at(1), original.regions().at(1));
        editor.findChild<QSpinBox *>(QStringLiteral("reviewCardPage"))->setValue(2);
        drag(canvas, point(canvas, .3, .2), point(canvas, .4, .3));
        QVERIFY(editor.regions().at(1) != original.regions().at(1));
        drag(canvas, point(canvas, .2, .6), point(canvas, .7, .8));
        QCOMPARE(editor.regions().size(), 3);
        editor.findChild<QPushButton *>(QStringLiteral("reviewCardRemoveArea"))->click();
        QCOMPARE(editor.regions().size(), 2);
        const QString screenshot = qEnvironmentVariable("THOUGHTS_CARD_EDITOR_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(editor.grab().save(screenshot));
        save->click();
        QCOMPARE(saves, 1);
        QCOMPARE(savedQuestion, QStringLiteral("Revised question?"));
        QCOMPARE(savedRegions, editor.regions());
        QCOMPARE(editor.result(), int(QDialog::Accepted));
    }
    void cancelAndConflictsDoNotDiscardDraft() {
        int saves = 0;
        ReviewCardEditor editor(card(), path, [&](const auto &, const auto &, int, QString *error) {
            ++saves; *error = QStringLiteral("This card changed during editing."); return false;
        });
        editor.show();
        auto *question = editor.findChild<QPlainTextEdit *>(QStringLiteral("reviewCardQuestion"));
        question->setPlainText(QStringLiteral("Keep this draft"));
        editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->click();
        QCOMPARE(saves, 1);
        QVERIFY(editor.isVisible());
        QCOMPARE(editor.question(), QStringLiteral("Keep this draft"));
        QVERIFY(editor.findChild<QLabel *>(QStringLiteral("reviewCardEditError"))->text().contains(QStringLiteral("changed")));
        editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Cancel)->click();
        QCOMPARE(saves, 1);
        QCOMPARE(editor.result(), int(QDialog::Rejected));
    }
    void stalePdfCannotBeEdited() {
        auto stale = card();
        auto primary = stale.record.value(QStringLiteral("primary")).toObject();
        primary.insert(QStringLiteral("pdf_sha256"), QString(64, QLatin1Char('f')));
        stale.record.insert(QStringLiteral("primary"), primary);
        ReviewCardEditor editor(stale, path, {});
        QVERIFY(!editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->isEnabled());
        QVERIFY(!editor.findChild<QLabel *>(QStringLiteral("reviewCardEditError"))->text().isEmpty());
    }
    void areaFailureTextNamesTheArea() {
        const QList<ReviewArea> areas{{1, QRectF(.1, .1, .5, .1)}, {5, QRectF(.1, .5, .5, .1)}, {6, QRectF(.1, .5, .5, .1)}};
        QCOMPARE(reviewAreaFailureText(areas, 1, QStringLiteral("no text")), QStringLiteral("Area 2 of 3 (page 5) can't be linked to source text: no text"));
        QCOMPARE(reviewAreaFailureText({areas.first()}, 0, QStringLiteral("no text")), QStringLiteral("The area on page 1 can't be linked to source text: no text"));
        QCOMPARE(reviewAreaFailureText(areas, -1, QStringLiteral("Sync first.")), QStringLiteral("The card can't be linked to source text: Sync first."));
        // The first area keeps its text-selection kind only while it is unchanged.
        const ReviewArea selection{2, QRectF(QPointF(.1, .2), QPointF(.6, .3)), true};
        const QVariantList regions{QVariantMap{{QStringLiteral("page"), 2}, {QStringLiteral("rect"), QVariantList{.1, .2, .6, .3}}},
                                   QVariantMap{{QStringLiteral("page"), 2}, {QStringLiteral("rect"), QVariantList{.1, .2, .6, .35}}}};
        const auto parsed = reviewAreasFromRegions(regions, selection);
        QCOMPARE(parsed.size(), 2);
        QVERIFY(parsed[0].textSelection);
        QVERIFY(!parsed[1].textSelection);
    }
    void exactStartingAreasAreNotMerged() {
        ReviewCardEditorOptions options;
        options.title = QStringLiteral("Add Review Card");
        options.saveText = QStringLiteral("Add Card");
        options.useAreas = true;
        // Two touching areas would be one mask block; as answer areas they stay two.
        options.areas = {QVariantMap{{QStringLiteral("page"), 1}, {QStringLiteral("rect"), QVariantList{.1, .2, .5, .3}}},
                         QVariantMap{{QStringLiteral("page"), 1}, {QStringLiteral("rect"), QVariantList{.1, .3, .5, .4}}}};
        options.page = 1;
        ReviewCardEditor editor(card(), path, {}, options);
        QCOMPARE(editor.windowTitle(), QStringLiteral("Add Review Card"));
        QCOMPARE(editor.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->text(), QStringLiteral("Add Card"));
        QCOMPARE(editor.regions(), options.areas);
        QCOMPARE(editor.areas().size(), 2);
    }
    void newCardIsNotSavedWhileAnAreaCannotBeLinked() {
        // A PDF without installed source information: every Add Card is refused with the reason.
        QTemporaryDir docs;
        QFile pdf(path);
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(pdf.readAll(), QCryptographicHash::Sha256).toHex());
        const ReviewArea first{1, QRectF(QPointF(.1, .1), QPointF(.6, .2))};
        QStringList messages;
        int step = 0;
        QTimer driver;
        driver.setInterval(30);
        QObject::connect(&driver, &QTimer::timeout, this, [&] {
            QWidget *modal = QApplication::activeModalWidget();
            if (!modal) return;
            if (auto *box = qobject_cast<QMessageBox *>(modal); box && box->objectName() == QLatin1String("reviewAreaFailure")) {
                messages.append(box->text());
                // A card with several areas is never saved for placing its markers by hand.
                QVERIFY(!box->findChild<QPushButton *>(QStringLiteral("reviewAreaPlaceByHand")));
                // Clicks are queued: the driver's timer does not fire again inside its own slot.
                QMetaObject::invokeMethod(box->findChild<QPushButton *>(step == 0 ? QStringLiteral("reviewAreaAdjust") : QStringLiteral("reviewAreaCancel")),
                                          "click", Qt::QueuedConnection);
                ++step;
                return;
            }
            auto *editor = qobject_cast<ReviewCardEditor *>(modal);
            if (!editor || !editor->isVisible()) return;
            if (editor->findChild<QWidget *>(QStringLiteral("reviewCardRegionCanvas"))->width() < 300) return;
            if (step == 0 && editor->areas().size() == 1) {
                // A second area on page 2.
                editor->findChild<QSpinBox *>(QStringLiteral("reviewCardPage"))->setValue(2);
                auto *canvas = editor->findChild<QWidget *>(QStringLiteral("reviewCardRegionCanvas"));
                drag(canvas, point(canvas, .2, .2), point(canvas, .6, .3));
                QCOMPARE(editor->areas().size(), 2);
                QMetaObject::invokeMethod(editor->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save), "click", Qt::QueuedConnection);
            } else if (step == 1 && messages.size() == 1 && editor->findChild<QLabel *>(QStringLiteral("reviewCardEditError"))->text() == messages.value(0)) {
                // Adjust Areas kept the editor open with both areas and the reason; try again.
                QCOMPARE(editor->areas().size(), 2);
                ++step;
                QMetaObject::invokeMethod(editor->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save), "click", Qt::QueuedConnection);
            }
        });
        driver.start();
        NewReviewCardAreas result;
        const bool chosen = chooseNewReviewCardAreas(nullptr, docs.path(), docs.filePath(QStringLiteral("bundle")), path, hash,
            QUuid::createUuid().toString(QUuid::WithoutBraces), first, QStringLiteral("What is shown?"), &result);
        driver.stop();
        QVERIFY(!chosen);
        QCOMPARE(step, 3);
        QCOMPARE(messages.size(), 2);
        QCOMPARE(messages[0], QStringLiteral("The card can't be linked to source text: Sync this document to install its verified source information."));
    }
    // The Cards list's Edit… offers the card's kind (its menu no longer does, 23 Nov 2026) and
    // records a kind chosen once saved; a direct editor has no Kind row.
    void editOffersTheCardsKind() {
        QTemporaryDir docs;
        QVERIFY(docs.isValid());
        QFile pdf(path);
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(pdf.readAll(), QCryptographicHash::Sha256).toHex());
        const QString cardId = QStringLiteral("00000000-0000-4000-8000-0000000000d1");
        const QJsonObject record{{QStringLiteral("schema_version"), 3}, {QStringLiteral("card_type"), QStringLiteral("visual_region")},
                                 {QStringLiteral("card_id"), cardId}, {QStringLiteral("status"), QStringLiteral("approved")}, {QStringLiteral("revision"), 1},
                                 {QStringLiteral("primary"), QJsonObject{{QStringLiteral("pdf_stem"), QStringLiteral("simple-multipage")}, {QStringLiteral("pdf_sha256"), hash},
                                                                         {QStringLiteral("page"), 1}, {QStringLiteral("rect"), QJsonArray{.1, .2, .5, .4}},
                                                                         {QStringLiteral("page_visual_sha256"), QString(64, QLatin1Char('b'))},
                                                                         {QStringLiteral("question"), QStringLiteral("What is on this page?")}}}};
        QVERIFY(QDir().mkpath(docs.filePath(QStringLiteral("reviews/cards"))));
        QFile file(docs.filePath(QStringLiteral("reviews/cards/%1.json").arg(cardId)));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(record).toJson());
        file.close();
        ReviewStore store(docs.path());
        const auto cardOf = [&store, &cardId] {
            const auto cards = store.cards();
            return *std::find_if(cards.cbegin(), cards.cend(), [&cardId](const ReviewCard &card) { return card.id() == cardId; });
        };
        const ReviewCard stored = cardOf();
        QCOMPARE(stored.reviewKind, QStringLiteral("knowledge"));
        {
            ReviewCardEditor plain(stored, path, {});
            QVERIFY(!plain.findChild<QComboBox *>(QStringLiteral("reviewCardKind")));
            QVERIFY(plain.kind().isEmpty());
        }
        QStringList offered;
        QString initial;
        bool saved = false;
        QTimer driver;
        driver.setInterval(30);
        QObject::connect(&driver, &QTimer::timeout, this, [&] {
            auto *editor = qobject_cast<ReviewCardEditor *>(QApplication::activeModalWidget());
            if (!editor || !editor->isVisible() || saved) return;
            auto *kind = editor->findChild<QComboBox *>(QStringLiteral("reviewCardKind"));
            if (!kind) { editor->reject(); return; }
            for (int index = 0; index < kind->count(); ++index) offered.append(kind->itemText(index));
            initial = kind->currentData().toString();
            QVERIFY(editor->kind().isEmpty());
            kind->setCurrentIndex(kind->findData(QStringLiteral("project")));
            QCOMPARE(editor->kind(), QStringLiteral("project"));
            saved = true;
            QMetaObject::invokeMethod(editor->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save), "click", Qt::QueuedConnection);
        });
        driver.start();
        const bool edited = editReviewCardAreas(nullptr, store, docs.path(), stored, path, false, false, true);
        driver.stop();
        QVERIFY(edited);
        // No Project holds it: Knowledge card or Project card.
        QCOMPARE(offered, (QStringList{QStringLiteral("Knowledge card"), QStringLiteral("Project card")}));
        QCOMPARE(initial, QStringLiteral("knowledge"));
        const ReviewCard changed = cardOf();
        QCOMPARE(changed.reviewKind, QStringLiteral("project"));
        QCOMPARE(changed.reviewKindSource, QStringLiteral("card"));
        QCOMPARE(changed.question(), QStringLiteral("What is on this page?"));
    }
};
QTEST_MAIN(ReviewCardEditorTest)
#include "reviewcardeditortest.moc"
