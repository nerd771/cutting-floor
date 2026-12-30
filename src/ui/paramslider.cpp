// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/paramslider.h"

#include <QColor>
#include <QEvent>
#include <QFocusEvent>
#include <QFont>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QSlider>
#include <QStringList>
#include <QStyle>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr int kDefaultLabelWidth = 90;
constexpr int kDefaultValueWidth = 52;
constexpr int kRowHeight = 25;
constexpr int kSpacing = 8;
const QColor kKodakYellow(0xFF, 0xB8, 0x00);

} // namespace

ParamSlider::ParamSlider(const QString& label, int minimum, int maximum, int defaultValue,
                         QWidget* parent)
    : QWidget(parent)
{
    if (minimum > maximum)
        std::swap(minimum, maximum);
    m_minimum = minimum;
    m_maximum = maximum;
    m_defaultValue = std::clamp(defaultValue, m_minimum, m_maximum);

    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    setFixedHeight(kRowHeight);
    setFocusPolicy(Qt::NoFocus);

    // Parameter name.
    m_label = new QLabel(label, this);
    m_label->setObjectName(QStringLiteral("paramLabel"));
    m_label->setFixedWidth(kDefaultLabelWidth);
    m_label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_label->setFocusPolicy(Qt::NoFocus);
    m_label->setToolTip(label);
    {
        QFont f = m_label->font();
        f.setPointSizeF(9.5);
        m_label->setFont(f);
        QPalette pal = m_label->palette();
        pal.setColor(QPalette::WindowText, QColor(0xDC, 0xDC, 0xDC));
        m_label->setPalette(pal);
    }

    // Slider.
    m_slider = new QSlider(Qt::Horizontal, this);
    m_slider->setObjectName(QStringLiteral("paramSlider"));
    m_slider->setRange(m_minimum, m_maximum);
    m_slider->setSingleStep(1);
    m_slider->setPageStep(std::max(1, (m_maximum - m_minimum) / 10));
    m_slider->setTracking(true);
    m_slider->setValue(m_defaultValue);
    m_slider->setFocusPolicy(Qt::StrongFocus);
    m_slider->setAccessibleName(label);

    // Value read-out (fixed width monospace column).
    m_valueLabel = new QLabel(QString::number(m_slider->value()), this);
    m_valueLabel->setObjectName(QStringLiteral("valueLabel"));
    m_valueLabel->setFixedWidth(kDefaultValueWidth);
    m_valueLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_valueLabel->setFocusPolicy(Qt::NoFocus);
    {
        QFont f = m_valueLabel->font();
        f.setFamilies(QStringList{QStringLiteral("DejaVu Sans Mono"), QStringLiteral("Noto Sans Mono"),
                                  QStringLiteral("monospace")});
        f.setStyleHint(QFont::Monospace);
        f.setFixedPitch(true);
        f.setPointSizeF(9.0);
        m_valueLabel->setFont(f);
        QPalette pal = m_valueLabel->palette();
        pal.setColor(QPalette::WindowText, QColor(0xF5, 0xF5, 0xF5));
        m_valueLabel->setPalette(pal);
    }

    // Inline exact-value editor replaces the read-out while editing. Keeps the
    // same fixed column width so the row never shifts.
    m_editor = new QLineEdit(this);
    m_editor->setObjectName(QStringLiteral("paramValueEdit"));
    m_editor->setFixedWidth(kDefaultValueWidth);
    m_editor->setFixedHeight(21);
    m_editor->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_editor->setMaxLength(16);
    m_editor->setFrame(true);
    m_editor->setFocusPolicy(Qt::StrongFocus);
    {
        QFont f = m_editor->font();
        f.setFamilies(QStringList{QStringLiteral("DejaVu Sans Mono"), QStringLiteral("Noto Sans Mono"),
                                  QStringLiteral("monospace")});
        f.setStyleHint(QFont::Monospace);
        f.setFixedPitch(true);
        f.setPointSizeF(9.0);
        m_editor->setFont(f);
    }
    m_editor->setStyleSheet(QStringLiteral(
        "QLineEdit { background-color: #141414; color: #F5F5F5; border: 1px solid #666666;"
        " border-radius: 2px; padding: 0px 3px; selection-background-color: #FFB800;"
        " selection-color: #111111; }"
        "QLineEdit:focus { border: 1px solid #FFB800; }"));
    m_editor->hide();

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(kSpacing);
    layout->addWidget(m_label);
    layout->addWidget(m_slider, 1);
    layout->addWidget(m_valueLabel);
    layout->addWidget(m_editor);

    // Slider -> row. The default numeric read-out is refreshed before
    // valueChanged() is emitted, so an owner's slot can override it with
    // setDisplayText() (for example "12.5°") without flicker.
    connect(m_slider, &QSlider::valueChanged, this, [this](int v) {
        m_valueLabel->setText(QString::number(v));
        emit valueChanged(v);
    });
    connect(m_slider, &QSlider::sliderPressed, this, [this]() {
        activate();
        emit sliderPressed();
    });
    connect(m_slider, &QSlider::sliderReleased, this, &ParamSlider::sliderReleased);

    m_label->installEventFilter(this);
    m_slider->installEventFilter(this);
    m_valueLabel->installEventFilter(this);
    m_editor->installEventFilter(this);
}

