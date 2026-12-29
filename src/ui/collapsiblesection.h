// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractButton>
#include <QString>
#include <QWidget>

class QHBoxLayout;
class QVBoxLayout;
class SectionHeader;

// Compact, completely event-driven pill switch used by preset headers.
// No focus proxy: clicking it must never steal Space (before/after) from the
// canvas. Painted by hand to stay crisp without stylesheet overhead.
class ToggleSwitch : public QAbstractButton {
public:
    explicit ToggleSwitch(QWidget* parent = nullptr);

    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
};

// Lightweight accordion section in the style of Gwenview / Lightroom:
// 29 px header with a triangle, title, optional right-side action widgets,
// a small white dirty dot, a subtle reset glyph and an optional active badge.
// Expanding/collapsing is an instant setVisible() -- there are no animations
// or timers, so an idle DEVELOP panel costs zero wakeups.
class CollapsibleSection : public QWidget {
    Q_OBJECT
public:
    explicit CollapsibleSection(const QString& title, bool defaultExpanded = false,
                                const QString& settingsKey = QString(), int headerHeight = 29,
                                QWidget* parent = nullptr);
    ~CollapsibleSection() override;

    QString title() const { return m_title; }
    QWidget* headerWidget() const;
    QWidget* contentWidget() const { return m_content; }
    QVBoxLayout* contentLayout() const { return m_contentLayout; }
    void addHeaderWidget(QWidget* widget);

    void setShowResetIndicator(bool show);
    void setContextMenuEnabled(bool enabled);
    void setActiveBadge(const QString& text);
    QString activeBadge() const { return m_activeBadge; }
    bool isDirty() const { return m_dirty; }
    bool isExpanded() const { return m_expanded; }
    int headerHeight() const { return m_headerHeight; }

public slots:
    void setExpanded(bool expanded);
    void toggleExpanded();
    void setDirty(bool dirty);

signals:
    void expandedChanged(bool expanded);
    void resetRequested();
    void headerContextMenuRequested(const QPoint& globalPos);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    SectionHeader* m_header = nullptr;
    QWidget* m_content = nullptr;
    QVBoxLayout* m_outerLayout = nullptr;
    QVBoxLayout* m_contentLayout = nullptr;
    QString m_title;
    QString m_settingsKey;
    QString m_activeBadge;
    int m_headerHeight = 29;
    bool m_expanded = false;
    bool m_dirty = false;
};
