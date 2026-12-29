// SPDX-License-Identifier: GPL-3.0-or-later
#include "savedstore.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSaveFile>
#include <QStandardPaths>

#include <utility>

namespace cf {

namespace {

constexpr int kSavedFormatVersion = 1;
constexpr qint64 kMaxSavedFileBytes = 32 * 1024 * 1024; // sanity cap

QString resolveFilePath(const QString& path)
{
    if (path.isEmpty())
        return {};
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

QString normaliseState(const QString& value)
{
    return value.trimmed().compare(QStringLiteral("overwritten"), Qt::CaseInsensitive) == 0
        ? QStringLiteral("overwritten")
        : QStringLiteral("saved");
}

} // namespace

QString SavedStore::defaultFilePath()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (base.isEmpty())
        return {};
    return QDir(base).filePath(QStringLiteral("cutting-floor/saved.json"));
}

SavedStore::SavedStore(const QString& filePath)
    : m_filePath(filePath.trimmed().isEmpty() ? defaultFilePath() : filePath)
{
}

QString SavedStore::normalise(const QString& path)
{
    if (path.isEmpty() || path.trimmed().isEmpty())
        return {};
    return resolveFilePath(path);
}

bool SavedStore::load()
{
    m_states.clear();

    const QString path = resolveFilePath(m_filePath);
    if (path.isEmpty())
        return false;

    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
        return false;
    if (fi.size() > kMaxSavedFileBytes)
        return false;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray data = file.read(kMaxSavedFileBytes + 1);
    file.close();
    if (data.size() > kMaxSavedFileBytes)
        return false;

    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return false;

    const QJsonObject root = doc.object();
    if (root.contains(QStringLiteral("version")) && !root.value(QStringLiteral("version")).isDouble())
        return false;

    const QJsonValue savedValue = root.value(QStringLiteral("saved"));
    if (!savedValue.isArray())
        return false;

    const QJsonArray savedArray = savedValue.toArray();
    m_states.reserve(savedArray.size());
    for (const QJsonValue& value : savedArray) {
        if (value.isString()) {
            const QString normalised = normalise(value.toString());
            if (!normalised.isEmpty())
                m_states.insert(normalised, QStringLiteral("saved"));
            continue;
        }
        if (!value.isObject())
            continue;
        const QJsonObject obj = value.toObject();
        const QJsonValue pathValue = obj.value(QStringLiteral("path"));
        if (!pathValue.isString())
            continue;
        const QString normalised = normalise(pathValue.toString());
        if (normalised.isEmpty())
            continue;
        m_states.insert(normalised, normaliseState(obj.value(QStringLiteral("state")).toString()));
    }
    return true;
}

bool SavedStore::save() const
{
    const QString path = resolveFilePath(m_filePath);
    if (path.isEmpty())
        return false;

    const QFileInfo fi(path);
    if (fi.exists() && fi.isDir())
        return false;

    const QString parentPath = fi.absolutePath();
    if (parentPath.isEmpty())
        return false;
    const QFileInfo parentInfo(parentPath);
    if (parentInfo.exists() && !parentInfo.isDir())
        return false;
    if (!parentInfo.exists() && !QDir().mkpath(parentPath))
        return false;

    QJsonArray savedArray;
    for (const QString& entryPath : sortedPaths()) {
        QJsonObject obj;
        obj.insert(QStringLiteral("path"), entryPath);
        obj.insert(QStringLiteral("state"), m_states.value(entryPath, QStringLiteral("saved")));
        savedArray.append(obj);
    }

    QJsonObject root;
    root.insert(QStringLiteral("version"), kSavedFormatVersion);
    root.insert(QStringLiteral("saved"), savedArray);
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);

    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

bool SavedStore::isSaved(const QString& path) const
{
    const QString normalised = normalise(path);
    return !normalised.isEmpty() && m_states.contains(normalised);
}

QString SavedStore::stateFor(const QString& path) const
{
    const QString normalised = normalise(path);
    if (normalised.isEmpty())
        return {};
    return m_states.value(normalised);
}

bool SavedStore::markSaved(const QString& path, bool overwritten)
{
    const QString normalised = normalise(path);
    if (normalised.isEmpty())
        return false;
    const QString state = normaliseState(stateName(overwritten));
    if (m_states.value(normalised) == state)
        return false;
    m_states.insert(normalised, state);
    return true;
}

bool SavedStore::clearPath(const QString& path)
{
    const QString normalised = normalise(path);
    if (normalised.isEmpty())
        return false;
    return m_states.remove(normalised) > 0;
}

int SavedStore::clearPaths(const QStringList& paths)
{
    int removed = 0;
    for (const QString& path : paths) {
        if (clearPath(path))
            ++removed;
    }
    return removed;
}

int SavedStore::removeMissingInFolder(const QString& folder)
{
    const QString folderAbs = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
    if (folderAbs.isEmpty())
        return 0;
    QStringList stale;
    for (auto it = m_states.constBegin(); it != m_states.constEnd(); ++it) {
        const QFileInfo fi(it.key());
        if (fi.absolutePath() != folderAbs)
            continue;
        if (!fi.exists() || !fi.isFile())
            stale.append(it.key());
    }
    int removed = 0;
    for (const QString& path : stale) {
        if (m_states.remove(path) > 0)
            ++removed;
    }
    return removed;
}

bool SavedStore::setStates(const QHash<QString, QString>& states)
{
    QHash<QString, QString> next;
    next.reserve(states.size());
    for (auto it = states.constBegin(); it != states.constEnd(); ++it) {
        const QString normalised = normalise(it.key());
        if (normalised.isEmpty())
            continue;
        next.insert(normalised, normaliseState(it.value()));
    }
    if (next == m_states)
        return false;
    m_states = std::move(next);
    return true;
}

QSet<QString> SavedStore::savedPaths() const
{
    QSet<QString> out;
    out.reserve(m_states.size());
    for (auto it = m_states.constBegin(); it != m_states.constEnd(); ++it)
        out.insert(it.key());
    return out;
}

QStringList SavedStore::sortedPaths() const
{
    QStringList out;
    out.reserve(m_states.size());
    for (auto it = m_states.constBegin(); it != m_states.constEnd(); ++it)
        out.append(it.key());
    out.sort(Qt::CaseSensitive);
    return out;
}

} // namespace cf
