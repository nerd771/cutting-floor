// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QLabel>
#include <QList>
#include <QString>
#include <QStringList>

// Single-line EXIF summary label that paints one segment (the camera model) in
// Kodak yellow #FFB800 while all other parameters and separators stay light
// grey. Every segment shares the same QFontMetrics baseline, and the last
// visible segment is elided on the right so the DEVELOP header never grows
// beyond the available width.
class ExifElidedLabel : public QLabel {
public:
    explicit ExifElidedLabel(QWidget* parent = nullptr);

    void setSegments(const QStringList& beforeCamera, const QString& camera,
                     const QStringList& afterCamera);
    void setMessage(const QString& message);
    QString plainText() const;

    QSize minimumSizeHint() const override;
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    struct Segment {
        QString text;
        bool camera = false;
    };
    QList<Segment> m_segments;
};