int ParamSlider::value() const
{
    return m_slider->value();
}

int ParamSlider::defaultValue() const
{
    return m_defaultValue;
}

int ParamSlider::minimum() const
{
    return m_minimum;
}

int ParamSlider::maximum() const
{
    return m_maximum;
}

QSlider* ParamSlider::slider() const
{
    return m_slider;
}

void ParamSlider::setValue(int value)
{
    const int clamped = std::clamp(value, m_minimum, m_maximum);
    if (m_slider->value() == clamped)
        return; // no signal when unchanged (prevents feedback loops)
    m_slider->setValue(clamped); // emits valueChanged() exactly once
}

void ParamSlider::setLabelWidth(int px)
{
    const int width = std::max(0, px);
    m_label->setFixedWidth(width);
    m_label->setVisible(width > 0); // width 0 hides the label and its spacing
}

void ParamSlider::setDisplayText(const QString& text)
{
    m_valueLabel->setText(text);
    if (m_editing) {
        m_editor->setText(editTextForValue());
        m_editor->selectAll();
    }
}

void ParamSlider::setDefaultText()
{
    m_valueLabel->setText(QString::number(m_slider->value()));
    if (m_editing) {
        m_editor->setText(editTextForValue());
        m_editor->selectAll();
    }
}

void ParamSlider::setActive(bool active)
{
    if (m_active == active)
        return;
    if (!active && m_editing)
        commitInlineEdit(true, false);
    m_active = active;
    m_valueLabel->setProperty("active", active);
    m_label->setProperty("active", active);
    m_valueLabel->setStyleSheet(active ? QStringLiteral("color: #FFB800;") : QString());
    m_label->setStyleSheet(active ? QStringLiteral("color: #FFD45C;") : QString());
    if (m_valueLabel->style())
        m_valueLabel->style()->unpolish(m_valueLabel), m_valueLabel->style()->polish(m_valueLabel);
    if (m_label->style())
        m_label->style()->unpolish(m_label), m_label->style()->polish(m_label);
    setProperty("active", active);
    update();
}

void ParamSlider::setShiftNudgeStep(int step)
{
    m_shiftNudgeStep = std::max(1, step);
}

int ParamSlider::shiftNudgeStep() const
{
    return m_shiftNudgeStep;
}

void ParamSlider::setEditScale(double divisor, int decimals)
{
    m_editDivisor = (divisor > 1e-9) ? divisor : 1.0;
    m_editDecimals = std::clamp(decimals, 0, 3);
}

void ParamSlider::activate()
{
    if (!m_active)
        setActive(true);
    emit activated(this);
}

void ParamSlider::paintEvent(QPaintEvent* event)
{
    if (m_active) {
        QPainter p(this);
        p.fillRect(rect(), QColor(0x12, 0x12, 0x12));
        QRectF bar(0.0, 3.0, 2.0, std::max(0.0, height() - 6.0));
        p.fillRect(bar, kKodakYellow);
    }
    QWidget::paintEvent(event);
}

void ParamSlider::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && isEnabled())
        activate();
    QWidget::mousePressEvent(event);
}

