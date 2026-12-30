// SPDX-License-Identifier: GPL-3.0-or-later
#include "printprofile.h"

#include <lcms2.h>

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QPainter>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define CF_PRINT_SIMD __attribute__((target_clones("default", "arch=x86-64-v3")))
#else
#define CF_PRINT_SIMD
#endif

namespace cf {

namespace {

int clampInt(int v, int lo, int hi)
{
    return std::clamp(v, lo, hi);
}

double clampDouble(double v, double lo, double hi)
{
    return std::clamp(v, lo, hi);
}

QString normalizeBackend(const QString& backend)
{
    const QString b = backend.trimmed().toLower();
    if (b == QLatin1String("cups") || b == QLatin1String("cups / gutenprint")
        || b == QLatin1String("cups/gutenprint"))
        return QStringLiteral("cups");
    if (b == QLatin1String("dryrun") || b == QLatin1String("dry run")
        || b == QLatin1String("dry_run"))
        return QStringLiteral("dryrun");
    if (b == QLatin1String("direct") || b == QLatin1String("direct usb")
        || b == QLatin1String("direct usb (embedded)"))
        return QStringLiteral("direct");
    return backend.trimmed().isEmpty() ? QStringLiteral("direct") : backend.trimmed();
}

QString safeFileComponent(QString s)
{
    s = s.trimmed();
    for (QChar& ch : s) {
        if (!(ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_') || ch == QLatin1Char('.')))
            ch = QLatin1Char('_');
    }
    while (s.contains(QStringLiteral("__")))
        s.replace(QStringLiteral("__"), QStringLiteral("_"));
    if (s.isEmpty())
        s = QStringLiteral("profile");
    return s.left(64);
}

QFont targetFont(int px, bool bold = false)
{
    QFont f;
    f.setFamilies({QStringLiteral("DejaVu Sans Mono"), QStringLiteral("Noto Sans Mono"),
                   QStringLiteral("monospace")});
    f.setPixelSize(px);
    f.setWeight(bold ? QFont::Bold : QFont::Normal);
    f.setHintingPreference(QFont::PreferFullHinting);
    return f;
}

QColor patchColor(int r, int g, int b)
{
    return QColor(clampInt(r, 0, 255), clampInt(g, 0, 255), clampInt(b, 0, 255));
}

QList<QColor> skinTones()
{
    return {
        patchColor(255, 224, 196), patchColor(238, 195, 160), patchColor(214, 163, 126),
        patchColor(184, 128, 96), patchColor(148, 96, 70), patchColor(108, 68, 50),
        patchColor(246, 205, 174), patchColor(165, 108, 78)
    };
}

QList<QColor> hueSamples()
{
    // RGBCMY at full saturation; scaled for the three saturation rows.
    return {
        patchColor(255, 0, 0), patchColor(0, 255, 0), patchColor(0, 0, 255),
        patchColor(0, 255, 255), patchColor(255, 0, 255), patchColor(255, 255, 0)
    };
}

// 1D LUTs + 3-zone balance row kernel. Cache-friendly: three 256-entry LUTs,
// two 256-entry luma weight tables and a single pass per row, no allocations.
struct ProfileLut {
    unsigned char lut[3][256]{};
    float shadowW[256]{};
    float highlightW[256]{};
    float shadowDelta[3]{};
    float highlightDelta[3]{};
    float saturation = 1.0f;
    bool hasZones = false;
    bool hasSat = false;
};

void buildProfileLut(const PrintProfile& p, ProfileLut& l)
{
    const int density = clampInt(p.density, -50, 50);
    const double gamma = clampDouble(p.gamma, 0.60, 1.60);
    const int blackLift = clampInt(p.blackLift, 0, 25);
    const int rolloff = clampInt(p.highlightRolloff, 0, 40);
    const int contrast = clampInt(p.contrast, -50, 50);
    const double gains[3] = {
        1.0 + clampInt(p.globalR, -30, 30) / 100.0,
        1.0 + clampInt(p.globalG, -30, 30) / 100.0,
        1.0 + clampInt(p.globalB, -30, 30) / 100.0
    };
    const double exposure = std::pow(2.0, density / 50.0);
    const double contrastFactor = 1.0 + contrast / 100.0;
    const double lift = blackLift / 255.0;
    const double roll = rolloff / 40.0;
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < 256; ++i) {
            double v = i / 255.0;
            v *= exposure;
            v = clampDouble(v, 0.0, 1.0);
            v = std::pow(v, 1.0 / gamma);
            v = 0.5 + (v - 0.5) * contrastFactor;
            if (lift > 0.0)
                v += lift * std::pow(1.0 - clampDouble(v, 0.0, 1.0), 2.0);
            if (roll > 0.0) {
                const double vv = clampDouble(v, 0.0, 1.0);
                v -= roll * 0.18 * std::pow(vv, 6.0);
            }
            v *= gains[c];
            l.lut[c][i] = static_cast<unsigned char>(clampInt(static_cast<int>(std::lround(v * 255.0)), 0, 255));
        }
    }
    for (int i = 0; i < 256; ++i) {
        const double y = i / 255.0;
        l.shadowW[i] = static_cast<float>((1.0 - y) * (1.0 - y));
        l.highlightW[i] = static_cast<float>(y * y);
    }
    l.shadowDelta[0] = clampInt(p.shadowR, -30, 30) * 0.35f;
    l.shadowDelta[1] = clampInt(p.shadowG, -30, 30) * 0.35f;
    l.shadowDelta[2] = clampInt(p.shadowB, -30, 30) * 0.35f;
    l.highlightDelta[0] = clampInt(p.highlightR, -30, 30) * 0.35f;
    l.highlightDelta[1] = clampInt(p.highlightG, -30, 30) * 0.35f;
    l.highlightDelta[2] = clampInt(p.highlightB, -30, 30) * 0.35f;
    l.hasZones = p.shadowR != 0 || p.shadowG != 0 || p.shadowB != 0
        || p.highlightR != 0 || p.highlightG != 0 || p.highlightB != 0;
    l.saturation = static_cast<float>(1.0 + clampInt(p.saturation, -50, 50) / 100.0);
    l.hasSat = p.saturation != 0;
}

CF_PRINT_SIMD
void applyProfileRow(const unsigned char* src, unsigned char* dst, int width,
                     const unsigned char* lutR, const unsigned char* lutG,
                     const unsigned char* lutB, const float* shadowW,
                     const float* highlightW, float shR, float shG, float shB,
                     float hiR, float hiG, float hiB, float saturation,
                     int hasZones, int hasSat)
{
    for (int x = 0; x < width; ++x) {
        const unsigned char* in = src + x * 3;
        unsigned char* out = dst + x * 3;
        int r = lutR[in[0]];
        int g = lutG[in[1]];
        int b = lutB[in[2]];
        if (hasZones) {
            const int l = (77 * r + 150 * g + 29 * b) >> 8;
            const float ws = shadowW[l];
            const float wh = highlightW[l];
            r += static_cast<int>(std::lround(shR * ws + hiR * wh));
            g += static_cast<int>(std::lround(shG * ws + hiG * wh));
            b += static_cast<int>(std::lround(shB * ws + hiB * wh));
        }
        if (hasSat) {
            const float l = (77.0f * r + 150.0f * g + 29.0f * b) / 256.0f;
            r = static_cast<int>(std::lround(l + (r - l) * saturation));
            g = static_cast<int>(std::lround(l + (g - l) * saturation));
            b = static_cast<int>(std::lround(l + (b - l) * saturation));
        }
        out[0] = static_cast<unsigned char>(clampInt(r, 0, 255));
        out[1] = static_cast<unsigned char>(clampInt(g, 0, 255));
        out[2] = static_cast<unsigned char>(clampInt(b, 0, 255));
    }
}

QImage ensureRgb888(const QImage& img)
{
    if (img.isNull())
        return img;
    if (img.format() == QImage::Format_RGB888)
        return img;
    return img.convertToFormat(QImage::Format_RGB888);
}

} // namespace

// ---------------------------------------------------------------------------
// PrintProfile JSON
// ---------------------------------------------------------------------------

bool PrintProfile::operator==(const PrintProfile& o) const
{
    return name == o.name && printerModel == o.printerModel && backend == o.backend
        && mediaName == o.mediaName && printerSerial == o.printerSerial && note == o.note
        && density == o.density && qFuzzyCompare(gamma + 1.0, o.gamma + 1.0)
        && blackLift == o.blackLift && highlightRolloff == o.highlightRolloff
        && contrast == o.contrast && saturation == o.saturation
        && globalR == o.globalR && globalG == o.globalG && globalB == o.globalB
        && shadowR == o.shadowR && shadowG == o.shadowG && shadowB == o.shadowB
        && highlightR == o.highlightR && highlightG == o.highlightG && highlightB == o.highlightB
        && iccPath == o.iccPath && renderingIntent == o.renderingIntent
        && blackPointCompensation == o.blackPointCompensation;
}

bool PrintProfile::isNeutral() const
{
    return density == 0 && qFuzzyCompare(gamma + 1.0, 2.0) && blackLift == 0
        && highlightRolloff == 0 && contrast == 0 && saturation == 0
        && globalR == 0 && globalG == 0 && globalB == 0
        && shadowR == 0 && shadowG == 0 && shadowB == 0
        && highlightR == 0 && highlightG == 0 && highlightB == 0
        && iccPath.trimmed().isEmpty();
}

void PrintProfile::resetTone()
{
    density = 0;
    gamma = 1.0;
    blackLift = 0;
    highlightRolloff = 0;
    contrast = 0;
    saturation = 0;
    globalR = globalG = globalB = 0;
    shadowR = shadowG = shadowB = 0;
    highlightR = highlightG = highlightB = 0;
    iccPath.clear();
    renderingIntent = 1;
    blackPointCompensation = true;
}

QString PrintProfile::normalizeBackendKey(const QString& backend)
{
    return normalizeBackend(backend);
}

QString PrintProfile::backendDisplayName(const QString& backendKey)
{
    const QString k = normalizeBackend(backendKey);
    if (k == QLatin1String("direct"))
        return QStringLiteral("Direct USB");
    if (k == QLatin1String("cups"))
        return QStringLiteral("CUPS");
    if (k == QLatin1String("dryrun"))
        return QStringLiteral("Dry Run");
    return backendKey;
}

QString PrintProfile::key() const
{
    return printerModel.trimmed() + QLatin1Char('|') + normalizeBackend(backend)
        + QLatin1Char('|') + mediaName.trimmed();
}

QJsonObject PrintProfile::toJson() const
{
    QJsonObject o;
    o[QStringLiteral("name")] = name;
    o[QStringLiteral("printerModel")] = printerModel;
    o[QStringLiteral("backend")] = normalizeBackend(backend);
    o[QStringLiteral("mediaName")] = mediaName;
    o[QStringLiteral("printerSerial")] = printerSerial;
    o[QStringLiteral("note")] = note;
    o[QStringLiteral("density")] = clampInt(density, -50, 50);
    o[QStringLiteral("gamma")] = clampDouble(gamma, 0.60, 1.60);
    o[QStringLiteral("blackLift")] = clampInt(blackLift, 0, 25);
    o[QStringLiteral("highlightRolloff")] = clampInt(highlightRolloff, 0, 40);
    o[QStringLiteral("contrast")] = clampInt(contrast, -50, 50);
    o[QStringLiteral("saturation")] = clampInt(saturation, -50, 50);
    o[QStringLiteral("globalR")] = clampInt(globalR, -30, 30);
    o[QStringLiteral("globalG")] = clampInt(globalG, -30, 30);
    o[QStringLiteral("globalB")] = clampInt(globalB, -30, 30);
    o[QStringLiteral("shadowR")] = clampInt(shadowR, -30, 30);
    o[QStringLiteral("shadowG")] = clampInt(shadowG, -30, 30);
    o[QStringLiteral("shadowB")] = clampInt(shadowB, -30, 30);
    o[QStringLiteral("highlightR")] = clampInt(highlightR, -30, 30);
    o[QStringLiteral("highlightG")] = clampInt(highlightG, -30, 30);
    o[QStringLiteral("highlightB")] = clampInt(highlightB, -30, 30);
    o[QStringLiteral("iccPath")] = iccPath;
    o[QStringLiteral("renderingIntent")] = clampInt(renderingIntent, 0, 1);
    o[QStringLiteral("blackPointCompensation")] = blackPointCompensation;
    return o;
}

bool PrintProfile::fromJson(const QJsonObject& o, PrintProfile& out)
{
    PrintProfile p;
    p.name = o.value(QStringLiteral("name")).toString().trimmed();
    p.printerModel = o.value(QStringLiteral("printerModel")).toString().trimmed();
    p.backend = normalizeBackend(o.value(QStringLiteral("backend")).toString());
    p.mediaName = o.value(QStringLiteral("mediaName")).toString().trimmed();
    p.printerSerial = o.value(QStringLiteral("printerSerial")).toString().trimmed();
    p.note = o.value(QStringLiteral("note")).toString();
    p.density = clampInt(o.value(QStringLiteral("density")).toInt(0), -50, 50);
    p.gamma = clampDouble(o.value(QStringLiteral("gamma")).toDouble(1.0), 0.60, 1.60);
    p.blackLift = clampInt(o.value(QStringLiteral("blackLift")).toInt(0), 0, 25);
    p.highlightRolloff = clampInt(o.value(QStringLiteral("highlightRolloff")).toInt(0), 0, 40);
    p.contrast = clampInt(o.value(QStringLiteral("contrast")).toInt(0), -50, 50);
    p.saturation = clampInt(o.value(QStringLiteral("saturation")).toInt(0), -50, 50);
    p.globalR = clampInt(o.value(QStringLiteral("globalR")).toInt(0), -30, 30);
    p.globalG = clampInt(o.value(QStringLiteral("globalG")).toInt(0), -30, 30);
    p.globalB = clampInt(o.value(QStringLiteral("globalB")).toInt(0), -30, 30);
    p.shadowR = clampInt(o.value(QStringLiteral("shadowR")).toInt(0), -30, 30);
    p.shadowG = clampInt(o.value(QStringLiteral("shadowG")).toInt(0), -30, 30);
    p.shadowB = clampInt(o.value(QStringLiteral("shadowB")).toInt(0), -30, 30);
    p.highlightR = clampInt(o.value(QStringLiteral("highlightR")).toInt(0), -30, 30);
    p.highlightG = clampInt(o.value(QStringLiteral("highlightG")).toInt(0), -30, 30);
    p.highlightB = clampInt(o.value(QStringLiteral("highlightB")).toInt(0), -30, 30);
    p.iccPath = o.value(QStringLiteral("iccPath")).toString();
    p.renderingIntent = clampInt(o.value(QStringLiteral("renderingIntent")).toInt(1), 0, 1);
    p.blackPointCompensation = o.value(QStringLiteral("blackPointCompensation")).toBool(true);
    out = p;
    return true;
}

QString profileSummary(const PrintProfile& p)
{
    QStringList parts;
    parts << QStringLiteral("D:%1").arg(p.density)
          << QStringLiteral("G:%1").arg(p.gamma, 0, 'f', 2)
          << QStringLiteral("Lift:%1").arg(p.blackLift)
          << QStringLiteral("Roll:%1").arg(p.highlightRolloff)
          << QStringLiteral("Con:%1").arg(p.contrast)
          << QStringLiteral("Sat:%1").arg(p.saturation)
          << QStringLiteral("RGB:%1/%2/%3").arg(p.globalR).arg(p.globalG).arg(p.globalB)
          << QStringLiteral("Sh:%1/%2/%3").arg(p.shadowR).arg(p.shadowG).arg(p.shadowB)
          << QStringLiteral("Hi:%1/%2/%3").arg(p.highlightR).arg(p.highlightG).arg(p.highlightB);
    if (!p.iccPath.trimmed().isEmpty())
        parts << QStringLiteral("ICC:%1").arg(QFileInfo(p.iccPath).fileName());
    return parts.join(QStringLiteral(" · "));
}

// ---------------------------------------------------------------------------
// PrintProfileStore
// ---------------------------------------------------------------------------

PrintProfileStore::PrintProfileStore(const QString& filePath)
{
    m_filePath = filePath.isEmpty() ? defaultFilePath() : QFileInfo(filePath).absoluteFilePath();
    m_profilesDir = QFileInfo(m_filePath).absoluteDir().filePath(QStringLiteral("print_profiles"));
}

QString PrintProfileStore::defaultFilePath()
{
    const QString home = QDir::homePath();
    return QDir(home).filePath(QStringLiteral(".config/cutting-floor/print_profiles.json"));
}

QString PrintProfileStore::defaultProfilesDir()
{
    const QString home = QDir::homePath();
    return QDir(home).filePath(QStringLiteral(".config/cutting-floor/print_profiles"));
}

QString PrintProfileStore::filePath() const
{
    return m_filePath;
}

QString PrintProfileStore::profilesDir() const
{
    return m_profilesDir;
}

bool PrintProfileStore::load()
{
    m_profiles.clear();
    QFile f(m_filePath);
    if (!f.exists())
        return false;
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError)
        return false;
    QJsonArray arr;
    if (doc.isArray())
        arr = doc.array();
    else if (doc.isObject())
        arr = doc.object().value(QStringLiteral("profiles")).toArray();
    else
        return false;
    for (const QJsonValue& v : arr) {
        PrintProfile p;
        if (v.isObject() && PrintProfile::fromJson(v.toObject(), p) && !p.name.isEmpty())
            m_profiles.append(p);
    }
    return true;
}

