// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// A Shift tap: Shift pressed and let go on its own within tapMilliseconds, with no other key, click
// or wheel turn meanwhile, and not in a text field. On a PDF or an HTML page one tap starts drawing
// as the pencil does and the next saves the drawing and ends it (Part::shiftTapped), so Shift held,
// or Shift with a click or another key, stays plain Shift (a Shift-click still extends the
// selection). Thoughts Web has the same rule (thoughts-server web/js/shift-tap.js).
//
// This watches the keys Qt hears, in every window of the application. Keys a web view has (an HTML
// page with the keyboard) never reach Qt: the page counts its own taps by the same rule
// (part/html-live/draw.js "listen") and the Part asks it for them.
#include "okularpart_export.h"

#include <QElapsedTimer>
#include <QObject>

class QWidget;

namespace Thoughts
{
class OKULARPART_EXPORT ShiftTap : public QObject
{
    Q_OBJECT
public:
    static constexpr int tapMilliseconds = 800;

    // The one watcher of the application's events, made on first use.
    static ShiftTap *instance();
    // Whether keys typed in @p widget are text: a field that takes text (not a read-only one).
    static bool isTextField(const QWidget *widget);

    // The rule itself, at @p milliseconds of a clock (events give it theirs).
    void shiftDown(qint64 milliseconds, bool counts);
    // Whether this is a tap; then tapped is emitted (after the event that let go) for @p window.
    bool shiftUp(qint64 milliseconds, QWidget *window = nullptr);
    // Another key, a click, a wheel turn, the application left: what was pressed is no tap.
    void cancel();

Q_SIGNALS:
    // @p window: the window that had the keys (each document takes only its own window's taps).
    void tapped(QWidget *window);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    explicit ShiftTap(QObject *parent);
    qint64 now() const;
    QElapsedTimer m_clock;
    // When Shift went down for what may be a tap; -1 when there is none.
    qint64 m_downAt = -1;
    void tap(QWidget *window);
};
}
