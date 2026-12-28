// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QSet>
#include <QString>
#include <QStringList>

namespace cf {

// Persistent set of picked photos ("red wax rings" on the contact sheet).
// Stored in a single local JSON file so photo folders are never polluted:
//   { "version": 1, "picks": [ "/abs/path/a.jpg", "/abs/path/b.jpg" ] }
// All paths are normalised to absolute clean file paths. Writes are atomic
// (QSaveFile). The class is intended for use from the GUI thread.
class PicksStore {
public:
    explicit PicksStore(const QString& filePath = QString());

    static QString defaultFilePath();

    QString filePath() const { return m_filePath; }

    // Loads the JSON file. Missing or malformed files yield an empty set
    // (malformed != crash); returns true only when a valid file was read.
    bool load();
    // Atomically writes the current set (creating the parent directory).
    bool save() const;

    bool isPicked(const QString& path) const;
    // Returns true if the state changed.
    bool setPicked(const QString& path, bool picked);
    bool toggle(const QString& path);
    // Returns true if the state changed.
    bool setPicks(const QSet<QString>& picks);

    const QSet<QString>& picks() const { return m_picks; }
    int count() const { return static_cast<int>(m_picks.size()); }

    // Number of entries from `paths` (absolute paths, e.g. files of the open
    // folder) that are currently picked.
    int countInPaths(const QStringList& paths) const;
    // Removes picks for the given paths; returns how many were removed.
    int clearPaths(const QStringList& paths);

    // Sorted absolute paths for deterministic serialisation / display.
    QStringList sortedPicks() const;

    static QString normalise(const QString& path);

private:
    QString m_filePath;
    QSet<QString> m_picks;
};

} // namespace cf
