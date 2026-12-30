// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QCache>
#include <QHash>
#include <QList>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QPixmap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QWidget>

class FilmstripModel;
class FilmstripDelegate;
class ThumbTask;
class QImage;
class QListView;
class QThreadPool;
class QWidget;

// Thin horizontal filmstrip for the bottom of the main window. Its height is
// derived from thumbnail + label font metrics, the horizontal scrollbar and
// symmetric bottom breathing room; MainWindow matches the save footer to it.
//
//  * QListView + FilmstripModel + custom-painted FilmstripDelegate.
//  * Own QThreadPool (max 3 threads) decodes thumbnails through
//    cf::ImageIO::decodeScaled(path, 280). At most a small window of jobs is
//    kept in flight, always picking rows nearest to the current row first.
//  * Decoded QPixmaps live in a GUI-thread-only QCache keyed by absolute path
//    + file size + mtime; results from a previous file list are discarded.
//  * setCurrentRow() only moves the visual selection. Clicking an item or
//    calling selectNext/Previous/PageUp/PageDown updates the row, scrolls it
//    into the centre and emits rowActivated(row).
class FilmstripWidget : public QWidget {
    Q_OBJECT
public:
    explicit FilmstripWidget(QWidget* parent = nullptr);
    ~FilmstripWidget() override;

    void setFiles(const QStringList& paths, int currentRow = -1);
    void setCurrentRow(int row, bool scrollToIt = true);

    int currentRow() const;
    int count() const;
    QString currentPath() const;

    void selectPrevious();
    void selectNext();
    void selectPageUp();
    void selectPageDown();

    // Multi-selection (Ctrl/Shift + click, Ctrl+A via MainWindow).
    void selectAll();
    QList<int> selectedRows() const;
    QStringList selectedPaths() const;
    int selectedCount() const;

    // Edited-preview overrides: an override replaces the decoded source-file
    // thumbnail until clearEditedThumbnail() is called. Overrides are kept by
    // absolute path across setFiles() calls so edits survive folder switches.
    void setEditedThumbnail(const QString& path, const QImage& image);
    void clearEditedThumbnail(const QString& path);

    // Paths picked on the TABLE contact sheet (drawn as a small red wax dot).
    void setPickedPaths(const QSet<QString>& paths);

    // Saved/overwritten markers keyed by absolute path ("saved" / "overwritten").
    // Painted as a small #E03A32 dot on the thumbnail; full state in tooltip.
    void setSavedStates(const QHash<QString, QString>& states);

    // Unsaved session edits (white dot + Edited tooltip line).
    void setEditedPaths(const QSet<QString>& paths);
    void setEditedPath(const QString& path, bool edited);

    // Drops decoded thumbnail cache/overrides/markers for deleted source paths.
    void forgetPaths(const QStringList& paths);

    // Global top-centre point of a thumbnail (for anchoring menus).
    QPoint thumbnailTopCenterGlobal(int row) const;

    // Height needed by the strip (hairline + item + scrollbar + bottom margin).
    int preferredHeight() const { return m_preferredHeight; }
    QSize sizeHint() const override;

signals:
    void rowActivated(int row);
    void contextMenuRequested(int row, const QPoint& globalPos);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    friend class ThumbTask;

    void handleThumbResult(quint64 generation, const QString& key, const QImage& image);
    void pumpThumbnails();
    void centerOnRow(int row);
    void scheduleCenter();
    void setHoverRow(int row);
    int visiblePageStep() const;

    void applySelectionToModel();
    void applyPickedToModel();
    void applySavedToModel();
    void applyEditedToModel();
    void collapseSelectionToRow(int row);
    void toggleRowSelection(int row);
    void selectRangeToRow(int row, bool additive);
    void ensureSelectionForRow(int row);
    const QPixmap* overrideForPath(const QString& path) const;

    FilmstripModel* m_model = nullptr;
    FilmstripDelegate* m_delegate = nullptr;
    QListView* m_view = nullptr;
    QThreadPool* m_pool = nullptr;
    QPointer<QWidget> m_watchedWindow;
    int m_cacheLimitKb = 64 * 1024;
    QCache<QString, QPixmap> m_cache;
    QHash<QString, QPixmap> m_overrides; // edited previews by absolute path
    QSet<QString> m_failed;
    QSet<QString> m_selectedPaths;
    QSet<QString> m_pickedPaths;
    QHash<QString, QString> m_savedStates;
    QSet<QString> m_editedPaths;
    int m_selectionAnchorRow = -1;
    int m_pressRow = -1;
    bool m_leftPressed = false;
    quint64 m_generation = 0;
    int m_inFlight = 0;
    int m_wheelRemainder = 0;
    int m_itemHeight = 96;
    int m_preferredHeight = 108;
    bool m_centerOnResize = false;
    bool m_touchActive = false;
    int m_touchPoints = 0;
    bool m_touchMoved = false;
    int m_touchPressRow = -1;
    QPointF m_touchStartPos;
};