bool PrintProfileStore::save(QString* error) const
{
    const QFileInfo fi(m_filePath);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (error)
            *error = QStringLiteral("Cannot create config folder: %1").arg(fi.absolutePath());
        return false;
    }
    QJsonArray arr;
    for (const PrintProfile& p : m_profiles)
        arr.append(p.toJson());
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("profiles")] = arr;
    QSaveFile f(m_filePath);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("Cannot write profile store: %1").arg(m_filePath);
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (error)
            *error = QStringLiteral("Cannot commit profile store: %1").arg(m_filePath);
        return false;
    }
    return true;
}

int PrintProfileStore::indexOfName(const QString& name) const
{
    for (int i = 0; i < m_profiles.size(); ++i) {
        if (m_profiles.at(i).name == name)
            return i;
    }
    return -1;
}

const PrintProfile* PrintProfileStore::findFor(const QString& printerModel, const QString& backend,
                                               const QString& mediaName, const QString& serial) const
{
    const QString wantedBackend = normalizeBackend(backend);
    const PrintProfile* fallback = nullptr;
    for (const PrintProfile& p : m_profiles) {
        if (normalizeBackend(p.backend) != wantedBackend)
            continue;
        if (!printerModel.isEmpty() && p.printerModel.compare(printerModel, Qt::CaseInsensitive) != 0)
            continue;
        if (!mediaName.isEmpty() && p.mediaName.compare(mediaName, Qt::CaseInsensitive) != 0)
            continue;
        if (!serial.isEmpty() && !p.printerSerial.isEmpty() && p.printerSerial != serial)
            continue;
        if (!serial.isEmpty() && p.printerSerial == serial)
            return &p;
        if (!fallback)
            fallback = &p;
    }
    return fallback;
}

