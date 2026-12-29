// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

namespace cf {

// Persistent set of frames that were saved (Save Copy / Export As) or
// overwritten (Overwrite). Stored next to picks.json so photo folders are never
// polluted:
//   {
//     "version": 1,
//     "saved": [
//       { "path": "/abs/path/a.jpg", "state": "saved" },
//       { "path": "/abs/path/b.jpg", "state": "overwritten" }
//     ]
//   }
// Paths are normalised absolute file paths. Writes are atomic (QSaveFile).
// Intended for the GUI thread.
class SavedStore {
public:
    explicit SavedStore(const QString& filePath = QString());

    static QString defaultFilePath();
    static QString normalise(const QString& path);
    static QString stateName(bool overwritten) { return overwritten ? QStringLiteral("overwritten") : QStringLiteral("saved"); }

    QString filePath() const { return m_filePath; }

    // Loads the JSON file. Missing or malformed files yield an empty store;
    // returns true only when a valid file was read.
    bool load();
    // Atomically writes the current entries (creating the parent directory).
    bool save() const;

    bool isSaved(const QString& path) const;
    // "saved", "overwritten" or empty when not marked.
    QString stateFor(const QString& path) const;
    // Marks a frame saved/overwritten. Returns true when the stored state changed.
    bool markSaved(const QString& path, bool overwritten);
    // Removes a marker. Returns true when an entry was removed.
    bool clearPath(const QString& path);
    int clearPaths(const QStringList& paths);
    // Removes entries pointing into `folder` whose files no longer exist.
    int removeMissingInFolder(const QString& folder);

    // Returns true when the map changed. Keys are normalised paths, values are
    // "saved" or "overwritten" (unknown values fall back to "saved").
    bool setStates(const QHash<QString, QString>& states);

    const QHash<QString, QString>& states() const { return m_states; }
    QSet<QString> savedPaths() const;
    int count() const { return static_cast<int>(m_states.size()); }

    // Sorted absolute paths for deterministic serialisation.
    QStringList sortedPaths() const;

private:
    QString m_filePath;
    QHash<QString, QString> m_states; // absolute path -> "saved" | "overwritten"
};

} // namespace cf
