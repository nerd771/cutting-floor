// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QWidget>

class QEvent;
class QLabel;
class QLineEdit;
class QMouseEvent;
class QSlider;

// Compact 24px labelled slider row:  [label 86px] [slider] [value 48px]
//
// Labels are elided-free fixed columns so the slider never jitters while the
// value changes. Clicking the row, label or slider makes it the active row
// (subtle Kodak Yellow accent); clicking the numeric value opens an inline
// fixed-width editor. Double-clicking the label or slider asks the owner to
// reset the parameter (ParamSlider never changes the value itself; the owner
// records undo state and calls setValue(defaultValue())).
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

    // Active-row indication (owned by MainWindow so only one row is active).
    bool isActive() const { return m_active; }
    void setActive(bool active);

    // Keyboard nudge metadata: Shift + +/- moves by this many value units
    // (normally 5; Angle uses 10 = 1.0 degree because 1 unit = 0.1 degree).
    void setShiftNudgeStep(int step);
    int shiftNudgeStep() const;

    // Inline numeric editing: display value = raw value / divisor with
    // `decimals` fractional digits (Angle: divisor 10, decimals 1).
    void setEditScale(double divisor, int decimals);
    bool isEditingValue() const { return m_editing; }
    QLineEdit* valueEditor() const { return m_editor; }
    // Finish an open inline edit (used when the canvas is clicked).
    void finishInlineEdit(bool commit);

signals:
    void valueChanged(int value);
    void sliderPressed();
    void sliderReleased();
    void resetRequested();
    void activated(ParamSlider* slider);
    // Emitted once when the user commits a valid exact numeric value from the
    // inline editor. The owner records a discrete Undo step and updates the
    // parameter; ParamSlider falls back to setValue() if nobody handled it.
    void exactValueEntered(int value);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void activate();
    void beginInlineEdit();
    void commitInlineEdit(bool commit, bool returnFocus);
    QString editTextForValue() const;
    bool parseEditText(const QString& text, int& out) const;

    int m_minimum = 0;
    int m_maximum = 100;
    int m_defaultValue = 0;
    int m_shiftNudgeStep = 5;
    double m_editDivisor = 1.0;
    int m_editDecimals = 0;
    bool m_active = false;
    bool m_editing = false;
    bool m_valuePress = false;
    QLabel* m_label = nullptr;
    QSlider* m_slider = nullptr;
    QLabel* m_valueLabel = nullptr;
    QLineEdit* m_editor = nullptr;
};