bool PrintProfileStore::upsert(const PrintProfile& profileIn, QString* error)
{
    PrintProfile p = profileIn;
    if (p.name.trimmed().isEmpty())
        p.name = QStringLiteral("Profile");
    p.name = p.name.trimmed();
    p.backend = normalizeBackend(p.backend);
    const int idx = indexOfName(p.name);
    if (idx >= 0)
        m_profiles[idx] = p;
    else
        m_profiles.append(p);
    return save(error);
}

bool PrintProfileStore::remove(int index, QString* error)
{
    if (index < 0 || index >= m_profiles.size())
        return false;
    m_profiles.removeAt(index);
    return save(error);
}

bool PrintProfileStore::duplicate(int index, const QString& newNameIn)
{
    if (index < 0 || index >= m_profiles.size())
        return false;
    PrintProfile copy = m_profiles.at(index);
    QString base = newNameIn.trimmed();
    if (base.isEmpty())
        base = copy.name + QStringLiteral(" copy");
    QString name = base;
    int n = 2;
    while (indexOfName(name) >= 0)
        name = QStringLiteral("%1 %2").arg(base).arg(n++);
    copy.name = name;
    m_profiles.append(copy);
    return save();
}

bool PrintProfileStore::rename(int index, const QString& newNameIn)
{
    if (index < 0 || index >= m_profiles.size())
        return false;
    const QString name = newNameIn.trimmed();
    if (name.isEmpty())
        return false;
    const int existing = indexOfName(name);
    if (existing >= 0 && existing != index)
        return false;
    m_profiles[index].name = name;
    return save();
}

bool PrintProfileStore::reset(int index)
{
    if (index < 0 || index >= m_profiles.size())
        return false;
    m_profiles[index].resetTone();
    return save();
}

QString PrintProfileStore::adoptIcc(const QString& sourcePath, const QString& profileName)
{
    if (sourcePath.trimmed().isEmpty() || !QFileInfo::exists(sourcePath))
        return {};
    const QFileInfo fi(sourcePath);
    if (!QDir().mkpath(m_profilesDir))
        return {};
    const QString targetName = safeFileComponent(profileName) + QLatin1Char('_')
        + safeFileComponent(fi.fileName());
    const QString target = QDir(m_profilesDir).filePath(targetName);
    if (QFileInfo(target).absoluteFilePath() == fi.absoluteFilePath())
        return target;
    QFile::remove(target);
    if (!QFile::copy(fi.absoluteFilePath(), target))
        return {};
    return target;
}

bool PrintProfileStore::exportProfile(int index, const QString& path, QString* error) const
{
    if (index < 0 || index >= m_profiles.size()) {
        if (error)
            *error = QStringLiteral("No profile selected");
        return false;
    }
    const PrintProfile& p = m_profiles.at(index);
    QJsonObject root;
    root[QStringLiteral("format")] = QStringLiteral("cutting-floor-print-profile");
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("profile")] = p.toJson();
    if (!p.iccPath.trimmed().isEmpty() && QFileInfo::exists(p.iccPath)) {
        QFile icc(p.iccPath);
        if (icc.open(QIODevice::ReadOnly)) {
            const QByteArray data = icc.readAll();
            root[QStringLiteral("iccData")] = QString::fromLatin1(data.toBase64());
            root[QStringLiteral("iccFileName")] = QFileInfo(p.iccPath).fileName();
        }
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("Cannot open export file: %1").arg(path);
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (error)
            *error = QStringLiteral("Cannot write export file: %1").arg(path);
        return false;
    }
    return true;
}

