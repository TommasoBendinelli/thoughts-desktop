// SPDX-License-Identifier: GPL-2.0-or-later
#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <PhotosUI/PHPicker.h>
#import <Quartz/Quartz.h>

#include "agentnotepicturesmac.h"
#include <KLocalizedString>

// Use the system picker so Thoughts only gets access to the pictures chosen for this note.
@interface ThoughtsPictureSelection : NSObject <PHPickerViewControllerDelegate, NSWindowDelegate>
@property(nonatomic, copy) NSArray<PHPickerResult *> *selection;
@end

@implementation ThoughtsPictureSelection
- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results
{
    self.selection = results;
    [NSApp stopModal];
}
- (BOOL)windowShouldClose:(NSWindow *)sender
{
    [NSApp abortModal];
    return NO;
}
@end

namespace Thoughts
{
// Request one representation at a time to preserve selection order and bound memory use.
static void loadSelection(NSArray<PHPickerResult *> *results, NSUInteger index, PictureResult receive)
{
    if (index >= results.count) {
        receive({}, {});
        return;
    }
    NSItemProvider *provider = results[index].itemProvider;
    [provider loadDataRepresentationForTypeIdentifier:@"public.image" completionHandler:^(NSData *data, NSError *unusedError) {
        (void)unusedError;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (data.length) receive(QByteArray(static_cast<const char *>(data.bytes), data.length), {});
            else receive({}, i18n("Could not load a picture from Photos."));
            loadSelection(results, index + 1, receive);
        });
    }];
}

void pickNotePictures(int limit, const PictureResult &receive)
{
    if (@available(macOS 13.0, *)) {
        PHPickerConfiguration *config = [[PHPickerConfiguration alloc] init];
        config.filter = PHPickerFilter.imagesFilter;
        config.selectionLimit = limit;
        config.selection = PHPickerConfigurationSelectionOrdered;
        PHPickerViewController *picker = [[PHPickerViewController alloc] initWithConfiguration:config];
        ThoughtsPictureSelection *delegate = [[ThoughtsPictureSelection alloc] init];
        picker.delegate = delegate;
        NSWindow *window = [NSWindow windowWithContentViewController:picker];
        window.delegate = delegate;
        window.title = i18n("Add Pictures").toNSString();
        [window setContentSize:NSMakeSize(780, 560)];
        [window center];
        [NSApp runModalForWindow:window];
        [window orderOut:nil];
        loadSelection(delegate.selection, 0, receive);
    } else {
        receive({}, i18n("Choose pictures from Files on this Mac."));
        receive({}, {});
    }
}

void takeNotePicture(const PictureResult &receive)
{
    const auto status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (status == AVAuthorizationStatusNotDetermined) {
        // Permission is requested only after an explicit Camera action.
        PictureResult callback = receive;
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (granted) takeNotePicture(callback);
                else {
                    callback({}, i18n("Camera access was declined."));
                    callback({}, {});
                }
            });
        }];
        return;
    }
    if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted) {
        receive({}, i18n("Allow camera access for Thoughts in System Settings → Privacy & Security → Camera."));
    } else if (![AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo]) {
        receive({}, i18n("No camera is available. Connect a camera or choose a picture from Gallery."));
    } else {
        IKPictureTaker *panel = [IKPictureTaker pictureTaker];
        [panel setInputImage:nil];
        [panel setValue:@YES forKey:IKPictureTakerAllowsVideoCaptureKey];
        [panel setValue:@NO forKey:IKPictureTakerAllowsFileChoosingKey];
        [panel setValue:@NO forKey:IKPictureTakerShowRecentPictureKey];
        [panel setValue:@NO forKey:IKPictureTakerUpdateRecentPictureKey];
        [panel setValue:@NO forKey:IKPictureTakerAllowsEditingKey];
        [panel setValue:[NSValue valueWithSize:NSMakeSize(3072, 3072)] forKey:IKPictureTakerOutputImageMaxSizeKey];
        if ([panel runModal] == NSModalResponseOK) {
            NSData *data = panel.outputImage.TIFFRepresentation;
            if (data.length) receive(QByteArray(static_cast<const char *>(data.bytes), data.length), {});
            else receive({}, i18n("The camera did not return a picture."));
        }
    }
    receive({}, {});
}
}
