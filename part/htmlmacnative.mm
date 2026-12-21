// SPDX-License-Identifier: GPL-2.0-or-later
#include "htmlmacnative.h"

#include <QApplication>
#include <QWidget>
#include <QWindow>

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

#include <algorithm>

@interface ThoughtsScriptMessageHandler : NSObject <WKScriptMessageHandler>
{
@public
    std::function<void(const QByteArray &)> callback;
}
@end

@implementation ThoughtsScriptMessageHandler
- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message
{
    Q_UNUSED(userContentController)
    if (!callback || ![message.body isKindOfClass:[NSString class]]) {
        return;
    }
    NSString *body = (NSString *)message.body;
    callback(QByteArray([body UTF8String]));
}
@end

namespace
{
WKWebView *findWebView(QWindow *webView)
{
    if (!webView) {
        return nil;
    }
    for (QObject *child : webView->children()) {
        if (auto *window = qobject_cast<QWindow *>(child)) {
            // Only a window that has its native view: winId() would create one, and while the
            // window closes (Thoughts quitting) that crashed in QWidgetPrivate::create.
            if (!window->handle()) {
                continue;
            }
            NSView *view = reinterpret_cast<NSView *>(window->winId());
            if ([view isKindOfClass:[WKWebView class]]) {
                return (WKWebView *)view;
            }
        }
    }
    return nil;
}
}

