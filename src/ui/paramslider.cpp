// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/paramslider.h"

#include <QColor>
#include <QEvent>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPalette>
#include <QSlider>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace {

constexpr int kDefaultLabelWidth = 86;
constexpr int kDefaultValueWidth = 48;
constexpr int kRowHeight = 24;
constexpr int kSpacing = 8;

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
        f.setPointSizeF(9.0);
        m_label->setFont(f);
        QPalette pal = m_label->palette();
        pal.setColor(QPalette::WindowText, QColor(0xB0, 0xB0, 0xB0));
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
        f.setPointSizeF(8.5);
        m_valueLabel->setFont(f);
        QPalette pal = m_valueLabel->palette();
        pal.setColor(QPalette::WindowText, QColor(0xE8, 0xE8, 0xE8));
        m_valueLabel->setPalette(pal);
    }

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(kSpacing);
    layout->addWidget(m_label);
    layout->addWidget(m_slider, 1);
    layout->addWidget(m_valueLabel);

    // Slider -> row. The default numeric read-out is refreshed before
    // valueChanged() is emitted, so an owner's slot can override it with
    // setDisplayText() (for example "12.5°") without flicker.
    connect(m_slider, &QSlider::valueChanged, this, [this](int v) {
        m_valueLabel->setText(QString::number(v));
        emit valueChanged(v);
    });
    connect(m_slider, &QSlider::sliderPressed, this, &ParamSlider::sliderPressed);
    connect(m_slider, &QSlider::sliderReleased, this, &ParamSlider::sliderReleased);

    m_label->installEventFilter(this);
    m_slider->installEventFilter(this);
    m_valueLabel->installEventFilter(this);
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
}

void ParamSlider::setDefaultText()
{
    m_valueLabel->setText(QString::number(m_slider->value()));
}

bool ParamSlider::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::MouseButtonDblClick
        && (watched == m_slider || watched == m_label || watched == m_valueLabel)) {
        const auto* me = static_cast<const QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            // Consume the second press so QSlider cannot nudge its value; the
            // owner performs the reset (and undo bookkeeping) in response.
            event->accept();
            emit resetRequested();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}
