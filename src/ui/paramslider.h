// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QWidget>

class QEvent;
class QLabel;
class QSlider;

// Compact 24px labelled slider row:  [label 86px] [slider] [value 48px]
//
// Labels are elided-free fixed columns so the slider never jitters while the
// value changes. Double-clicking the label, slider/handle or value asks the
// owner to reset the parameter (ParamSlider never changes the value itself;
// the owner records undo state and calls setValue(defaultValue())).
class ParamSlider : public QWidget {
    Q_OBJECT
public:
    explicit ParamSlider(const QString& label, int minimum, int maximum, int defaultValue,
                         QWidget* parent = nullptr);

    int value() const;
    int defaultValue() const;
    int minimum() const;
    int maximum() const;
    QSlider* slider() const;

    void setValue(int value);
    void setLabelWidth(int px);
    void setDisplayText(const QString& text);
    void setDefaultText();

signals:
    void valueChanged(int value);
    void sliderPressed();
    void sliderReleased();
    void resetRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    int m_minimum = 0;
    int m_maximum = 100;
    int m_defaultValue = 0;
    QLabel* m_label = nullptr;
    QSlider* m_slider = nullptr;
    QLabel* m_valueLabel = nullptr;
};
