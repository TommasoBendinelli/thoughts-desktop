// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QString>
#include <functional>

namespace Thoughts
{
// Each result is delivered on the GUI thread. An empty result finishes the selection.
using PictureResult = std::function<void(const QByteArray &, const QString &)>;
void pickNotePictures(int limit, const PictureResult &receive);
void takeNotePicture(const PictureResult &receive);
}
