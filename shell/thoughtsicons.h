// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QColor>
#include <QIcon>
#include <QPixmap>

/**
 * The phone's icons (Material symbols and the ones drawn for Thoughts), drawn in a given colour so
 * they follow light and dark mode. The Library window's tabs and the To-dos page use them.
 */
namespace Thoughts::Icons
{
enum class Name {
    Projects, // The phone's Library tab: stacked books.
    Todos, // A calendar page with a check and a reminder bell.
    Diary, // A closed diary with a ribbon and a clasp.
    Annotations, // A speech bubble.
    Review, // Stacked cards.
    StartReview, // Stacked cards with a play triangle: go through the due cards.
    Calendar,
    Clock,
    Reminder,
    ReminderAdd,
    TodayTodo,
    Place,
    Attachment,
    Hidden,
    Flag,
    Check,
    Add,
    OpenExternal,
    FoldDown,
    FoldUp,
};

QPixmap pixmap(Name name, const QColor &color, int size, qreal devicePixelRatio);
// An icon in @p color; when @p selectedColor is valid, its On state (a selected tab) uses that.
QIcon icon(Name name, const QColor &color, const QColor &selectedColor = QColor());
}
