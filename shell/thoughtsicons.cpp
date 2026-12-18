// SPDX-License-Identifier: GPL-2.0-or-later
#include "thoughtsicons.h"

#include <QGuiApplication>
#include <QPainter>
#include <QSvgRenderer>

namespace
{
// Bodies of 24 × 24 SVGs; %1 is the colour. Material symbols are Apache-2.0 (Google).
QString body(Thoughts::Icons::Name name)
{
    using Thoughts::Icons::Name;
    const auto filled = [](const char *path) {
        return QStringLiteral("<path fill=\"%1\" d=\"") + QLatin1String(path) + QStringLiteral("\"/>");
    };
    switch (name) {
    case Name::Projects:
        return filled("M4,6H2v14c0,1.1 0.9,2 2,2h14v-2H4V6zM20,2H8c-1.1,0 -2,0.9 -2,2v12c0,1.1 0.9,2 2,2h12c1.1,0 2,-0.9 2,-2V4c0,-1.1 -0.9,-2 -2,-2zM19,11H9V9h10v2zM15,15H9v-2h6v2zM19,7H9V5h10v2z");
    case Name::Todos:
        return QStringLiteral(
            "<g transform=\"translate(-0.5 0)\" fill=\"none\" stroke=\"%1\" stroke-width=\"2\">"
            "<path stroke-linecap=\"butt\" d=\"M11.5,19H5a2,2 0,0 1,-2 -2V7a2,2 0,0 1,2 -2H15a2,2 0,0 1,2 2V11.5\"/>"
            "<path stroke-linecap=\"butt\" d=\"M3,9.5H17\"/>"
            "<path stroke-linecap=\"round\" d=\"M7,3V6M13,3V6\"/>"
            "<path stroke-linecap=\"round\" stroke-linejoin=\"round\" d=\"M6.3,14l2,2l3.4,-3.4\"/>"
            "</g>"
            "<path transform=\"translate(-0.5 0)\" fill=\"%1\" d=\"M18.5,13c-1.9,0 -3.3,1.45 -3.3,3.35v2.15l-1.2,1.4h9l-1.2,-1.4v-2.15c0,-1.9 -1.4,-3.35 -3.3,-3.35zM17.2,20.6h2.6a1.3,1.3 0,0 1,-2.6 0z\"/>");
    case Name::Diary:
        return filled("M17,2H5C3.9,2 3,2.9 3,4v16c0,1.1 0.9,2 2,2h12c1.1,0 2,-0.9 2,-2V4C19,2.9 18.1,2 17,2zM8,4h2v5l-1,-0.75L8,9V4zM17,20H5V4h1v9l3,-2.25L12,13V4h5V20z")
            + filled("M15.5,10.5a1,1 0,0 1,1 -1h4a1,1 0,0 1,1 1v3a1,1 0,0 1,-1 1h-4a1,1 0,0 1,-1 -1z");
    case Name::Annotations:
        return filled("M21.99,4c0,-1.1 -0.89,-2 -1.99,-2L4,2c-1.1,0 -2,0.9 -2,2v12c0,1.1 0.9,2 2,2h14l4,4 -0.01,-18z");
    case Name::Review:
        return filled("M2.53,19.65l1.34,0.56v-9.03l-2.43,5.86c-0.41,1.02 0.08,2.19 1.09,2.61zM22.03,15.95L17.07,3.98c-0.31,-0.75 -1.04,-1.21 -1.81,-1.23 -0.26,0 -0.53,0.04 -0.79,0.15L7.1,5.95c-0.75,0.31 -1.21,1.03 -1.23,1.8 -0.01,0.27 0.04,0.54 0.15,0.8l4.96,11.97c0.31,0.76 1.05,1.22 1.83,1.23 0.26,0 0.52,-0.05 0.77,-0.15l7.36,-3.05c1.02,-0.42 1.51,-1.59 1.09,-2.6zM7.88,8.75c-0.55,0 -1,-0.45 -1,-1s0.45,-1 1,-1 1,0.45 1,1 -0.45,1 -1,1zM5.88,19.75c0,1.1 0.9,2 2,2h1.45l-3.45,-8.34v6.34z");
    case Name::StartReview: // Material "video_library": the stack of cards, played through.
        return filled("M4,6H2v14c0,1.1 0.9,2 2,2h14v-2H4V6zM20,2H8c-1.1,0 -2,0.9 -2,2v12c0,1.1 0.9,2 2,2h12c1.1,0 2,-0.9 2,-2V4c0,-1.1 -0.9,-2 -2,-2zM12,14.5v-9l6,4.5 -6,4.5z");
    case Name::Calendar:
        return filled("M20,3h-1V1h-2v2H7V1H5v2H4c-1.1,0 -2,0.9 -2,2v16c0,1.1 0.9,2 2,2h16c1.1,0 2,-0.9 2,-2V5c0,-1.1 -0.9,-2 -2,-2zM20,21H4V8h16v13z");
    case Name::Clock:
        return filled("M11.99,2C6.47,2 2,6.48 2,12s4.47,10 9.99,10C17.52,22 22,17.52 22,12S17.52,2 11.99,2zM12,20c-4.42,0 -8,-3.58 -8,-8s3.58,-8 8,-8 8,3.58 8,8 -3.58,8 -8,8zM12.5,7H11v6l5.25,3.15 0.75,-1.23 -4.5,-2.67z");
    case Name::Attachment:
        return filled("M16.5,6v11.5c0,2.21 -1.79,4 -4,4s-4,-1.79 -4,-4V5c0,-1.38 1.12,-2.5 2.5,-2.5s2.5,1.12 2.5,2.5v10.5c0,0.55 -0.45,1 -1,1s-1,-0.45 -1,-1V6H10v9.5c0,1.38 1.12,2.5 2.5,2.5s2.5,-1.12 2.5,-2.5V5c0,-2.21 -1.79,-4 -4,-4S7,2.79 7,5v12.5c0,3.04 2.46,5.5 5.5,5.5s5.5,-2.46 5.5,-5.5V6h-1.5z");
    case Name::Reminder:
        return filled("M12,22c1.1,0 2,-0.9 2,-2h-4c0,1.1 0.89,2 2,2zM18,16v-5c0,-3.07 -1.64,-5.64 -4.5,-6.32V4c0,-0.83 -0.67,-1.5 -1.5,-1.5s-1.5,0.67 -1.5,1.5v0.68C7.63,5.36 6,7.92 6,11v5l-2,2v1h16v-1l-2,-2z");
    case Name::ReminderAdd:
        return filled("M10.01,21.01c0,1.1 0.89,1.99 1.99,1.99s1.99,-0.89 1.99,-1.99h-3.98zM18.88,16.82V11c0,-3.25 -2.25,-5.97 -5.29,-6.69v-0.72C13.59,2.71 12.88,2 12,2s-1.59,0.71 -1.59,1.59v0.72C7.37,5.03 5.12,7.75 5.12,11v5.82L3,18.94V20h18v-1.06l-2.12,-2.12zM16,13.01h-3v3h-2v-3H8V11h3V8h2v3h3v2.01z");
    case Name::TodayTodo:
        return filled("M22,5.18L10.59,16.6l-4.24,-4.24l1.41,-1.41l2.83,2.83l10,-10L22,5.18zM19.79,10.22C19.92,10.79 20,11.39 20,12c0,4.42 -3.58,8 -8,8s-8,-3.58 -8,-8c0,-4.42 3.58,-8 8,-8c1.58,0 3.04,0.46 4.28,1.25l1.44,-1.44C16.1,2.67 14.13,2 12,2C6.48,2 2,6.48 2,12c0,5.52 4.48,10 10,10s10,-4.48 10,-10c0,-1.19 -0.22,-2.33 -0.6,-3.39L19.79,10.22z");
    case Name::Place:
        return filled("M12,2C8.13,2 5,5.13 5,9c0,5.25 7,13 7,13s7,-7.75 7,-13c0,-3.87 -3.13,-7 -7,-7zM12,11.5c-1.38,0 -2.5,-1.12 -2.5,-2.5s1.12,-2.5 2.5,-2.5 2.5,1.12 2.5,2.5 -1.12,2.5 -2.5,2.5z");
    case Name::Hidden:
        return filled("M12,7c2.76,0 5,2.24 5,5 0,0.65 -0.13,1.26 -0.36,1.83l2.92,2.92c1.51,-1.26 2.7,-2.89 3.43,-4.75 -1.73,-4.39 -6,-7.5 -11,-7.5 -1.4,0 -2.74,0.25 -3.98,0.7l2.16,2.16C10.74,7.13 11.35,7 12,7zM2,4.27l2.28,2.28 0.46,0.46C3.08,8.3 1.78,10.02 1,12c1.73,4.39 6,7.5 11,7.5 1.55,0 3.03,-0.3 4.38,-0.84l0.42,0.42L19.73,22 21,20.73 3.27,3 2,4.27zM7.53,9.8l1.55,1.55c-0.05,0.21 -0.08,0.43 -0.08,0.65 0,1.66 1.34,3 3,3 0.22,0 0.44,-0.03 0.65,-0.08l1.55,1.55c-0.67,0.33 -1.41,0.53 -2.2,0.53 -2.76,0 -5,-2.24 -5,-5 0,-0.79 0.2,-1.53 0.53,-2.2zM11.84,9.02l3.15,3.15 0.02,-0.16c0,-1.66 -1.34,-3 -3,-3l-0.17,0.01z");
    case Name::Flag:
        return filled("M14.4,6L14,4H5v17h2v-7h5.6l0.4,2h7V6z");
    case Name::Check:
        return filled("M9,16.17L4.83,12l-1.42,1.41L9,19 21,7l-1.41,-1.41z");
    case Name::Add:
        return filled("M19,13h-6v6h-2v-6H5v-2h6V5h2v6h6z");
    case Name::OpenExternal:
        return filled("M19,19H5V5h7V3H5c-1.11,0 -2,0.9 -2,2v14c0,1.1 0.89,2 2,2h14c1.1,0 2,-0.9 2,-2v-7h-2v7zM14,3v2h3.59l-9.83,9.83 1.41,1.41L19,6.41V10h2V3h-7z");
    case Name::FoldDown:
        return filled("M7.41,8.59L12,13.17l4.59,-4.58L18,10l-6,6 -6,-6 1.41,-1.41z");
    case Name::FoldUp:
        return filled("M7.41,15.41L12,10.83l4.59,4.58L18,14l-6,-6 -6,6z");
    }
    return {};
}
}

QPixmap Thoughts::Icons::pixmap(Name name, const QColor &color, int size, qreal devicePixelRatio)
{
    const QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\">") + body(name).arg(color.name(QColor::HexRgb))
        + QStringLiteral("</svg>");
    QSvgRenderer renderer(svg.toUtf8());
    const int pixels = qMax(1, qRound(size * devicePixelRatio));
    QPixmap pixmap(pixels, pixels);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setOpacity(color.alphaF());
    renderer.render(&painter, QRectF(0, 0, pixels, pixels));
    painter.end();
    pixmap.setDevicePixelRatio(devicePixelRatio);
    return pixmap;
}

QIcon Thoughts::Icons::icon(Name name, const QColor &color, const QColor &selectedColor)
{
    QIcon icon;
    for (const int size : {16, 18, 20, 24, 32}) {
        for (const qreal ratio : {1.0, 2.0}) {
            icon.addPixmap(pixmap(name, color, size, ratio), QIcon::Normal, QIcon::Off);
            icon.addPixmap(pixmap(name, selectedColor.isValid() ? selectedColor : color, size, ratio), QIcon::Normal, QIcon::On);
        }
    }
    return icon;
}
