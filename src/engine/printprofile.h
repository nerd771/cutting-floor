// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDateTime>
#include <QImage>
#include <QJsonObject>
#include <QList>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QStringList>

namespace cf {

// ---------------------------------------------------------------------------
// PrintProfile: per-printer/backend/media calibration profile.
// Stored as JSON in ~/.config/cutting-floor/print_profiles.json. ICC files
// attached to a profile are copied to ~/.config/cutting-floor/print_profiles/
// and embedded as base64 during Export/Import so one file migrates a laptop.
// ---------------------------------------------------------------------------
struct PrintProfile {
    QString name;
    QString printerModel;   // "Canon SELPHY CP-200", "Canon SELPHY CP740", ...
    QString backend;        // "direct", "cups", "dryrun"
    QString mediaName;      // e.g. "KP-108IN"
    QString printerSerial;  // optional
    QString note;           // optional batch/ribbon note

    // Tone (sublimation response adjustment).
    int density = 0;          // -50..+50 exposure/density
    double gamma = 1.0;       // 0.60..1.60
    int blackLift = 0;        // 0..25 (avoid crushed black ink on paper)
    int highlightRolloff = 0; // 0..40 (soft shoulder)
    int contrast = 0;         // -50..+50
    int saturation = 0;       // -50..+50

    // Gray balance axes: positive = Red / Green / Blue, negative = Cyan /
    // Magenta / Yellow respectively. Global plus shadow/highlight zones.
    int globalR = 0;          // -30..+30
    int globalG = 0;
    int globalB = 0;
    int shadowR = 0;
    int shadowG = 0;
    int shadowB = 0;
    int highlightR = 0;
    int highlightG = 0;
    int highlightB = 0;

    // Optional ICC transform through lcms2 (applied before parametric tweaks).
    QString iccPath;          // empty = parametric pipeline only
    int renderingIntent = 1;  // 0 perceptual, 1 relative colorimetric
    bool blackPointCompensation = true;

    bool operator==(const PrintProfile& o) const;
    bool operator!=(const PrintProfile& o) const { return !(*this == o); }

    bool isNeutral() const; // all defaults and no ICC
    void resetTone();       // reset tone/balance/ICC, keep identity/keys
    QJsonObject toJson() const;
    static bool fromJson(const QJsonObject& obj, PrintProfile& out);

    QString key() const; // printerModel|backend|mediaName
    static QString backendDisplayName(const QString& backendKey);
    static QString normalizeBackendKey(const QString& backend);
};

QString profileSummary(const PrintProfile& p);

class PrintProfileStore {
public:
    explicit PrintProfileStore(const QString& filePath = QString());

    static QString defaultFilePath();      // ~/.config/cutting-floor/print_profiles.json
    static QString defaultProfilesDir();   // ~/.config/cutting-floor/print_profiles

    QString filePath() const;
    QString profilesDir() const;

    bool load();
    bool save(QString* error = nullptr) const;

    const QList<PrintProfile>& profiles() const { return m_profiles; }
    QList<PrintProfile>& profiles() { return m_profiles; }

    int indexOfName(const QString& name) const;
    // Auto-select: model+backend+media (and serial preference when given).
    const PrintProfile* findFor(const QString& printerModel, const QString& backend,
                                const QString& mediaName, const QString& serial = QString()) const;
    bool upsert(const PrintProfile& profile, QString* error = nullptr);
    bool remove(int index, QString* error = nullptr);
    bool duplicate(int index, const QString& newName = QString());
    bool rename(int index, const QString& newName);
    bool reset(int index);
    bool exportProfile(int index, const QString& path, QString* error = nullptr) const;
    bool importProfile(const QString& path, PrintProfile* imported = nullptr, QString* error = nullptr);