bool PrintProfileStore::importProfile(const QString& path, PrintProfile* imported, QString* error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("Cannot open profile file: %1").arg(path);
        return false;
    }
    QJsonParseError perr{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error)
            *error = QStringLiteral("Invalid profile file: %1").arg(path);
        return false;
    }
    const QJsonObject root = doc.object();
    QJsonObject pobj = root.value(QStringLiteral("profile")).toObject();
    if (pobj.isEmpty())
        pobj = root;
    PrintProfile p;
    if (!PrintProfile::fromJson(pobj, p) || p.name.trimmed().isEmpty()) {
        if (error)
            *error = QStringLiteral("Profile file has no valid profile");
        return false;
    }
    const QString iccB64 = root.value(QStringLiteral("iccData")).toString();
    if (!iccB64.isEmpty()) {
        const QByteArray data = QByteArray::fromBase64(iccB64.toLatin1());
        if (!data.isEmpty() && QDir().mkpath(m_profilesDir)) {
            QString iccName = root.value(QStringLiteral("iccFileName")).toString();
            if (iccName.trimmed().isEmpty())
                iccName = QFileInfo(p.iccPath).fileName();
            if (iccName.trimmed().isEmpty())
                iccName = QStringLiteral("profile.icc");
            const QString target = QDir(m_profilesDir).filePath(
                safeFileComponent(p.name) + QLatin1Char('_') + safeFileComponent(iccName));
            QFile out(target);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(data) == data.size()) {
                out.close();
                p.iccPath = target;
            } else if (error) {
                *error = QStringLiteral("Cannot extract embedded ICC profile");
            }
        }
    } else if (!p.iccPath.trimmed().isEmpty() && QFileInfo::exists(p.iccPath)) {
        const QString adopted = adoptIcc(p.iccPath, p.name);
        if (!adopted.isEmpty())
            p.iccPath = adopted;
    }
    if (imported)
        *imported = p;
    // Ensure the imported profile gets a unique name if one already exists.
    QString name = p.name;
    int n = 2;
    while (indexOfName(name) >= 0)
        name = QStringLiteral("%1 (%2)").arg(p.name).arg(n++);
    p.name = name;
    if (imported)
        *imported = p;
    m_profiles.append(p);
    return save(error);
}

// ---------------------------------------------------------------------------
// Print media / profile render / layout
// ---------------------------------------------------------------------------

QSize printCanvasSize(PrintMedia media)
{
    // Design canvas is landscape 3:2 at 300 dpi. P is the requested
    // 1872x1248 sheet; L uses the selphy_print CP-xxx 1100x1456 native
    // raster rotated to landscape (1456x1100).
    if (media == PrintMedia::LP)
        return QSize(1456, 1100);
    return QSize(1872, 1248);
}

QString printMediaDisplayName(PrintMedia media)
{
    if (media == PrintMedia::LP)
        return QStringLiteral("L (89×119 mm)");
    return QStringLiteral("Postcard 10×15 (P)");
}

QImage applyProfile(const QImage& srcIn, const PrintProfile& profile, QString* error)
{
    if (error)
        error->clear();
    if (srcIn.isNull()) {
        if (error)
            *error = QStringLiteral("Empty image");
        return QImage();
    }
    QImage img = ensureRgb888(srcIn);
    if (img.isNull()) {
        if (error)
            *error = QStringLiteral("Cannot convert image to RGB888");
        return QImage();
    }

    // 1) Optional ICC transform via lcms2 (sRGB -> profile), row-streamed.
    const QString icc = profile.iccPath.trimmed();
    if (!icc.isEmpty()) {
        const QByteArray native = QFile::encodeName(icc);
        cmsHPROFILE dst = cmsOpenProfileFromFile(native.constData(), "r");
        if (!dst) {
            if (error)
                *error = QStringLiteral("Cannot open ICC profile: %1").arg(icc);
            return QImage();
        }
        cmsHPROFILE srgb = cmsCreate_sRGBProfile();
        if (!srgb) {
            cmsCloseProfile(dst);
            if (error)
                *error = QStringLiteral("Cannot create sRGB profile");
            return QImage();
        }
        if (cmsGetColorSpace(dst) != cmsSigRgbData) {
            cmsCloseProfile(dst);
            cmsCloseProfile(srgb);
            if (error)
                *error = QStringLiteral("ICC profile is not an RGB profile: %1").arg(icc);
            return QImage();
        }
        const cmsUInt32Number intent = profile.renderingIntent == 0 ? INTENT_PERCEPTUAL : INTENT_RELATIVE_COLORIMETRIC;
        cmsUInt32Number flags = cmsFLAGS_NOOPTIMIZE;
        if (profile.blackPointCompensation)
            flags |= cmsFLAGS_BLACKPOINTCOMPENSATION;
        cmsHTRANSFORM xform = cmsCreateTransform(srgb, TYPE_RGB_8, dst, TYPE_RGB_8, intent, flags);
        if (!xform) {
            cmsCloseProfile(dst);
            cmsCloseProfile(srgb);
            if (error)
                *error = QStringLiteral("Cannot create ICC transform for: %1").arg(icc);
            return QImage();
        }
        std::vector<unsigned char> row(static_cast<size_t>(img.width()) * 3u);
        for (int y = 0; y < img.height(); ++y) {
            const unsigned char* srcLine = img.constScanLine(y);
            cmsDoTransform(xform, srcLine, row.data(), static_cast<cmsUInt32Number>(img.width()));
            std::memcpy(img.scanLine(y), row.data(), row.size());
        }
        cmsDeleteTransform(xform);
        cmsCloseProfile(dst);
        cmsCloseProfile(srgb);
    }

    // 2) Parametric 1D LUT + 3-zone balance + saturation.
    if (profile.isNeutral())
        return img;
    ProfileLut lut;
    buildProfileLut(profile, lut);
    for (int y = 0; y < img.height(); ++y) {
        const unsigned char* srcLine = img.constScanLine(y);
        unsigned char* dstLine = img.scanLine(y);
        applyProfileRow(srcLine, dstLine, img.width(), lut.lut[0], lut.lut[1], lut.lut[2],
                        lut.shadowW, lut.highlightW, lut.shadowDelta[0], lut.shadowDelta[1],
                        lut.shadowDelta[2], lut.highlightDelta[0], lut.highlightDelta[1],
                        lut.highlightDelta[2], lut.saturation, lut.hasZones ? 1 : 0,
                        lut.hasSat ? 1 : 0);
    }
    return img;
}

QImage applySoftProof(const QImage& srcIn)
{
    if (srcIn.isNull())
        return QImage();
    QImage img = ensureRgb888(srcIn);
    if (img.isNull())
        return QImage();
    // Paper simulation: slightly warm paper white and lifted black, preview only.
    static const double kWhite[3] = {247.0, 245.0, 240.0};
    static const double kBlack[3] = {8.0, 8.0, 7.0};
    unsigned char lut[3][256];
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < 256; ++i) {
            const double t = i / 255.0;
            const double v = kBlack[c] + t * (kWhite[c] - kBlack[c]);
            lut[c][i] = static_cast<unsigned char>(clampInt(static_cast<int>(std::lround(v)), 0, 255));
        }
    }
    for (int y = 0; y < img.height(); ++y) {
        const unsigned char* srcLine = img.constScanLine(y);
        unsigned char* dstLine = img.scanLine(y);
        for (int x = 0; x < img.width(); ++x) {
            const unsigned char* in = srcLine + x * 3;
            unsigned char* out = dstLine + x * 3;
            out[0] = lut[0][in[0]];
            out[1] = lut[1][in[1]];
            out[2] = lut[2][in[2]];
        }
    }
    return img;
}

