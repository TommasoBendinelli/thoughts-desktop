// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Windows' share panel for one file (tab menu › Share › As PDF…), without Qt: the caller gives the
// window's handle, so this header needs no windows.h (the same declaration as Qt's own).
#include <string>

struct HWND__;
typedef HWND__ *HWND;

namespace Thoughts::WindowsShare
{

// Opens Windows' share panel over @p window (Nearby Sharing, Mail, Teams, Phone Link…) with the
// file at @p path as a StorageFile, titled @p title. False when the panel could not be shown (a
// Windows without it, or a window it refuses): the caller offers another way then. A file that
// cannot be opened once the panel asks for it is reported in the panel itself. Call it on the
// window's own thread, in a COM apartment (Qt's GUI thread is one).
bool shareFile(HWND window, const std::wstring &path, const std::wstring &title);

}
