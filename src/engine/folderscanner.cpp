// SPDX-License-Identifier: GPL-3.0-or-later
#include "folderscanner.h"

#include <QCollator>
#include <QDir>
#include <QFileInfo>
#include <QFileInfoList>

#include <algorithm>

namespace cf {

namespace {

constexpr int kCancelCheckInterval = 16;

bool isSupportedSuffixImpl(QString suffix)
{
    while (suffix.startsWith(QLatin1Char('.')))
        suffix.remove(0, 1);
    if (suffix.isEmpty())
        return false;
    suffix = suffix.toLower();
    return suffix == QLatin1String("jpg") || suffix == QLatin1String("jpeg")
        || suffix == QLatin1String("png") || suffix == QLatin1String("webp")
        || suffix == QLatin1String("bmp");
}

QString folderKey(const QString& path)
{
    return QFileInfo(path).fileName();
}

} // namespace

FolderScanCancel::FolderScanCancel()
    : m_flag(std::make_shared<std::atomic_bool>(false))
{
}

void FolderScanCancel::cancel()
{
    if (m_flag)
        m_flag->store(true, std::memory_order_release);
}

bool FolderScanCancel::isCanceled() const
{
    return m_flag && m_flag->load(std::memory_order_acquire);
}

bool isSupportedImageSuffix(const QString& suffix)
{
    return isSupportedSuffixImpl(suffix);
}

FolderScanResult scanImageFolder(const QString& folder, const FolderScanCancel& cancel)
{
    FolderScanResult result;
    if (!folder.isEmpty())
        result.folder = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());

    if (cancel.isCanceled()) {
        result.canceled = true;
        return result;
    }

    if (folder.isEmpty()) {
        result.error = QStringLiteral("Folder does not exist");
        return result;
    }

    const QFileInfo folderInfo(folder);
    if (!folderInfo.exists() || !folderInfo.isDir()) {
        result.error = QStringLiteral("Folder does not exist");
        return result;
    }
    if (!folderInfo.isReadable()) {
        result.error = QStringLiteral("Folder is not readable");
        return result;
    }

    const QDir dir(result.folder);
    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Readable, QDir::NoSort);

    if (cancel.isCanceled()) {
        result.canceled = true;
        result.files.clear();
        return result;
    }

    result.files.reserve(entries.size());
    int checked = 0;
    for (const QFileInfo& entry : entries) {
        if ((checked++ % kCancelCheckInterval) == 0 && cancel.isCanceled()) {
            result.canceled = true;
            result.files.clear();
            return result;
        }
        if (isSupportedSuffixImpl(entry.suffix()))
            result.files.append(QDir::cleanPath(entry.absoluteFilePath()));
    }

    if (cancel.isCanceled()) {
        result.canceled = true;
        result.files.clear();
    }
    return result;
}

QStringList sortImageFiles(QStringList files)
{
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);

    std::sort(files.begin(), files.end(), [&collator](const QString& a, const QString& b) {
        const QString aName = folderKey(a);
        const QString bName = folderKey(b);
        const int cmp = collator.compare(aName, bName);
        if (cmp != 0)
            return cmp < 0;
        return a < b;
    });
    return files;
}

} // namespace cf