QImage composePrintCanvas(const QImage& editedFull, const PrintComposeOptions& opt, QString* error)
{
    if (error)
        error->clear();
    if (editedFull.isNull()) {
        if (error)
            *error = QStringLiteral("No source image");
        return QImage();
    }
    QImage img = ensureRgb888(editedFull);
    if (img.isNull()) {
        if (error)
            *error = QStringLiteral("Cannot convert image to RGB888");
        return QImage();
    }
    const QSize canvasSize = (opt.outputSize.isValid() && !opt.outputSize.isEmpty())
        ? opt.outputSize : printCanvasSize(opt.media);
    const bool canvasLandscape = canvasSize.width() >= canvasSize.height();
    if (opt.autoRotate) {
        const bool imgLandscape = img.width() >= img.height();
        if (imgLandscape != canvasLandscape)
            img = img.transformed(QTransform().rotate(90));
    }
    if (opt.applyCalibration)
        img = applyProfile(img, opt.profile, error);
    if (img.isNull())
        return QImage();

    QImage canvas(canvasSize, QImage::Format_RGB888);
    if (canvas.isNull()) {
        if (error)
            *error = QStringLiteral("Cannot allocate print canvas");
        return QImage();
    }
    if (opt.layout == PrintLayout::FitWithBorder) {
        canvas.fill(Qt::white);
        const int margin = std::max(12, static_cast<int>(std::lround(std::min(canvas.width(), canvas.height()) * 0.045)));
        const int innerW = std::max(1, canvas.width() - 2 * margin);
        const int innerH = std::max(1, canvas.height() - 2 * margin);
        const double scale = std::min(static_cast<double>(innerW) / img.width(),
                                      static_cast<double>(innerH) / img.height());
        const int tw = std::max(1, static_cast<int>(std::lround(img.width() * scale)));
        const int th = std::max(1, static_cast<int>(std::lround(img.height() * scale)));
        const QImage scaled = img.scaled(tw, th, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (scaled.isNull()) {
            if (error)
                *error = QStringLiteral("Print image scaling failed");
            return QImage();
        }
        const int dx = (canvas.width() - tw) / 2;
        const int dy = (canvas.height() - th) / 2;
        QPainter p(&canvas);
        p.drawImage(dx, dy, scaled);
    } else {
        const double zoom = clampDouble(opt.cropZoom, 1.0, 4.0);
        const double scale = std::max(static_cast<double>(canvas.width()) / img.width(),
                                      static_cast<double>(canvas.height()) / img.height()) * zoom;
        const int sw = std::max(canvas.width(), static_cast<int>(std::lround(img.width() * scale)));
        const int sh = std::max(canvas.height(), static_cast<int>(std::lround(img.height() * scale)));
        const QImage scaled = img.scaled(sw, sh, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (scaled.isNull()) {
            if (error)
                *error = QStringLiteral("Print image scaling failed");
            return QImage();
        }
        const int extraX = std::max(0, sw - canvas.width());
        const int extraY = std::max(0, sh - canvas.height());
        const double ox = clampDouble(opt.cropOffset.x(), -1.0, 1.0);
        const double oy = clampDouble(opt.cropOffset.y(), -1.0, 1.0);
        const int sx = clampInt(static_cast<int>(std::lround(extraX * (0.5 + ox * 0.5))), 0, extraX);
        const int sy = clampInt(static_cast<int>(std::lround(extraY * (0.5 + oy * 0.5))), 0, extraY);
        canvas = scaled.copy(sx, sy, canvas.width(), canvas.height());
    }
    if (opt.softProof)
        canvas = applySoftProof(canvas);
    return canvas;
}

// ---------------------------------------------------------------------------
// One-sheet calibration targets
// ---------------------------------------------------------------------------

QStringList targetTileCodes(TargetType type)
{
    if (type == TargetType::NeutralReference)
        return {};
    const int rows = targetGridRows(type);
    QStringList out;
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < 3; ++c)
            out << QStringLiteral("%1%2").arg(QChar(QLatin1Char('A').unicode() + c)).arg(r + 1);
    }
    return out;
}

int targetGridColumns(TargetType type)
{
    Q_UNUSED(type);
    return 3;
}

int targetGridRows(TargetType type)
{
    return type == TargetType::PhotoSweep4x3 ? 4 : 3;
}

QString targetTileCode(int col, int row)
{
    const QChar letter(static_cast<ushort>(QLatin1Char('A').unicode() + std::clamp(col, 0, 2)));
    return QStringLiteral("%1%2").arg(letter).arg(row + 1);
}

QString sweepAxisDisplayName(SweepAxis axis)
{
    switch (axis) {
    case SweepAxis::DensityGamma_Warmth: return QStringLiteral("Density/Gamma ↔ Warmth (Blue–Yellow)");
    case SweepAxis::DensityGamma_Tint: return QStringLiteral("Density/Gamma ↔ Tint (Green–Magenta)");
    case SweepAxis::RedCyan_BlueYellow: return QStringLiteral("Red–Cyan ↔ Blue–Yellow");
    case SweepAxis::Contrast_Saturation: return QStringLiteral("Contrast ↔ Saturation");
    }
    return {};
}

PrintProfile sweepTileProfile(const PrintProfile& baseIn, SweepAxis axis, SweepStep step,
                              int col, int row, int gridCols, int gridRows)
{
    PrintProfile p = baseIn;
    const double fx = (gridCols <= 1) ? 0.0 : (col - (gridCols - 1) / 2.0);
    const double fy = (gridRows <= 1) ? 0.0 : (row - (gridRows - 1) / 2.0);
    const double mult = step == SweepStep::Coarse ? 2.0 : 1.0;
    auto applyGamma = [&](double steps) {
        p.gamma = clampDouble(p.gamma * std::pow(2.0, steps), 0.60, 1.60);
    };
    switch (axis) {
    case SweepAxis::DensityGamma_Warmth: {
        applyGamma(fx * 0.07 * mult);
        // Positive W = warmer (less blue, slightly more red).
        const int w = static_cast<int>(std::lround(fy * 4.0 * mult));
        p.globalB = clampInt(p.globalB - w, -30, 30);
        p.globalR = clampInt(p.globalR + static_cast<int>(std::lround(w * 0.5)), -30, 30);
        break;
    }
    case SweepAxis::DensityGamma_Tint: {
        applyGamma(fx * 0.07 * mult);
        // Positive T = magenta (less green).
        const int t = static_cast<int>(std::lround(fy * 4.0 * mult));
        p.globalG = clampInt(p.globalG - t, -30, 30);
        break;
    }
    case SweepAxis::RedCyan_BlueYellow: {
        p.globalR = clampInt(p.globalR + static_cast<int>(std::lround(fx * 4.0 * mult)), -30, 30);
        p.globalB = clampInt(p.globalB + static_cast<int>(std::lround(fy * 4.0 * mult)), -30, 30);
        break;
    }
    case SweepAxis::Contrast_Saturation: {
        p.contrast = clampInt(p.contrast + static_cast<int>(std::lround(fx * 6.0 * mult)), -50, 50);
        p.saturation = clampInt(p.saturation + static_cast<int>(std::lround(fy * 6.0 * mult)), -50, 50);
        break;
    }
    }
    return p;
}

QString sweepTileLabel(const PrintProfile& base, SweepAxis axis, SweepStep step,
                       int col, int row, int gridCols, int gridRows)
{
    const PrintProfile p = sweepTileProfile(base, axis, step, col, row, gridCols, gridRows);
    const double fx = (gridCols <= 1) ? 0.0 : (col - (gridCols - 1) / 2.0);
    const double fy = (gridRows <= 1) ? 0.0 : (row - (gridRows - 1) / 2.0);
    const double mult = step == SweepStep::Coarse ? 2.0 : 1.0;
    QStringList bits;
    switch (axis) {
    case SweepAxis::DensityGamma_Warmth: {
        bits << QStringLiteral("G:%1").arg(p.gamma, 0, 'f', 2);
        const int w = static_cast<int>(std::lround(fy * 4.0 * mult));
        bits << QStringLiteral("W:%1%2").arg(w >= 0 ? QStringLiteral("+") : QString()).arg(w);
        break;
    }
    case SweepAxis::DensityGamma_Tint: {
        bits << QStringLiteral("G:%1").arg(p.gamma, 0, 'f', 2);
        const int t = static_cast<int>(std::lround(fy * 4.0 * mult));
        bits << QStringLiteral("T:%1%2").arg(t >= 0 ? QStringLiteral("+") : QString()).arg(t);
        break;
    }
    case SweepAxis::RedCyan_BlueYellow: {
        const int r = static_cast<int>(std::lround(fx * 4.0 * mult));
        const int b = static_cast<int>(std::lround(fy * 4.0 * mult));
        bits << QStringLiteral("R:%1%2").arg(r >= 0 ? QStringLiteral("+") : QString()).arg(r);
        bits << QStringLiteral("B:%1%2").arg(b >= 0 ? QStringLiteral("+") : QString()).arg(b);
        break;
    }
    case SweepAxis::Contrast_Saturation: {
        const int c = static_cast<int>(std::lround(fx * 6.0 * mult));
        const int s = static_cast<int>(std::lround(fy * 6.0 * mult));
        bits << QStringLiteral("C:%1%2").arg(c >= 0 ? QStringLiteral("+") : QString()).arg(c);
        bits << QStringLiteral("S:%1%2").arg(s >= 0 ? QStringLiteral("+") : QString()).arg(s);
        break;
    }
    }
    return bits.join(QStringLiteral("  "));
}

