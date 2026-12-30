// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/collapsiblesection.h"

#include <QContextMenuEvent>
#include <QEnterEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QSettings>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace {
constexpr int kRightPad = 2;
constexpr int kResetWidth = 18;
constexpr int kResetHeight = 20;
constexpr int kDotSlot = 10;
constexpr int kBaseTail = kRightPad + kResetWidth + kDotSlot + 2; // 32 px
constexpr int kBadgeHeight = 16;
constexpr int kTitleLeft = 25;
constexpr QColor kBlack(0, 0, 0);
constexpr QColor kDivider(0x1C, 0x1C, 0x1C);
constexpr QColor kTitleIdle(0xC8, 0xC8, 0xC8);
constexpr QColor kTitleActive(0xEA, 0xEA, 0xEA);
} // namespace

ToggleSwitch::ToggleSwitch(QWidget* parent)
    : QAbstractButton(parent)
{
    setCheckable(true);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::PointingHandCursor);
    setFixedSize(34, 18);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QSize ToggleSwitch::sizeHint() const
{
    return QSize(34, 18);
}

void ToggleSwitch::enterEvent(QEnterEvent* event)
{
    QAbstractButton::enterEvent(event);
    update();
}

void ToggleSwitch::leaveEvent(QEvent* event)
{
    QAbstractButton::leaveEvent(event);
    update();
}

void ToggleSwitch::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(), kBlack);
    p.setRenderHint(QPainter::Antialiasing, true);

    const bool on = isChecked();
    const bool enabled = isEnabled();
    const bool hover = enabled && underMouse();

    const QRectF track(0.5, 1.5, width() - 1.0, height() - 3.0);
    QColor fill = QColor(0x22, 0x22, 0x22);
    QColor border = hover ? QColor(0x6A, 0x6A, 0x6A) : QColor(0x4A, 0x4A, 0x4A);
    if (on) {
        fill = hover ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xE8, 0xE8, 0xE8);
        border = fill;
    }
    QColor knob = on ? QColor(0x11, 0x11, 0x11) : (hover ? QColor(0xC8, 0xC8, 0xC8) : QColor(0x9A, 0x9A, 0x9A));
    if (!enabled) {
        fill = QColor(0x15, 0x15, 0x15);
        border = QColor(0x30, 0x30, 0x30);
        knob = QColor(0x55, 0x55, 0x55);
    }
    if (isDown() && enabled)
        fill = on ? QColor(0xD4, 0xD4, 0xD4) : QColor(0x3A, 0x3A, 0x3A);

    p.setPen(QPen(border, 1.0));
    p.setBrush(fill);
    p.drawRoundedRect(track, track.height() / 2.0, track.height() / 2.0);

    constexpr double knobSize = 12.0;
    const double knobX = on ? width() - 3.0 - knobSize : 3.0;
    p.setPen(Qt::NoPen);
    p.setBrush(knob);
    p.drawEllipse(QRectF(knobX, (height() - knobSize) / 2.0, knobSize, knobSize));
}

// ---------------------------------------------------------------------------
// Custom-painted section header. Widgets added through addActionWidget() are
// real Qt buttons laid out on the right; title, arrow, badge, dirty dot and
// reset glyph are painted directly in one pass with zero child-label churn.
// ---------------------------------------------------------------------------
class SectionHeader : public QWidget {
public:
    SectionHeader(const QString& title, int height, QWidget* parent)
        : QWidget(parent), m_title(title)
    {
        setFixedHeight(height);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
        setMouseTracking(true);
        setAttribute(Qt::WA_OpaquePaintEvent, true);

        // Full hinting snaps advances to whole pixels; combined with 0.3 px
        // tracking this made the S/O pair in "LENS / SENSOR" look split
        // ("SENS OR"). Vertical hinting keeps stems crisp while preserving
        // fractional horizontal advances; a minimal 1/16 px tracking keeps
        // every glyph pair (S-E, S-O, O-R) on the same 1 px gap.
        m_titleFont = font();
        m_titleFont.setFamilies({QStringLiteral("Noto Sans"), QStringLiteral("DejaVu Sans")});
        m_titleFont.setPointSizeF(8.5);
        m_titleFont.setBold(true);
        m_titleFont.setKerning(true);
        m_titleFont.setHintingPreference(QFont::PreferVerticalHinting);
        m_titleFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.0625);