namespace Thoughts::HtmlMacNative
{
void focusQt(QWidget *widget)
{
    if (!widget || !widget->window() || !widget->window()->windowHandle()) {
        return;
    }
    QWidget *native = widget->nativeParentWidget() ? widget->nativeParentWidget() : widget->window();
    NSView *view = reinterpret_cast<NSView *>(native->winId());
    if (view.window && view.window.firstResponder != view) {
        [view.window makeFirstResponder:view];
    }
}

bool webViewHasNativeFocus(QWindow *webView)
{
    return viewHasNativeFocus(findWebView(webView));
}

bool viewHasNativeFocus(void *view)
{
    NSView *wk = (NSView *)view;
    if (!wk || !wk.window) {
        return false;
    }
    NSResponder *responder = wk.window.firstResponder;
    return [responder isKindOfClass:[NSView class]] && [(NSView *)responder isDescendantOf:wk];
}

bool setAppearance(QWindow *webView, int mode)
{
    WKWebView *wk = findWebView(webView);
    if (!wk) {
        return false;
    }
    wk.appearance = mode == 0 ? nil : [NSAppearance appearanceNamed:mode == 2 ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    return true;
}

void snapshot(QWindow *webView, std::function<void(const QImage &)> done)
{
    snapshotView(findWebView(webView), std::move(done));
}

void snapshotView(void *webView, std::function<void(const QImage &)> done)
{
    WKWebView *wk = (WKWebView *)webView;
    if (!wk) {
        done(QImage());
        return;
    }
    auto callback = done;
    [wk takeSnapshotWithConfiguration:nil
                    completionHandler:^(NSImage *image, NSError *error) {
                        QImage result;
                        if (image && !error) {
                            CGImageRef cg = [image CGImageForProposedRect:nullptr context:nil hints:nil];
                            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:cg];
                            NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                            result = QImage::fromData(QByteArray::fromRawNSData(png), "PNG");
                            [rep release];
                        }
                        callback(result);
                    }];
}

namespace
{
// The pages of @p pdf one under the other, @p pixels in all (WebKit makes one page of the region).
QImage rasterizedPdf(NSData *pdf, const QSize &pixels)
{
    if (!pdf || pixels.isEmpty()) {
        return QImage();
    }
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((CFDataRef)pdf);
    CGPDFDocumentRef document = provider ? CGPDFDocumentCreateWithProvider(provider) : nullptr;
    if (provider) {
        CGDataProviderRelease(provider);
    }
    if (!document) {
        return QImage();
    }
    const size_t count = CGPDFDocumentGetNumberOfPages(document);
    CGFloat width = 0.0;
    CGFloat height = 0.0;
    for (size_t index = 1; index <= count; ++index) {
        const CGRect box = CGPDFPageGetBoxRect(CGPDFDocumentGetPage(document, index), kCGPDFMediaBox);
        width = std::max(width, box.size.width);
        height += box.size.height;
    }
    QImage image;
    if (count > 0 && width > 0.0 && height > 0.0) {
        image = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::white);
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef context = CGBitmapContextCreate(image.bits(), size_t(pixels.width()), size_t(pixels.height()), 8, size_t(image.bytesPerLine()), space,
                                                     kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
        CGColorSpaceRelease(space);
        if (context) {
            CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
            CGContextScaleCTM(context, pixels.width() / width, pixels.height() / height);
            // The first page at the top: the context's origin is its bottom left.
            CGFloat top = height;
            for (size_t index = 1; index <= count; ++index) {
                CGPDFPageRef page = CGPDFDocumentGetPage(document, index);
                const CGRect box = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
                top -= box.size.height;
                CGContextSaveGState(context);
                CGContextTranslateCTM(context, -box.origin.x, top - box.origin.y);
                CGContextDrawPDFPage(context, page);
                CGContextRestoreGState(context);
            }
            CGContextRelease(context);
        } else {
            image = QImage();
        }
    }
    CGPDFDocumentRelease(document);
    return image;
}
}

void captureRegion(QWindow *webView, const QRectF &region, qreal scale, std::function<void(const QImage &)> done)
{
    captureRegionOfView(findWebView(webView), region, scale, std::move(done));
}

void captureRegionOfView(void *webView, const QRectF &region, qreal scale, std::function<void(const QImage &)> done)
{
    WKWebView *wk = (WKWebView *)webView;
    const QSize pixels = (region.size() * scale).toSize();
    if (!wk || region.isEmpty() || pixels.isEmpty()) {
        done(QImage());
        return;
    }
    // The region in the document's coordinates, which WebKit draws whether it is on screen or not.
    WKPDFConfiguration *configuration = [[WKPDFConfiguration alloc] init];
    configuration.rect = CGRectMake(region.x(), region.y(), region.width(), region.height());
    auto callback = done;
    [wk createPDFWithConfiguration:configuration
                 completionHandler:^(NSData *pdf, NSError *error) {
                     callback(error ? QImage() : rasterizedPdf(pdf, pixels));
                 }];
    [configuration release];
}

void *addMessageHandler(QWindow *webView, const QString &name, std::function<void(const QByteArray &)> callback)
{
    WKWebView *wk = findWebView(webView);
    if (!wk) {
        return nullptr;
    }
    WKUserContentController *controller = wk.configuration.userContentController;
    if (!controller) {
        return nullptr;
    }
    NSString *handlerName = name.toNSString();
    [controller removeScriptMessageHandlerForName:handlerName];
    ThoughtsScriptMessageHandler *handler = [[ThoughtsScriptMessageHandler alloc] init];
    handler->callback = std::move(callback);
    [controller addScriptMessageHandler:handler name:handlerName];
    return handler; // our reference, released by removeMessageHandler
}

void removeMessageHandler(void *handle, QWindow *webView, const QString &name)
{
    if (!handle) {
        return;
    }
    ThoughtsScriptMessageHandler *handler = (ThoughtsScriptMessageHandler *)handle;
    handler->callback = nullptr;
    if (WKWebView *wk = findWebView(webView)) {
        [wk.configuration.userContentController removeScriptMessageHandlerForName:name.toNSString()];
    }
    [handler release];
}

namespace
{
NSTimeInterval lastUserInputAt = 0;
NSInteger lastUserInputWindow = 0;
}

void watchUserInput()
{
    static id monitor = nil;
    if (monitor) {
        return;
    }
    // A local monitor sees the application's own events before any view does, the WKWebView's
    // included, and only events the system delivered: a script in a page cannot produce one.
    monitor = [[NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp | NSEventMaskOtherMouseUp | NSEventMaskKeyDown)
                                                     handler:^NSEvent *(NSEvent *event) {
                                                         lastUserInputAt = [NSProcessInfo processInfo].systemUptime;
                                                         lastUserInputWindow = event.windowNumber;
                                                         return event;
                                                     }] retain];
}

void closePopupsOnWebViewClicks()
{
    static id monitor = nil;
    if (monitor) {
        return;
    }
    monitor = [[NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown)
                                                     handler:^NSEvent *(NSEvent *event) {
                                                         QWidget *popup = QApplication::activePopupWidget();
                                                         NSView *content = event.window.contentView;
                                                         if (!popup || !content) {
                                                             return event;
                                                         }
                                                         NSView *frame = content.superview ? content.superview : content;
                                                         NSView *hit = [content hitTest:[frame convertPoint:event.locationInWindow fromView:nil]];
                                                         for (NSView *view = hit; view; view = view.superview) {
                                                             if ([view isKindOfClass:[WKWebView class]]) {
                                                                 popup->close();
                                                                 return nil;
                                                             }
                                                         }
                                                         return event;
                                                     }] retain];
}

qint64 millisecondsSinceUserInput(QWindow *webView)
{
    return millisecondsSinceUserInputInView(findWebView(webView));
}

qint64 millisecondsSinceUserInputInView(void *view)
{
    NSView *wk = (NSView *)view;
    if (!wk || !wk.window || lastUserInputAt <= 0 || wk.window.windowNumber != lastUserInputWindow) {
        return -1;
    }
    return qint64(([NSProcessInfo processInfo].systemUptime - lastUserInputAt) * 1000.0);
}
}
