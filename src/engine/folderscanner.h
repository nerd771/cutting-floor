// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <atomic>
#include <memory>

namespace cf {

// Thread-safe cooperative cancellation token for folder scans. Copyable so a
// worker thread can hold its own reference while the GUI keeps another.
class FolderScanCancel {
public:
    FolderScanCancel();
    void cancel();
    bool isCanceled() const;

private:
    std::shared_ptr<std::atomic_bool> m_flag;
};

struct FolderScanResult {
    QString folder;
    QStringList files; // unsorted; use sortImageFiles()
    QString error;
    bool canceled = false;
};

// Lists supported image files (JPEG, PNG, WebP, BMP, DNG; hidden files excluded)
// in a single folder (non-recursive). Checks the cancel flag periodically so
// quickly switching folders aborts obsolete scans early.
FolderScanResult scanImageFolder(const QString& folder, const FolderScanCancel& cancel);

// Natural, case-insensitive file ordering (IMG_2 before IMG_10) based on file
// names, independent of the containing folder.
QStringList sortImageFiles(QStringList files);

bool isSupportedImageSuffix(const QString& suffix);

} // namespace cf