        m_arrowFont = font();
        m_arrowFont.setFamilies({QStringLiteral("DejaVu Sans"), QStringLiteral("Noto Sans")});
        m_arrowFont.setPointSizeF(10.5);

        m_resetFont = font();
        m_resetFont.setFamilies({QStringLiteral("DejaVu Sans"), QStringLiteral("Noto Sans")});
        m_resetFont.setPointSizeF(10.5);

        m_badgeFont = font();
        m_badgeFont.setPointSizeF(7.6);
        m_badgeFont.setBold(true);
        m_badgeFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);

        m_layout = new QHBoxLayout(this);
        m_layout->setContentsMargins(0, 0, kBaseTail, 0);
        m_layout->setSpacing(3);
        m_layout->addStretch(1);
    }

    void setOnToggle(std::function<void()> cb) { m_onToggle = std::move(cb); }
    void setOnReset(std::function<void()> cb) { m_onReset = std::move(cb); }
    void setOnContextMenu(std::function<void(const QPoint&)> cb) { m_onContextMenu = std::move(cb); }

    void addActionWidget(QWidget* widget)
    {
        if (!widget)
            return;
        widget->setParent(this);
        widget->setFocusPolicy(Qt::NoFocus);
        m_actionWidgets.append(widget);
        // The leading stretch stays at index 0, so appending keeps quick
        // actions right-aligned ahead of the dirty dot / reset tail.
        m_layout->addWidget(widget, 0, Qt::AlignVCenter);
        widget->show();
    }

    void setExpanded(bool expanded)
    {
        if (m_expanded == expanded)
            return;
        m_expanded = expanded;
        update();
    }

    void setDirty(bool dirty)
    {
        if (m_dirty == dirty)
            return;
        m_dirty = dirty;
        if (!dirty)
            m_resetHover = false;
        update();
    }

    void setBadge(const QString& text)
    {
        if (m_badge == text)
            return;
        m_badge = text;
        updateTailReserve();
        update();
    }

    void setShowResetIndicator(bool show)
    {
        if (m_showReset == show)
            return;
        m_showReset = show;
        if (!show) {
            m_dirty = false;
            m_resetHover = false;
        }
        updateTailReserve();
        update();
    }

    void setContextMenuEnabled(bool enabled) { m_contextEnabled = enabled; }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), kBlack);

        const int dividerY = height() - 1;
        const int contentH = dividerY;
        const bool active = m_hover || m_expanded;

        // Arrow indicator (▾ open / ▸ closed).
        p.setRenderHint(QPainter::TextAntialiasing, true);
        p.setFont(m_arrowFont);
        p.setPen(active ? kTitleActive : QColor(0xA8, 0xA8, 0xA8));
        p.drawText(QRectF(8.0, 0.0, 14.0, contentH), Qt::AlignCenter,
                   m_expanded ? QStringLiteral("▾") : QStringLiteral("▸"));

        // Title, elided before right-side actions.
        int actionsLeft = width() - m_tailReserve - 4;
        for (QWidget* w : m_actionWidgets) {
            if (w && w->isVisible())
                actionsLeft = std::min(actionsLeft, w->geometry().left() - 5);
        }
        const int titleRight = std::max(kTitleLeft, actionsLeft);
        const QRect titleRect(kTitleLeft, 0, std::max(0, titleRight - kTitleLeft), contentH);
        if (titleRect.width() > 0) {
            p.setFont(m_titleFont);
            p.setPen(active ? kTitleActive : kTitleIdle);
            const QFontMetrics fm(m_titleFont);
            p.drawText(titleRect, Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine,
                       fm.elidedText(m_title, Qt::ElideRight, titleRect.width()));
        }

        if (m_showReset) {
            const QRect rr = resetRect();
            const QPointF dotCenter(rr.left() - kDotSlot / 2.0, contentH / 2.0);

            if (!m_badge.isEmpty()) {
                const QFontMetrics bfm(m_badgeFont);
                const int badgeW = bfm.horizontalAdvance(m_badge) + 12;
                const QRectF br(width() - kBaseTail - badgeW, (contentH - kBadgeHeight) / 2.0,
                                badgeW, kBadgeHeight);
                p.setPen(QPen(QColor(0x30, 0x30, 0x30), 1.0));
                p.setBrush(QColor(0x16, 0x16, 0x16));
                p.drawRoundedRect(br.adjusted(0.5, 0.5, -0.5, -0.5), 2.5, 2.5);
                p.setFont(m_badgeFont);
                p.setPen(QColor(0xD4, 0xD4, 0xD4));
                p.drawText(br, Qt::AlignCenter, m_badge);
            }

            if (m_dirty) {
                p.setRenderHint(QPainter::Antialiasing, true);
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0xFF, 0xFF, 0xFF));
                p.drawEllipse(dotCenter, 2.0, 2.0);

                if (m_resetHover) {
                    p.setPen(Qt::NoPen);
                    p.setBrush(QColor(0x1E, 0x1E, 0x1E));
                    p.drawRoundedRect(QRectF(rr).adjusted(0.5, 0.5, -0.5, -0.5), 3.0, 3.0);
                }
                p.setFont(m_resetFont);
                p.setPen(m_resetHover ? QColor(0xFF, 0xFF, 0xFF) : QColor(0x9C, 0x9C, 0x9C));
                p.drawText(rr, Qt::AlignCenter, QStringLiteral("↺"));
            }
        }

        // Hairline separator under the header.
        p.fillRect(QRect(0, dividerY, width(), 1), kDivider);
    }

    void enterEvent(QEnterEvent* event) override
    {
        QWidget::enterEvent(event);
        if (!m_hover) {
            m_hover = true;
            update();
        }
    }

    void leaveEvent(QEvent* event) override
    {
        QWidget::leaveEvent(event);
        m_hover = false;
        if (m_resetHover) {
            m_resetHover = false;
            update();
        } else {
            update();
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            if (m_showReset && m_dirty && resetHitRect().contains(event->position().toPoint())) {
                if (m_onReset)
                    m_onReset();
            } else if (m_onToggle) {
                m_onToggle();
            }
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        bool hoverReset = m_showReset && m_dirty && resetHitRect().contains(event->position().toPoint());
        if (hoverReset != m_resetHover) {
            m_resetHover = hoverReset;
            update();
        }
        QWidget::mouseMoveEvent(event);
    }

    void contextMenuEvent(QContextMenuEvent* event) override
    {
        if (m_contextEnabled && m_onContextMenu) {
            m_onContextMenu(event->globalPos());
            event->accept();
            return;
        }
        event->ignore();
    }

private:
    static constexpr int kTailWithoutReset = 4;

    QRect resetRect() const
    {
        return QRect(width() - kRightPad - kResetWidth,
                     (height() - 1 - kResetHeight) / 2,
                     kResetWidth, kResetHeight);
    }

    // Invisible 28 x full-height touch target around the compact reset glyph.
    QRect resetHitRect() const
    {
        const QRect r = resetRect();
        const int cx = r.center().x();
        return QRect(cx - 14, 0, 28, height()).intersected(rect());
    }

    void updateTailReserve()
    {
        int tail = kTailWithoutReset;
        if (m_showReset) {
            int badgeW = 0;
            if (!m_badge.isEmpty())
                badgeW = QFontMetrics(m_badgeFont).horizontalAdvance(m_badge) + 12;
            tail = (badgeW > 0 ? kBaseTail + 4 + badgeW : kBaseTail);
        }
        if (tail == m_tailReserve)
            return;
        m_tailReserve = tail;
        m_layout->setContentsMargins(0, 0, tail, 0);
        m_layout->invalidate();
        update();
    }

    QString m_title;
    QString m_badge;
    QHBoxLayout* m_layout = nullptr;
    QList<QWidget*> m_actionWidgets;
    QFont m_titleFont;
    QFont m_arrowFont;
    QFont m_resetFont;
    QFont m_badgeFont;
    int m_tailReserve = kBaseTail;
    bool m_expanded = false;
    bool m_dirty = false;
    bool m_showReset = true;
    bool m_contextEnabled = true;
    bool m_hover = false;
    bool m_resetHover = false;
    std::function<void()> m_onToggle;
    std::function<void()> m_onReset;
    std::function<void(const QPoint&)> m_onContextMenu;
};