namespace {

// Dark studio card with crisp monospace labels, shared by all targets.
void paintTargetFrame(QPainter& p, const QSize& size, const QString& title, const QString& subtitle)
{
    p.fillRect(QRect(QPoint(0, 0), size), QColor(0x10, 0x10, 0x10));
    p.setPen(QPen(QColor(0x36, 0x36, 0x36), 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRect(14, 14, size.width() - 29, size.height() - 29));
    p.setPen(QColor(0xF0, 0xF0, 0xF0));
    p.setFont(targetFont(22, true));
    p.drawText(QRect(32, 22, size.width() - 64, 34), Qt::AlignLeft | Qt::AlignVCenter, title);
    if (!subtitle.isEmpty()) {
        p.setPen(QColor(0xB8, 0xB8, 0xB8));
        p.setFont(targetFont(13));
        p.drawText(QRect(32, 22, size.width() - 64, 34), Qt::AlignRight | Qt::AlignVCenter, subtitle);
    }
}

void paintTargetFooter(QPainter& p, const QRect& r, const TargetOptions& opt)
{
    p.fillRect(r, QColor(0x08, 0x08, 0x08));
    p.fillRect(r.x(), r.y(), r.width(), 1, QColor(0x38, 0x38, 0x38));
    p.setFont(targetFont(12));
    p.setPen(QColor(0xC8, 0xC8, 0xC8));
    const QString line1 = QStringLiteral("PROFILE: %1   %2   %3   %4")
                              .arg(opt.profileName.isEmpty() ? QStringLiteral("Uncalibrated") : opt.profileName,
                                   opt.dateText, opt.backendLabel,
                                   opt.verifyProfile ? QStringLiteral("VERIFY (profile applied once)")
                                                     : QStringLiteral("BYPASS (raw target)"));
    const QString line2 = opt.profileSummaryText.isEmpty()
        ? QStringLiteral("Cutting Floor one-sheet calibration · 300 dpi")
        : opt.profileSummaryText;
    p.drawText(QRect(r.x() + 16, r.y() + 4, r.width() - 32, 16), Qt::AlignLeft | Qt::AlignVCenter, line1);
    p.setPen(QColor(0x9E, 0x9E, 0x9E));
    p.setFont(targetFont(10));
    p.drawText(QRect(r.x() + 16, r.y() + 20, r.width() - 32, 14), Qt::AlignLeft | Qt::AlignVCenter, line2);
}

QImage fallbackTargetPhoto(int w, int h)
{
    QImage img(w, h, QImage::Format_RGB888);
    QPainter p(&img);
    p.fillRect(img.rect(), QColor(0x80, 0x80, 0x80));
    const QRectF tl(0, 0, w / 2.0, h / 2.0);
    const QRectF tr(w / 2.0, 0, w / 2.0, h / 2.0);
    const QRectF bl(0, h / 2.0, w / 2.0, h / 2.0);
    const QRectF br(w / 2.0, h / 2.0, w / 2.0, h / 2.0);
    p.fillRect(tl, QColor(190, 120, 90));
    p.fillRect(tr, QColor(70, 140, 90));
    p.fillRect(bl, QColor(70, 100, 170));
    p.fillRect(br, QColor(210, 190, 120));
    p.setPen(QColor(245, 245, 245));
    p.setFont(targetFont(std::max(12, h / 10), true));
    p.drawText(img.rect(), Qt::AlignCenter, QStringLiteral("CUTTING FLOOR"));
    return img;
}

QImage renderPhotoSweep(const TargetOptions& opt, const QSize& size)
{
    const int cols = 3;
    const int rows = targetGridRows(opt.type);
    QImage canvas(size, QImage::Format_RGB888);
    {
        QPainter p(&canvas);
        paintTargetFrame(p, size,
                         opt.type == TargetType::PhotoSweep4x3 ? QStringLiteral("PHOTO SWEEP  4×3")
                                                               : QStringLiteral("PHOTO SWEEP  3×3"),
                         QStringLiteral("%1  ·  %2  ·  %3")
                             .arg(sweepAxisDisplayName(opt.axis),
                                  opt.step == SweepStep::Coarse ? QStringLiteral("COARSE") : QStringLiteral("FINE"),
                                  opt.verifyProfile ? QStringLiteral("VERIFY") : QStringLiteral("BYPASS")));
    }
    const QRect content(28, 72, size.width() - 56, size.height() - 72 - 58);
    const int gap = 14;
    const int cellW = (content.width() - (cols - 1) * gap) / cols;
    const int cellH = (content.height() - (rows - 1) * gap) / rows;
    const int labelH = 34;
    const int imgH = std::max(20, cellH - labelH);

    QImage photo = opt.sourcePhoto.isNull() ? fallbackTargetPhoto(1200, 800) : ensureRgb888(opt.sourcePhoto);
    if (photo.isNull())
        photo = fallbackTargetPhoto(1200, 800);
    // Downscale once before the per-tile profile sweep (keeps 12 tiles fast).
    const int tileLong = std::max(cellW, imgH);
    if (std::max(photo.width(), photo.height()) > tileLong * 2) {
        const double s = (tileLong * 2.0) / std::max(photo.width(), photo.height());
        photo = photo.scaled(std::max(1, static_cast<int>(std::lround(photo.width() * s))),
                             std::max(1, static_cast<int>(std::lround(photo.height() * s))),
                             Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    QPainter p(&canvas);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int x = content.x() + c * (cellW + gap);
            const int y = content.y() + r * (cellH + gap);
            const QRect tileRect(x, y, cellW, imgH);
            p.fillRect(tileRect, QColor(0x05, 0x05, 0x05));
            PrintProfile tileProfile = opt.verifyProfile
                ? opt.baseProfile
                : sweepTileProfile(opt.baseProfile, opt.axis, opt.step, c, r, cols, rows);
            QString perr;
            // Each candidate profile is applied exactly once to this tile;
            // the sheet itself is never calibrated again (no double correction).
            QImage tileImg = applyProfile(photo, tileProfile, &perr);
            if (tileImg.isNull())
                tileImg = photo;
            const QSize fit = tileImg.size().scaled(tileRect.size(), Qt::KeepAspectRatio);
            const QRect dst(tileRect.x() + (tileRect.width() - fit.width()) / 2,
                            tileRect.y() + (tileRect.height() - fit.height()) / 2,
                            fit.width(), fit.height());
            p.drawImage(dst, tileImg);
            p.setPen(QPen(QColor(0x3A, 0x3A, 0x3A), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawRect(tileRect.adjusted(0, 0, -1, -1));
            const QString code = targetTileCode(c, r);
            const QString label = sweepTileLabel(opt.baseProfile, opt.axis, opt.step, c, r, cols, rows);
            p.setFont(targetFont(17, true));
            p.setPen(QColor(0xF4, 0xF4, 0xF4));
            p.drawText(QRect(x + 2, y + imgH + 2, 34, labelH - 4), Qt::AlignLeft | Qt::AlignVCenter, code);
            p.setFont(targetFont(13));
            p.setPen(QColor(0xD0, 0xD0, 0xD0));
            p.drawText(QRect(x + 38, y + imgH + 2, cellW - 40, labelH - 4),
                       Qt::AlignLeft | Qt::AlignVCenter, label);
        }
    }
    paintTargetFooter(p, QRect(0, size.height() - 48, size.width(), 48), opt);
    return canvas;
}

QImage renderNeutralReference(const TargetOptions& opt, const QSize& size)
{
    QImage canvas(size, QImage::Format_RGB888);
    canvas.fill(QColor(0x10, 0x10, 0x10));
    QPainter p(&canvas);
    paintTargetFrame(p, size, QStringLiteral("NEUTRAL & COLOUR REFERENCE"),
                     QStringLiteral("%1  ·  %2  ·  %3")
                         .arg(opt.profileName.isEmpty() ? QStringLiteral("Uncalibrated") : opt.profileName,
                              opt.backendLabel,
                              opt.verifyProfile ? QStringLiteral("VERIFY (profile applied once)")
                                                : QStringLiteral("BYPASS (raw reference)")));

    const int W = size.width();
    const int H = size.height();
    const int margin = 36;
    const int usable = W - 2 * margin;

    // 16-step neutral grey wedge, 0..100% with printed numbers below.
    const int rampTop = 78;
    const int rampH = 150;
    const int steps = 16;
    const int gap = 3;
    const int pw = (usable - (steps - 1) * gap) / steps;
    p.setFont(targetFont(11));
    for (int i = 0; i < steps; ++i) {
        const int v = static_cast<int>(std::lround(i * 255.0 / (steps - 1)));
        const int x = margin + i * (pw + gap);
        p.fillRect(QRect(x, rampTop, pw, rampH), QColor(v, v, v));
        p.setPen(QColor(0x70, 0x70, 0x70));
        p.drawRect(QRect(x, rampTop, pw, rampH).adjusted(0, 0, -1, -1));
        p.setPen(QColor(0xE8, 0xE8, 0xE8));
        p.drawText(QRect(x, rampTop + rampH + 4, pw, 16), Qt::AlignCenter,
                   QStringLiteral("%1%").arg(static_cast<int>(std::lround(i * 100.0 / (steps - 1)))));
    }

    // Skin tones row.
    const int skinTop = 278;
    const int skinH = 122;
    const QList<QColor> skins = skinTones();
    const int skinGap = 8;
    const int skinW = (usable - (skins.size() - 1) * skinGap) / skins.size();
    for (int i = 0; i < skins.size(); ++i) {
        const int x = margin + i * (skinW + skinGap);
        p.fillRect(QRect(x, skinTop, skinW, skinH), skins.at(i));
        p.setPen(QColor(0x70, 0x70, 0x70));
        p.drawRect(QRect(x, skinTop, skinW, skinH).adjusted(0, 0, -1, -1));
        p.setPen(QColor(0xD0, 0xD0, 0xD0));
        p.setFont(targetFont(10));
        p.drawText(QRect(x, skinTop + skinH + 4, skinW, 14), Qt::AlignCenter,
                   QStringLiteral("SKIN %1").arg(i + 1));
    }

    // RGBCMY hue patches in three saturation rows (100 / 60 / 30%).
    const int hueTop = 440;
    const QList<QColor> hues = hueSamples();
    const QStringList hueNames = {QStringLiteral("R"), QStringLiteral("G"), QStringLiteral("B"),
                                  QStringLiteral("C"), QStringLiteral("M"), QStringLiteral("Y")};
    const double satLevels[3] = {1.0, 0.6, 0.3};
    const int hueGap = 8;
    const int hueW = (usable - (hues.size() - 1) * hueGap) / hues.size();
    const int hueH = 68;
    for (int s = 0; s < 3; ++s) {
        for (int i = 0; i < hues.size(); ++i) {
            const QColor base = hues.at(i);
            QColor c(0, 0, 0);
            c.setRed(static_cast<int>(std::lround(128 + (base.red() - 128) * satLevels[s])));
            c.setGreen(static_cast<int>(std::lround(128 + (base.green() - 128) * satLevels[s])));
            c.setBlue(static_cast<int>(std::lround(128 + (base.blue() - 128) * satLevels[s])));
            const int x = margin + i * (hueW + hueGap);
            const int y = hueTop + s * (hueH + 22);
            p.fillRect(QRect(x, y, hueW, hueH), c);
            p.setPen(QColor(0x70, 0x70, 0x70));
            p.drawRect(QRect(x, y, hueW, hueH).adjusted(0, 0, -1, -1));
            p.setPen(QColor(0xD8, 0xD8, 0xD8));
            p.setFont(targetFont(11));
            p.drawText(QRect(x, y + hueH + 2, hueW, 16), Qt::AlignCenter,
                       QStringLiteral("%1 %2%").arg(hueNames.at(i)).arg(static_cast<int>(satLevels[s] * 100)));
        }
    }

    // Sharpness / text block and small neutral B&W gradient block.
    const int lowerTop = 730;
    const int lowerH = 250;
    const QRect textRect(margin, lowerTop, usable / 2 - 12, lowerH);
    p.fillRect(textRect, QColor(0xE8, 0xE8, 0xE8));
    p.setPen(QColor(0x10, 0x10, 0x10));
    p.setFont(targetFont(15, true));
    p.drawText(QRect(textRect.x() + 14, textRect.y() + 10, textRect.width() - 28, 22),
               Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("SHARPNESS · TEXT · RESOLUTION"));
    p.setFont(targetFont(12));
    QStringList lines;
    lines << QStringLiteral("The quick brown fox jumps over the lazy dog 0123456789")
          << QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ  abcdefghijklmnopqrstuvwxyz")
          << QStringLiteral("SELPHY CP-200 / CP740 · 300 dpi · Cutting Floor 2.0")
          << QStringLiteral("Fine detail · skin · neutral grey · shadow separation")
          << QStringLiteral("Плівка · контраст · тіні · світла · барви · калібрування");
    for (int i = 0; i < lines.size(); ++i) {
        p.drawText(QRect(textRect.x() + 14, textRect.y() + 42 + i * 26, textRect.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter, lines.at(i));
    }
    // Fine checker / line pattern for sharpness.
    const int patX = textRect.x() + 14;
    const int patY = textRect.bottom() - 54;
    for (int i = 0; i < 36; ++i) {
        const int x = patX + i * 12;
        p.fillRect(QRect(x, patY, 6, 8), QColor(0x10, 0x10, 0x10));
        p.fillRect(QRect(x + 6, patY, 6, 8), QColor(0xF0, 0xF0, 0xF0));
        p.fillRect(QRect(x, patY + 8, 6, 8), QColor(0xF0, 0xF0, 0xF0));
        p.fillRect(QRect(x + 6, patY + 8, 6, 8), QColor(0x10, 0x10, 0x10));
    }
    for (int i = 0; i < 24; ++i) {
        const int x = patX + 452 + i * 4;
        const int v = (i & 1) ? 0x10 : 0xE8;
        p.fillRect(QRect(x, patY, 2, 16), QColor(v, v, v));
    }

    // Neutral B&W / grayscale gradient block (smooth filmic S-curve).
    const QRect bwRect(margin + usable / 2 + 12, lowerTop, usable / 2 - 12, lowerH);
    p.fillRect(bwRect, QColor(0x18, 0x18, 0x18));
    p.setPen(QPen(QColor(0x38, 0x38, 0x38), 1.0));
    p.drawRect(bwRect.adjusted(0, 0, -1, -1));
    p.setPen(QColor(0xE0, 0xE0, 0xE0));
    p.setFont(targetFont(12, true));
    p.drawText(QRect(bwRect.x() + 12, bwRect.y() + 8, bwRect.width() - 24, 18),
               Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("B&W / GRAYSCALE · GRADIENT"));
    const QRect gradRect(bwRect.x() + 12, bwRect.y() + 36, bwRect.width() - 24, 134);
    for (int x = 0; x < gradRect.width(); ++x) {
        const double t = static_cast<double>(x) / std::max(1, gradRect.width() - 1);
        // Smooth filmic S-curve.
        double s = 1.0 / (1.0 + std::exp(-6.0 * (t - 0.5)));
        s = clampDouble((s - 0.05) / 0.9, 0.0, 1.0);
        const int v = static_cast<int>(std::lround(s * 255.0));
        p.fillRect(QRect(gradRect.x() + x, gradRect.y(), 1, gradRect.height()),
                   QColor(v, v, v));
    }
    p.setPen(QColor(0xB8, 0xB8, 0xB8));
    p.setFont(targetFont(10));
    p.drawText(QRect(gradRect.x(), gradRect.bottom() + 4, gradRect.width(), 16),
               Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("0% ───────── midpoint ───────── 100%"));
    p.drawText(QRect(gradRect.x(), gradRect.bottom() + 22, gradRect.width(), 16),
               Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("Check neutral shadows / highlights cast"));

    paintTargetFooter(p, QRect(0, H - 52, W, 52), opt);
    if (opt.verifyProfile && !opt.baseProfile.isNeutral()) {
        QString err;
        const QImage verified = applyProfile(canvas, opt.baseProfile, &err);
        if (!verified.isNull())
            return verified;
    }
    return canvas;
}

QImage renderGrayCastMatrix(const TargetOptions& opt, const QSize& size)
{
    const int cols = 3;
    const int rows = 3;
    QImage canvas(size, QImage::Format_RGB888);
    {
        QPainter p(&canvas);
        paintTargetFrame(p, size, QStringLiteral("GRAY CAST MATRIX  3×3"),
                         QStringLiteral("Neutral gray / B&W cast sweep  ·  %1")
                             .arg(opt.verifyProfile ? QStringLiteral("VERIFY (profile once)")
                                                    : QStringLiteral("BYPASS (candidate tiles once)")));
    }
    const QRect content(30, 74, size.width() - 60, size.height() - 74 - 60);
    const int gap = 16;
    const int cellW = (content.width() - (cols - 1) * gap) / cols;
    const int cellH = (content.height() - (rows - 1) * gap) / rows;
    const int labelH = 34;
    const int patchH = std::max(20, cellH - labelH);
    const int squareSize = std::max(20, std::min(cellW, patchH));

    // Base neutral grey / B&W gradient source; each tile applies candidate
    // color balance once (no whole-sheet calibration on top).
    auto makeGraySource = [&](int w, int h) {
        QImage img(w, h, QImage::Format_RGB888);
        for (int y = 0; y < h; ++y) {
            unsigned char* row = img.scanLine(y);
            for (int x = 0; x < w; ++x) {
                const double t = static_cast<double>(y) / std::max(1, h - 1);
                const int top = static_cast<int>(std::lround(205 - 125 * t)); // ~80% -> 31%
                const int band = (x % 220 < 73) ? static_cast<int>(std::lround((x % 220) / 72.0 * 255.0))
                                                : top;
                const int v = std::clamp((band + top) / 2, 0, 255);
                row[x * 3] = static_cast<unsigned char>(v);
                row[x * 3 + 1] = static_cast<unsigned char>(v);
                row[x * 3 + 2] = static_cast<unsigned char>(v);
            }
        }
        return img;
    };
    const QImage graySrc = makeGraySource(360, 360);

    QPainter p(&canvas);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int x = content.x() + c * (cellW + gap);
            const int y = content.y() + r * (cellH + gap);
            const int sqX = x + (cellW - squareSize) / 2;
            const QRect patchRect(sqX, y, squareSize, squareSize);
            PrintProfile cand = opt.verifyProfile
                ? opt.baseProfile
                : grayCastTileProfile(opt.baseProfile, opt.step, c, r);
            QString perr;
            QImage rendered = applyProfile(graySrc, cand, &perr);
            if (rendered.isNull())
                rendered = graySrc;
            p.drawImage(patchRect, rendered.scaled(patchRect.size(), Qt::IgnoreAspectRatio,
                                                   Qt::SmoothTransformation));
            p.setPen(QPen(QColor(0x3A, 0x3A, 0x3A), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawRect(patchRect.adjusted(0, 0, -1, -1));
            const QString code = targetTileCode(c, r);
            p.setFont(targetFont(18, true));
            p.setPen(QColor(0xF4, 0xF4, 0xF4));
            p.drawText(QRect(x + 2, y + patchH + 2, 34, labelH - 4),
                       Qt::AlignLeft | Qt::AlignVCenter, code);
            p.setFont(targetFont(12));
            p.setPen(QColor(0xD0, 0xD0, 0xD0));
            QString label;
            if (opt.verifyProfile)
                label = QStringLiteral("VERIFY  RGB:%1/%2/%3").arg(cand.globalR).arg(cand.globalG).arg(cand.globalB);
            else
                label = grayCastTileLabel(opt.baseProfile, opt.step, c, r);
            p.drawText(QRect(x + 38, y + patchH + 2, cellW - 40, labelH - 4),
                       Qt::AlignLeft | Qt::AlignVCenter, label);
        }
    }
    paintTargetFooter(p, QRect(0, size.height() - 48, size.width(), 48), opt);
    return canvas;
}

} // namespace

PrintProfile grayCastTileProfile(const PrintProfile& baseIn, SweepStep step, int col, int row)
{
    PrintProfile cand = baseIn;
    const double mult = step == SweepStep::Coarse ? 2.0 : 1.0;
    const double fx = col - 1.0;
    const double fy = row - 1.0;
    const int wDelta = static_cast<int>(std::lround(fx * 4.0 * mult)); // + warmer
    const int tDelta = static_cast<int>(std::lround(fy * 4.0 * mult)); // + magenta
    cand.globalB = clampInt(cand.globalB - wDelta, -30, 30);
    cand.globalR = clampInt(cand.globalR + static_cast<int>(std::lround(wDelta * 0.5)), -30, 30);
    cand.globalG = clampInt(cand.globalG - tDelta, -30, 30);
    return cand;
}

QString grayCastTileLabel(const PrintProfile& base, SweepStep step, int col, int row)
{
    const double mult = step == SweepStep::Coarse ? 2.0 : 1.0;
    const int wDelta = static_cast<int>(std::lround((col - 1.0) * 4.0 * mult));
    const int tDelta = static_cast<int>(std::lround((row - 1.0) * 4.0 * mult));
    const PrintProfile cand = grayCastTileProfile(base, step, col, row);
    return QStringLiteral("W:%1%2  T:%3%4  RGB:%5/%6/%7")
        .arg(wDelta >= 0 ? QStringLiteral("+") : QString()).arg(wDelta)
        .arg(tDelta >= 0 ? QStringLiteral("+") : QString()).arg(tDelta)
        .arg(cand.globalR).arg(cand.globalG).arg(cand.globalB);
}

TargetResult generateCalibrationTarget(const TargetOptions& opt)
{
    TargetResult res;
    const QSize size = printCanvasSize(opt.media);
    if (size.isEmpty()) {
        res.error = QStringLiteral("Invalid print canvas");
        return res;
    }
    switch (opt.type) {
    case TargetType::PhotoSweep3x3:
    case TargetType::PhotoSweep4x3:
        res.image = renderPhotoSweep(opt, size);
        res.tileCodes = targetTileCodes(opt.type);
        break;
    case TargetType::NeutralReference:
        res.image = renderNeutralReference(opt, size);
        break;
    case TargetType::GrayCastMatrix:
        res.image = renderGrayCastMatrix(opt, size);
        res.tileCodes = targetTileCodes(opt.type);
        break;
    }
    if (res.image.isNull())
        res.error = QStringLiteral("Failed to generate calibration target");
    return res;
}

} // namespace cf