    // Copies a local ICC into profilesDir and returns its stored absolute path.
    QString adoptIcc(const QString& sourcePath, const QString& profileName);

private:
    QString m_filePath;
    QString m_profilesDir;
    QList<PrintProfile> m_profiles;
};

// ---------------------------------------------------------------------------
// Print media / layout / calibration pipeline
// ---------------------------------------------------------------------------
enum class PrintMedia { PostcardP, LP };

QSize printCanvasSize(PrintMedia media); // P: 1872x1248, L: 1536x1104
QString printMediaDisplayName(PrintMedia media);

enum class PrintLayout { BorderlessFill, FitWithBorder };

struct PrintComposeOptions {
    PrintMedia media = PrintMedia::PostcardP;
    PrintLayout layout = PrintLayout::BorderlessFill;
    QPointF cropOffset{0.0, 0.0}; // -1..+1 normalized slack for Borderless Fill
    double cropZoom = 1.0;        // >=1.0 Borderless Fill zoom-in (touch pinch)
    bool autoRotate = true;
    bool applyCalibration = true;
    bool softProof = false;       // preview only; never sent to printer
    QSize outputSize;             // empty = printCanvasSize(media); preview can use smaller
    PrintProfile profile;
};

// Optional ICC (lcms2) -> parametric 1D LUT + 3-zone gray balance row kernel.
// Returns empty image with error on unreadable/invalid ICC.
QImage applyProfile(const QImage& src, const PrintProfile& profile, QString* error = nullptr);
// Approximate paper simulation (white point / black lift); preview only.
QImage applySoftProof(const QImage& src);
// Full photo -> calibrated sRGB -> layout -> canvas. Includes crop/rotate edits
// already baked into editedFull. Soft proof only applied when requested.
QImage composePrintCanvas(const QImage& editedFull, const PrintComposeOptions& options,
                          QString* error = nullptr);

// ---------------------------------------------------------------------------
// One-sheet calibration targets (default 1872x1248 at 300 dpi)
// ---------------------------------------------------------------------------
enum class TargetType {
    PhotoSweep3x3,
    PhotoSweep4x3,
    NeutralReference,
    GrayCastMatrix
};

enum class SweepAxis {
    DensityGamma_Warmth,   // X: gamma, Y: warmth (blue-yellow)
    DensityGamma_Tint,     // X: gamma, Y: green-magenta tint
    RedCyan_BlueYellow,    // X: Red-Cyan, Y: Blue-Yellow
    Contrast_Saturation    // X: contrast, Y: saturation
};

enum class SweepStep { Coarse, Fine };

struct TargetOptions {
    TargetType type = TargetType::PhotoSweep3x3;
    SweepAxis axis = SweepAxis::DensityGamma_Warmth;
    SweepStep step = SweepStep::Fine;
    bool verifyProfile = false; // apply active profile once as verification card
    PrintProfile baseProfile;
    QImage sourcePhoto;         // Cutting Floor edited sRGB photo (optional fallback)
    QString profileName;
    QString profileSummaryText;
    QString dateText;
    QString backendLabel;
    PrintMedia media = PrintMedia::PostcardP;
};

struct TargetResult {
    QImage image;
    QStringList tileCodes; // A1..C3 (3x3), A1..C4 (Photo Sweep 4x3), empty for reference
    QString error;
};

QStringList targetTileCodes(TargetType type);
int targetGridRows(TargetType type);   // 3 or 4
int targetGridColumns(TargetType type); // 3
QString targetTileCode(int col, int row); // A1..C4
QString sweepAxisDisplayName(SweepAxis axis);
PrintProfile sweepTileProfile(const PrintProfile& base, SweepAxis axis, SweepStep step,
                              int col, int row, int gridCols, int gridRows);
QString sweepTileLabel(const PrintProfile& base, SweepAxis axis, SweepStep step,
                       int col, int row, int gridCols, int gridRows);
PrintProfile grayCastTileProfile(const PrintProfile& base, SweepStep step, int col, int row);
QString grayCastTileLabel(const PrintProfile& base, SweepStep step, int col, int row);
TargetResult generateCalibrationTarget(const TargetOptions& options);

} // namespace cf