CollapsibleSection::CollapsibleSection(const QString& title, bool defaultExpanded,
                                       const QString& settingsKey, int headerHeight, QWidget* parent)
    : QWidget(parent), m_title(title), m_settingsKey(settingsKey), m_headerHeight(headerHeight)
{
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_OpaquePaintEvent, true);

    m_expanded = defaultExpanded;
    if (!m_settingsKey.isEmpty()) {
        QSettings s;
        m_expanded = s.value(m_settingsKey, defaultExpanded).toBool();
    }

    m_outerLayout = new QVBoxLayout(this);
    m_outerLayout->setContentsMargins(0, 0, 0, 0);
    m_outerLayout->setSpacing(0);

    m_header = new SectionHeader(title, m_headerHeight, this);
    m_header->setExpanded(m_expanded);
    m_header->setOnToggle([this]() { toggleExpanded(); });
    m_header->setOnReset([this]() { emit resetRequested(); });
    m_header->setOnContextMenu([this](const QPoint& pos) { emit headerContextMenuRequested(pos); });
    m_outerLayout->addWidget(m_header, 0);

    m_content = new QWidget(this);
    m_content->setObjectName(QStringLiteral("sectionContent"));
    m_content->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_contentLayout = new QVBoxLayout(m_content);
    m_contentLayout->setContentsMargins(4, 4, 4, 5);
    m_contentLayout->setSpacing(3);
    m_content->setVisible(m_expanded);
    m_outerLayout->addWidget(m_content, 0);
}

