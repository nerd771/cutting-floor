// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractScrollArea>
#include <QColor>
#include <QHash>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>

#include <memory>

class QEvent;
class QFocusEvent;
class QHideEvent;
class QKeyEvent;
class QShowEvent;
class QObject;
struct ContactSheetImpl;

struct ContactSheetItem {
    QString path;     // absolute source path
    QString fileName; // display name
    bool edited = false; // unsaved session edits or an existing _edited.jpg copy
};

// Virtualised 35 mm contact sheet ("Table" tab).
//
// Rows are continuous film strips with sprocket perforations, frame numbers,
// rebate text and red wax-pencil rings around picked frames. Only the visible
// rows are painted; source thumbnails and EXIF summaries are decoded in a
// background thread pool with DCT scaling and kept in an LRU cache.
//
// All row indices in methods and signals refer to the index in the item list
// passed to setItems(), even while the "Picks" filter hides some rows.
class ContactSheetWidget : public QAbstractScrollArea {
    Q_OBJECT
public:
    enum class FilterMode { All, Picks };
    enum class SheetMode { Color, BlackWhite };

    explicit ContactSheetWidget(QWidget* parent = nullptr);
    ~ContactSheetWidget() override;

    void setItems(const QList<ContactSheetItem>& items, int currentRow = -1);
    int count() const;
    int visibleCount() const;
    QList<int> visibleRows() const;
    int currentRow() const;
    QString currentPath() const;
    void setCurrentRow(int row, bool scrollToIt = true);

    void setPicks(const QSet<QString>& picks);
    QSet<QString> picks() const;

    // Persistent saved/overwritten markers keyed by absolute path. Values are
    // "saved" or "overwritten"; painted as a small #E03A32 dot beside the
    // filename and reported in the hover tooltip.
    void setSavedStates(const QHash<QString, QString>& states);

    // Drops cached thumbnails/scaled/previews and markers for deleted paths.
    void forgetPaths(const QStringList& paths);
    bool togglePickAt(int row);
    void setPickForPath(const QString& path, bool picked);

    void setColumns(int columns); // snapped to 4, 5, 6 or 8
    int columns() const;
    void setFilterMode(FilterMode mode);
    FilterMode filterMode() const;
    void setSheetMode(SheetMode mode);
    SheetMode sheetMode() const;

    void setEditedPaths(const QSet<QString>& editedPaths);
    void updateItemEdited(const QString& path, bool edited);

    // Per-photo display rotation in quarter turns clockwise (0..3), so direct
    // TABLE rotations and sessions opened in DEVELOP show the same orientation.
    void setRotations(const QHash<QString, int>& rotations);
    QHash<QString, int> rotations() const;

    // Hold-to-preview (Space) overlay over the contact sheet. Shows the cached
    // thumbnail immediately and fades in a screen-sized background decode.
    void startPreview();
    void stopPreview();
    bool isPreviewActive() const;
    void navigatePreview(int delta); // previous/next visible frame (All/Picks aware)

    // Global coordinates near the centre of a cell (if the row is currently
    // hidden by the filter, returns the viewport centre mapped to global).
    QPoint cellCenterGlobal(int row) const;

    // Touch gesture state (used by headless tests / diagnostics).
    bool isTouchSequenceActive() const;
    bool isTouchPinching() const;

signals:
    void currentRowChanged(int row);
    void rowActivated(int row);
    void pickToggled(const QString& path, bool picked);
    void rotateRequested(int row, int direction);
    void deleteRequested(int row);
    void contextMenuRequested(int row, const QPoint& globalPos);
    void columnsChanged(int columns);

private:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void showEvent(QShowEvent* event) override;

    std::unique_ptr<ContactSheetImpl> d;
};
