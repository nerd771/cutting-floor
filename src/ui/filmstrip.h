// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QCache>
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

// Thin horizontal filmstrip (96px) for the bottom of the main window.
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

signals:
    void rowActivated(int row);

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

    FilmstripModel* m_model = nullptr;
    FilmstripDelegate* m_delegate = nullptr;
    QListView* m_view = nullptr;
    QThreadPool* m_pool = nullptr;
    QCache<QString, QPixmap> m_cache;
    QSet<QString> m_failed;
    quint64 m_generation = 0;
    int m_inFlight = 0;
    int m_wheelRemainder = 0;
    bool m_centerOnResize = false;
};
