// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/exiflabel.h"

#include <QFontMetrics>
#include <QPainter>

#include <algorithm>

namespace {
constexpr QRgb kCameraColor = 0xFFFFB800;
constexpr QRgb kNeutralColor = 0xFFC0C0C0;
const QString kSeparator = QStringLiteral("  ·  ");
}

ExifElidedLabel::ExifElidedLabel(QWidget* parent)
    : QLabel(parent)
{
    setTextFormat(Qt::PlainText);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    setMinimumWidth(50);
    setFocusPolicy(Qt::NoFocus);
}

QString ExifElidedLabel::plainText() const
{
    QString out;
    for (const Segment& seg : m_segments)
        out += seg.text;
    return out;
}

void ExifElidedLabel::setSegments(const QStringList& beforeCamera, const QString& camera,
                                  const QStringList& afterCamera)
{
    m_segments.clear();
    for (int i = 0; i < beforeCamera.size(); ++i) {
        if (beforeCamera.at(i).isEmpty())
            continue;
        if (!m_segments.isEmpty())
            m_segments.append(Segment{kSeparator, false});
        m_segments.append(Segment{beforeCamera.at(i), false});
    }
    if (!camera.isEmpty()) {
        if (!m_segments.isEmpty())
            m_segments.append(Segment{kSeparator, false});
        m_segments.append(Segment{camera, true});
    }
    for (int i = 0; i < afterCamera.size(); ++i) {
        if (afterCamera.at(i).isEmpty())
            continue;
        if (!m_segments.isEmpty())
            m_segments.append(Segment{kSeparator, false});
        m_segments.append(Segment{afterCamera.at(i), false});
    }
    const QString plain = plainText();
    setAccessibleName(plain);
    setToolTip(plain);
    updateGeometry();
    update();
}

void ExifElidedLabel::setMessage(const QString& message)
{
    m_segments.clear();
    if (!message.isEmpty())
        m_segments.append(Segment{message, false});
    setAccessibleName(message);
    setToolTip(message);
    updateGeometry();
    update();
}

QSize ExifElidedLabel::minimumSizeHint() const
{
    return QSize(50, QLabel::minimumSizeHint().height());
}

QSize ExifElidedLabel::sizeHint() const
{
    return QSize(320, QLabel::sizeHint().height());
}

void ExifElidedLabel::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    const QFontMetrics fm(font());
    const QRect r = contentsRect();
    const int baseline = r.y() + std::max(0, (r.height() - fm.height()) / 2) + fm.ascent();
    int x = r.x();
    const int right = r.x() + r.width();
    for (const Segment& seg : m_segments) {
        if (seg.text.isEmpty() || x >= right)
            continue;
        const int avail = right - x;
        if (avail <= 0)
            break;
        const QString shown = fm.elidedText(seg.text, Qt::ElideRight, avail);
        if (shown.isEmpty())
            break;
        p.setPen(QColor(seg.camera ? kCameraColor : kNeutralColor));
        p.drawText(QPoint(x, baseline), shown);
        const int advanced = fm.horizontalAdvance(shown);
        const bool clipped = shown != seg.text;
        x += advanced;
        if (clipped || x >= right)
            break;
    }
}