QString ParamSlider::editTextForValue() const
{
    if (m_editDecimals <= 0)
        return QString::number(value());
    return QString::number(double(value()) / m_editDivisor, 'f', m_editDecimals);
}

bool ParamSlider::parseEditText(const QString& text, int& out) const
{
    QString s = text.trimmed();
    if (s.isEmpty())
        return false;
    s.replace(QLatin1Char(','), QLatin1Char('.'));
    // Allow an explicit leading sign, digits, and at most one decimal separator.
    const QString digits = s.startsWith(QLatin1Char('+')) || s.startsWith(QLatin1Char('-'))
        ? s.mid(1) : s;
    if (digits.isEmpty())
        return false;
    bool sawDigit = false;
    bool sawDot = false;
    for (const QChar ch : digits) {
        if (ch.isDigit()) {
            sawDigit = true;
        } else if (ch == QLatin1Char('.') && !sawDot) {
            sawDot = true;
        } else {
            return false;
        }
    }
    if (!sawDigit)
        return false;
    bool ok = false;
    const double parsed = s.toDouble(&ok);
    if (!ok || !std::isfinite(parsed))
        return false;
    const double scaled = parsed * m_editDivisor;
    const double rounded = std::round(scaled);
    if (rounded <= double(m_minimum)) {
        out = m_minimum;
        return true;
    }
    if (rounded >= double(m_maximum)) {
        out = m_maximum;
        return true;
    }
    out = std::clamp(int(rounded), m_minimum, m_maximum);
    return true;
}

void ParamSlider::beginInlineEdit()
{
    if (m_editing || !isEnabled())
        return;
    m_editing = true;
    m_editor->setText(editTextForValue());
    m_valueLabel->hide();
    m_editor->show();
    m_editor->setFocus(Qt::MouseFocusReason);
    m_editor->selectAll();
}

void ParamSlider::commitInlineEdit(bool commit, bool returnFocus)
{
    if (!m_editing) {
        if (returnFocus && isEnabled())
            m_slider->setFocus(Qt::OtherFocusReason);
        return;
    }
    const QString text = m_editor->text();
    m_editing = false; // guard focus-out re-entry while hiding
    int parsed = value();
    const bool valid = commit && parseEditText(text, parsed);
    m_editor->hide();
    m_valueLabel->show();
    if (valid) {
        if (parsed != value()) {
            emit exactValueEntered(parsed);
            if (value() != parsed)
                setValue(parsed);
        }
        // If the value stayed unchanged, make sure the read-out is still the
        // compact formatted text (not the raw edit buffer).
        if (m_valueLabel->text().isEmpty())
            setDefaultText();
    }
    // Return focus to the slider (never leave it on the hidden editor): Space
    // keeps working and isTextInput() no longer blocks global shortcuts.
    if (isEnabled() && (returnFocus || m_editor->hasFocus()))
        m_slider->setFocus(Qt::OtherFocusReason);
    update();
}

void ParamSlider::finishInlineEdit(bool commit)
{
    commitInlineEdit(commit, false);
}

bool ParamSlider::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_editor) {
        if (event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            if (ke->key() == Qt::Key_Escape) {
                commitInlineEdit(false, true);
                return true;
            }
            if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
                commitInlineEdit(true, true);
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            if (m_editing)
                commitInlineEdit(true, false);
            return false;
        }
        return QWidget::eventFilter(watched, event);
    }

    if (event->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton && isEnabled()
            && (watched == m_slider || watched == m_label || watched == m_valueLabel)) {
            activate();
            if (watched == m_valueLabel)
                m_valuePress = true;
        }
    } else if (event->type() == QEvent::MouseButtonRelease) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (watched == m_valueLabel && m_valuePress && me->button() == Qt::LeftButton) {
            m_valuePress = false;
            if (isEnabled()) {
                activate();
                beginInlineEdit();
                event->accept();
                return true;
            }
        }
    } else if (event->type() == QEvent::MouseButtonDblClick) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton && (watched == m_slider || watched == m_label)) {
            // Consume the second press so QSlider cannot nudge its value; the
            // owner performs the reset (and undo bookkeeping) in response.
            event->accept();
            emit resetRequested();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}
