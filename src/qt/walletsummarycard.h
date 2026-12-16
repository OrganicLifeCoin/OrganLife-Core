// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef ORGANICLIFE_QT_WALLETSUMMARYCARD_H
#define ORGANICLIFE_QT_WALLETSUMMARYCARD_H

#include <QPainter>
#include <QPainterPath>
#include <QWidget>

// Decorative contours fade under the text on wallet summary cards.
class WalletSummaryCard final : public QWidget
{
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath clip;
        clip.addRoundedRect(rect().adjusted(1, 1, -1, -1), 13, 13);
        painter.setClipPath(clip);
        const qreal w = width();
        QLinearGradient ink(w * 0.45, 0, w, 0);
        const bool light = palette().color(QPalette::WindowText).lightness() < 128;
        const QColor line = light ? QColor(34, 128, 83) : QColor(162, 222, 125);
        ink.setColorAt(0, Qt::transparent);
        ink.setColorAt(1, QColor(line.red(), line.green(), line.blue(), light ? 72 : 102));
        painter.setPen(QPen(ink, 1.1));
        for (int i = 0; i < 32; ++i) {
            QPainterPath path;
            path.moveTo(w * 0.36, 95 + 5 * i);
            path.cubicTo(w * 0.75, 186 + 3 * i, w * 0.6 + i * 4, -26 + 8 * i, w + 3, -48 + 6 * i);
            painter.drawPath(path);
        }
    }
};

#endif // ORGANICLIFE_QT_WALLETSUMMARYCARD_H
