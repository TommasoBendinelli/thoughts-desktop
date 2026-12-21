// SPDX-License-Identifier: GPL-2.0-or-later
// Share › As PDF… on the Mac: the system's sharing picker (AirDrop, Mail, Messages, Notes…) for the
// PDF's file, pointing at the tab it was asked from.
#include "documentshare.h"

#include <QFileInfo>
#include <QRect>
#include <QString>
#include <QWidget>

#import <AppKit/AppKit.h>

namespace
{
// The picker shown last: kept until the next one, as AppKit does not promise to keep it while
// its menu is open.
NSSharingServicePicker *shownPicker = nil;
}

bool Thoughts::DocumentShare::showMacSharingPicker(QWidget *window, const QString &path, const QRect &anchor)
{
    QWidget *top = window ? window->window() : nullptr;
    NSView *view = top ? reinterpret_cast<NSView *>(top->winId()) : nil;
    if (!view || !view.window) {
        return false;
    }
    NSURL *file = [NSURL fileURLWithPath:QFileInfo(path).absoluteFilePath().toNSString()];
    if (!file) {
        return false;
    }
    NSSharingServicePicker *picker = [[NSSharingServicePicker alloc] initWithItems:@[file]];
#if !__has_feature(objc_arc)
    [shownPicker release];
#endif
    shownPicker = picker;
    // Qt's window coordinates are the view's (a QNSView is flipped); clamp to the view.
    NSRect rect = NSIntersectionRect(anchor.toCGRect(), view.bounds);
    if (NSIsEmptyRect(rect)) {
        rect = NSMakeRect(NSMidX(view.bounds), NSMinY(view.bounds), 1, 1);
    }
    if (!view.isFlipped) {
        rect.origin.y = NSHeight(view.bounds) - NSMaxY(rect);
    }
    // Below the tab (or the pointer): a flipped view's MaxY edge is its lower edge.
    [picker showRelativeToRect:rect ofView:view preferredEdge:view.isFlipped ? NSRectEdgeMaxY : NSRectEdgeMinY];
    return true;
}
