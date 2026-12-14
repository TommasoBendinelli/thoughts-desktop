// SPDX-License-Identifier: GPL-2.0-or-later
#include "shifttap.h"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QKeyEvent>
#include <QKeySequenceEdit>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QTextEdit>

#include <utility>

namespace Thoughts
{
ShiftTap::ShiftTap(QObject *parent)
    : QObject(parent)
{
    m_clock.start();
}

ShiftTap *ShiftTap::instance()
{
    static QPointer<ShiftTap> watcher;
    if (!watcher && qApp) {
        watcher = new ShiftTap(qApp);
        qApp->installEventFilter(watcher);
    }
    return watcher;
}

bool ShiftTap::isTextField(const QWidget *widget)
{
    // The field itself or what holds it (a combo box's line, a text edit's viewport).
    for (const QWidget *at = widget; at; at = at->isWindow() ? nullptr : at->parentWidget()) {
        if (const auto *line = qobject_cast<const QLineEdit *>(at)) return !line->isReadOnly();
        if (const auto *text = qobject_cast<const QTextEdit *>(at)) return !text->isReadOnly();
        if (const auto *plain = qobject_cast<const QPlainTextEdit *>(at)) return !plain->isReadOnly();
        if (qobject_cast<const QAbstractSpinBox *>(at) || qobject_cast<const QKeySequenceEdit *>(at)) return true;
        if (const auto *combo = qobject_cast<const QComboBox *>(at)) return combo->isEditable();
    }
    return false;
}

qint64 ShiftTap::now() const
{
    return m_clock.elapsed();
}

void ShiftTap::shiftDown(qint64 milliseconds, bool counts)
{
    m_downAt = counts ? milliseconds : -1;
}

bool ShiftTap::shiftUp(qint64 milliseconds, QWidget *window)
{
    const qint64 downAt = std::exchange(m_downAt, -1);
    if (downAt < 0 || milliseconds - downAt > tapMilliseconds) return false;
    tap(window);
    return true;
}

void ShiftTap::tap(QWidget *window)
{
    // After the event that let go has gone where it goes.
    QPointer<QWidget> where(window);
    QMetaObject::invokeMethod(
        this,
        [this, where] {
            if (where) Q_EMIT tapped(where);
        },
        Qt::QueuedConnection);
}

void ShiftTap::cancel()
{
    m_downAt = -1;
}

bool ShiftTap::eventFilter(QObject *watched, QEvent *event)
{
    switch (event->type()) {
    case QEvent::ShortcutOverride:
    case QEvent::KeyPress: {
        // (Each event may come here more than once: it is offered to the window, then to the widget
        // with the focus and those holding it.)
        const auto *key = static_cast<const QKeyEvent *>(event);
        if (key->key() != Qt::Key_Shift) {
            cancel();
            break;
        }
        // Held: Windows repeats the press.
        if (key->isAutoRepeat() || event->type() != QEvent::KeyPress) break;
        const bool chord = key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
        shiftDown(now(),
                  !chord && QGuiApplication::mouseButtons() == Qt::NoButton && !QApplication::activeModalWidget() && !QApplication::activePopupWidget()
                      && !isTextField(QApplication::focusWidget()));
        break;
    }
    case QEvent::KeyRelease: {
        const auto *key = static_cast<const QKeyEvent *>(event);
        // Qt hears the keys of its active window (a web view's go to the page).
        if (key->key() == Qt::Key_Shift && !key->isAutoRepeat()) shiftUp(now(), QApplication::activeWindow());
        break;
    }
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::NonClientAreaMouseButtonPress:
    case QEvent::NonClientAreaMouseButtonDblClick:
    case QEvent::Wheel:
    case QEvent::TabletPress:
    case QEvent::TouchBegin:
    case QEvent::ApplicationDeactivate:
        cancel();
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}
}