CollapsibleSection::~CollapsibleSection() = default;

QWidget* CollapsibleSection::headerWidget() const
{
    return m_header;
}

void CollapsibleSection::addHeaderWidget(QWidget* widget)
{
    if (m_header)
        m_header->addActionWidget(widget);
}

void CollapsibleSection::setShowResetIndicator(bool show)
{
    if (m_header)
        m_header->setShowResetIndicator(show);
}

void CollapsibleSection::setContextMenuEnabled(bool enabled)
{
    if (m_header)
        m_header->setContextMenuEnabled(enabled);
}

void CollapsibleSection::setActiveBadge(const QString& text)
{
    if (m_activeBadge == text)
        return;
    m_activeBadge = text;
    if (m_header)
        m_header->setBadge(text);
}

void CollapsibleSection::setDirty(bool dirty)
{
    if (m_dirty == dirty)
        return;
    m_dirty = dirty;
    if (m_header)
        m_header->setDirty(dirty);
}

void CollapsibleSection::setExpanded(bool expanded)
{
    if (m_expanded == expanded)
        return;
    m_expanded = expanded;
    if (m_header)
        m_header->setExpanded(expanded);
    if (m_content)
        m_content->setVisible(expanded);
    if (!m_settingsKey.isEmpty()) {
        QSettings s;
        s.setValue(m_settingsKey, expanded);
    }
    if (expanded)
        updateGeometry();
    update();
    emit expandedChanged(expanded);
}

void CollapsibleSection::toggleExpanded()
{
    setExpanded(!m_expanded);
}

void CollapsibleSection::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(), kBlack);
    if (m_expanded && height() > 0)
        p.fillRect(QRect(0, height() - 1, width(), 1), kDivider);
}
