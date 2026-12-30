// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/printdialog.h"

#include "engine/imageio.h"
#include "engine/printprofile.h"
#include "engine/selphybackend.h"
#include "ui/touchutils.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLineF>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QTouchEvent>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <functional>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

QString modelName(const cf::Selphy::Model m)
{
    return cf::Selphy::modelDisplayName(m);
}

class NoWheelSlider : public QSlider {
public:
    explicit NoWheelSlider(Qt::Orientation o, QWidget* parent = nullptr) : QSlider(o, parent) {}
protected:
    void wheelEvent(QWheelEvent* e) override { e->ignore(); }
};
class NoWheelComboBox : public QComboBox {
public:
    explicit NoWheelComboBox(QWidget* parent = nullptr) : QComboBox(parent) {}
protected:
    void wheelEvent(QWheelEvent* e) override { e->ignore(); }
};
class NoWheelSpinBox : public QSpinBox {
public:
    explicit NoWheelSpinBox(QWidget* parent = nullptr) : QSpinBox(parent) {}
protected:
    void wheelEvent(QWheelEvent* e) override { e->ignore(); }
};

class PrintFaqPopup : public QLabel {
public:
    explicit PrintFaqPopup(QWidget* parent) : QLabel(parent, Qt::Popup | Qt::FramelessWindowHint)
    {
        setAttribute(Qt::WA_DeleteOnClose, true);
        setAttribute(Qt::WA_AcceptTouchEvents, true);
        setFocusPolicy(Qt::StrongFocus);
    }

protected:
    bool event(QEvent* e) override
    {
        if (e && (e->type() == QEvent::TouchBegin || e->type() == QEvent::TouchEnd)) {
            close();
            e->accept();
            return true;
        }
        return QLabel::event(e);
    }
    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Escape) {
            close();
            e->accept();
            return;
        }
        QLabel::keyPressEvent(e);
    }
    void mousePressEvent(QMouseEvent* e) override
    {
        close();
        e->accept();
    }
};

class PrintPreviewWidget : public QWidget {
public:
    explicit PrintPreviewWidget(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("printPreview"));
        setMinimumSize(420, 300);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setAttribute(Qt::WA_AcceptTouchEvents, true);
        setCursor(Qt::ArrowCursor);
    }

    void setImage(const QImage& image)
    {
        m_image = image;
        update();
    }

    void setInteractive(bool interactive)
    {
        m_interactive = interactive;
        setCursor(interactive ? Qt::OpenHandCursor : Qt::ArrowCursor);
        update();
    }

    void setCropOffset(const QPointF& offset)
    {
        m_cropOffset = offset;
        update();
    }

    std::function<void(const QPointF&)> onOffsetChanged;
    std::function<void(double)> onZoomChanged;

    void setCropZoom(double zoom)
    {
        m_cropZoom = std::clamp(zoom, 1.0, 3.0);
        update();
    }
    double cropZoom() const { return m_cropZoom; }

protected:
    QRect imageRect() const
    {
        if (m_image.isNull())
            return {};
        const QSize avail = size() - QSize(40, 40);
        const QSize scaled = m_image.size().scaled(avail.boundedTo(QSize(10000, 10000)), Qt::KeepAspectRatio);
        return QRect(QPoint((width() - scaled.width()) / 2, (height() - scaled.height()) / 2), scaled);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor(0x00, 0x00, 0x00));
        if (m_image.isNull()) {
            p.setPen(QColor(0x9A, 0x9A, 0x9A));
            p.drawText(rect(), Qt::AlignCenter, QStringLiteral("No preview"));
            return;
        }
        const QRect r = imageRect();
        if (r.isEmpty())
            return;
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.drawImage(r, m_image);
        p.setRenderHint(QPainter::Antialiasing, false);
        p.setPen(QPen(QColor(0x3A, 0x3A, 0x3A), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRect(r.adjusted(0, 0, -1, -1));

        if (m_interactive) {
            // Dim the borderless bleed/safe-area margin and draw a subtle
            // dashed safe frame so important details are not cropped away.
            const int inset = std::max(6, static_cast<int>(std::lround(std::min(r.width(), r.height()) * 0.035)));
            const QRect safe = r.adjusted(inset, inset, -inset, -inset);
            QPainterPath outside;
            outside.addRect(r);
            QPainterPath in;
            in.addRect(safe);
            outside = outside.subtracted(in);
            p.fillPath(outside, QColor(0, 0, 0, 78));
            p.setPen(QPen(QColor(0xE8, 0xE8, 0xE8, 190), 1.0, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawRect(safe.adjusted(0, 0, -1, -1));
            p.setPen(QColor(0xD0, 0xD0, 0xD0));
            p.drawText(QRect(r.x() + 8, r.bottom() - 22, r.width() - 16, 18),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       QStringLiteral("Drag to position · dashed = safe area · dimmed = bleed"));
        }
    }

    bool event(QEvent* e) override
    {
        const QEvent::Type type = e ? e->type() : QEvent::None;
        if (e && (type == QEvent::TouchBegin || type == QEvent::TouchUpdate
                  || type == QEvent::TouchEnd || type == QEvent::TouchCancel)) {
            auto* te = static_cast<QTouchEvent*>(e);
            const QList<QEventPoint> active = cf::touch::activePoints(te);
            if (cf::touch::inputDebugEnabled()) {
                const char* gs = m_touchPinching ? "pinchZoom"
                    : (m_touchDragging ? "drag" : "touch");
                cf::touch::logTouch("printPreview", te, gs);
            }
            handleTouch(te, active);
            e->accept();
            return true;
        }
        return QWidget::event(e);
    }

    void mousePressEvent(QMouseEvent* e) override
    {
        if (cf::touch::isSynthesizedMouse(e) && m_touchActive
            && (m_touchPoints >= 2 || m_touchPinching || m_touchDragging)) {
            e->accept();
            return;
        }
        if (!m_interactive || !e->buttons().testFlag(Qt::LeftButton)) {
            QWidget::mousePressEvent(e);
            return;
        }
        m_dragging = true;
        m_lastPos = e->position();
        setCursor(Qt::ClosedHandCursor);
        e->accept();
    }

    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (cf::touch::isSynthesizedMouse(e) && m_touchActive
            && (m_touchPoints >= 2 || m_touchPinching || m_touchDragging)) {
            e->accept();
            return;
        }
        if (!m_interactive || !m_dragging)
            return;
        const QPointF pos = e->position();
        const QPointF delta = pos - m_lastPos;
        m_lastPos = pos;
        const QRect r = imageRect();
        if (r.width() <= 0 || r.height() <= 0)
            return;
        // Dragging the photo right moves the crop window left.
        QPointF off = m_cropOffset;
        off.rx() = std::clamp(off.x() - (delta.x() / r.width()) * 2.2, -1.0, 1.0);
        off.ry() = std::clamp(off.y() - (delta.y() / r.height()) * 2.2, -1.0, 1.0);
        m_cropOffset = off;
        if (onOffsetChanged)
            onOffsetChanged(off);
        update();
        e->accept();
    }

    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (cf::touch::isSynthesizedMouse(e) && m_touchActive
            && (m_touchPoints >= 2 || m_touchPinching || m_touchDragging)) {
            e->accept();
            return;
        }
        if (!m_dragging) {
            QWidget::mouseReleaseEvent(e);
            return;
        }
        m_dragging = false;
        setCursor(m_interactive ? Qt::OpenHandCursor : Qt::ArrowCursor);
        e->accept();
    }

private:
    void applyOffsetDelta(const QPointF& delta)
    {
        const QRect r = imageRect();
        if (r.width() <= 0 || r.height() <= 0)
            return;
        QPointF off = m_cropOffset;
        off.rx() = std::clamp(off.x() - (delta.x() / r.width()) * 2.2, -1.0, 1.0);
        off.ry() = std::clamp(off.y() - (delta.y() / r.height()) * 2.2, -1.0, 1.0);
        m_cropOffset = off;
        if (onOffsetChanged)
            onOffsetChanged(off);
    }

    void handleTouch(QTouchEvent* te, const QList<QEventPoint>& active)
    {
        const QEvent::Type type = te->type();
        if (type == QEvent::TouchCancel) {
            m_touchActive = false;
            m_touchPoints = 0;
            m_touchPinching = false;
            m_touchDragging = false;
            m_cropOffset = m_touchStartOffset;
            m_cropZoom = m_touchStartZoom;
            if (onOffsetChanged)
                onOffsetChanged(m_cropOffset);
            if (onZoomChanged)
                onZoomChanged(m_cropZoom);
            setCursor(m_interactive ? Qt::OpenHandCursor : Qt::ArrowCursor);
            update();
            return;
        }
        if (type == QEvent::TouchBegin) {
            if (active.isEmpty())
                return;
            m_touchActive = true;
            m_touchPoints = int(active.size());
            m_touchPinching = false;
            m_touchDragging = false;
            m_touchStartOffset = m_cropOffset;
            m_touchStartZoom = m_cropZoom;
            if (active.size() >= 2) {
                m_touchPinching = true;
                m_pinchStartDist = std::max(1.0, QLineF(active.at(0).position(), active.at(1).position()).length());
                m_pinchStartZoom = m_cropZoom;
            } else {
                m_touchLastPos = active.first().position();
                m_touchDragging = m_interactive;
                if (m_touchDragging)
                    setCursor(Qt::ClosedHandCursor);
            }
            return;
        }
        if (!m_touchActive)
            return;
        m_touchPoints = int(active.size());
        if (type == QEvent::TouchUpdate) {
            if (active.size() >= 2) {
                if (!m_touchPinching) {
                    m_touchPinching = true;
                    m_touchDragging = false;
                    m_pinchStartDist = std::max(1.0, QLineF(active.at(0).position(), active.at(1).position()).length());
                    m_pinchStartZoom = m_cropZoom;
                }
                if (m_interactive) {
                    const double dist = std::max(1.0, QLineF(active.at(0).position(), active.at(1).position()).length());
                    const double nextZoom = std::clamp(m_pinchStartZoom * (dist / m_pinchStartDist), 1.0, 3.0);
                    if (std::abs(nextZoom - m_cropZoom) > 1e-4) {
                        m_cropZoom = nextZoom;
                        if (onZoomChanged)
                            onZoomChanged(nextZoom);
                        update();
                    }
                }
                return;
            }
            if (active.size() == 1) {
                const QPointF pos = active.first().position();
                if (m_touchPinching) {
                    // Softly rebase after one finger lifts: no jump.
                    m_touchPinching = false;
                    m_touchLastPos = pos;
                    return;
                }
                if (m_touchDragging) {
                    applyOffsetDelta(pos - m_touchLastPos);
                    m_touchLastPos = pos;
                }
                update();
            }
            return;
        }
        if (type == QEvent::TouchEnd) {
            m_touchActive = false;
            m_touchPoints = 0;
            m_touchPinching = false;
            m_touchDragging = false;
            setCursor(m_interactive ? Qt::OpenHandCursor : Qt::ArrowCursor);
        }
    }

    QImage m_image;
    bool m_interactive = false;
    bool m_dragging = false;
    QPointF m_lastPos;
    QPointF m_cropOffset;
    double m_cropZoom = 1.0;
    bool m_touchActive = false;
    int m_touchPoints = 0;
    bool m_touchPinching = false;
    bool m_touchDragging = false;
    QPointF m_touchLastPos;
    QPointF m_touchStartOffset;
    double m_pinchStartDist = 1.0;
    double m_touchStartZoom = 1.0;
    double m_pinchStartZoom = 1.0;
};

QString mediaProfileName(cf::PrintMedia media)
{
    return media == cf::PrintMedia::LP ? QStringLiteral("KP-36IP") : QStringLiteral("KP-108IN");
}

} // namespace

struct PrintDialog::Impl {
    struct SliderBinding {
        QSlider* slider = nullptr;
        QLabel* valueLabel = nullptr;
        std::function<int(const cf::PrintProfile&)> get;
        std::function<void(cf::PrintProfile&, int)> set;
        std::function<QString(int)> format;
    };

    PrintDialog* q = nullptr;
    QString sourcePath;
    cf::EditParams editParams;
    cf::PrintProfileStore store;
    cf::PrintProfile profile;
    bool profilePersisted = false;
    bool syncing = false;
    bool profileDirty = false;
    QString loadError;

    QImage fullRes;
    QImage previewSource;
    QImage targetPreviewCache;
    QString targetPreviewCacheKey;
    QPointF cropOffset{0.0, 0.0};
    double cropZoom = 1.0;

    QList<cf::Selphy::DeviceInfo> detected;
    bool printersScanned = false;
    QList<SliderBinding> bindings;
    QTimer* previewTimer = nullptr;
    QTimer* saveTimer = nullptr;

    // Left preview area
    PrintPreviewWidget* preview = nullptr;
    QLabel* previewInfo = nullptr;
    QCheckBox* applyCalCheck = nullptr;
    QCheckBox* softProofCheck = nullptr;
    QCheckBox* targetPreviewCheck = nullptr;
    QPushButton* resetOffsetBtn = nullptr;

    // PRINT tab
    QComboBox* mediaCombo = nullptr;
    QComboBox* layoutCombo = nullptr;
    QSpinBox* copiesSpin = nullptr;
    QComboBox* modelCombo = nullptr;
    QComboBox* backendCombo = nullptr;
    QComboBox* cupsCombo = nullptr;
    QPushButton* refreshBtn = nullptr;
    QLabel* printerStatus = nullptr;
    QComboBox* profileCombo = nullptr;
    QLabel* profileBadge = nullptr;
    QLabel* profileKeyLabel = nullptr;
    QPushButton* printBtn = nullptr;
    QPushButton* saveBtn = nullptr;
    QLabel* statusLabel = nullptr;
    QProgressBar* progress = nullptr;

    // CALIBRATE tab
    QComboBox* calProfileCombo = nullptr;
    QPushButton* newBtn = nullptr;
    QPushButton* dupBtn = nullptr;
    QPushButton* renameBtn = nullptr;
    QPushButton* deleteBtn = nullptr;
    QPushButton* resetBtn = nullptr;
    QPushButton* exportBtn = nullptr;
    QPushButton* importBtn = nullptr;
    QLineEdit* noteEdit = nullptr;
    QLineEdit* iccEdit = nullptr;
    QComboBox* intentCombo = nullptr;
    QCheckBox* bpcCheck = nullptr;
    QComboBox* targetTypeCombo = nullptr;
    QComboBox* axisCombo = nullptr;
    QComboBox* stepCombo = nullptr;
    QCheckBox* verifyCheck = nullptr;
    QLabel* targetIndicator = nullptr;
    QComboBox* pickTileCombo = nullptr;
    QPushButton* applyTileBtn = nullptr;
    QPushButton* printTargetBtn = nullptr;
    QPushButton* saveTargetBtn = nullptr;
    cf::PrintProfile pickBaseProfile;

    Impl(PrintDialog* dialog, const QString& path, const cf::EditParams& params)
        : q(dialog)
        , sourcePath(QFileInfo(path).absoluteFilePath())
        , editParams(params)
    {
        store.load();
        QString err;
        fullRes = cf::ImageIO::renderEditedFull(sourcePath, editParams, &err);
        if (fullRes.isNull())
            loadError = err.isEmpty() ? QStringLiteral("Could not render source image") : err;
        if (!fullRes.isNull()) {
            const int longSide = std::max(fullRes.width(), fullRes.height());
            if (longSide > 1400) {
                const double s = 1400.0 / longSide;
                previewSource = fullRes.scaled(std::max(1, static_cast<int>(std::lround(fullRes.width() * s))),
                                               std::max(1, static_cast<int>(std::lround(fullRes.height() * s))),
                                               Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            } else {
                previewSource = fullRes;
            }
        }
    }

    ~Impl()
    {
        saveStoreNow();
        fullRes = QImage();
        previewSource = QImage();
        targetPreviewCache = QImage();
    }

    // ----- state helpers --------------------------------------------------
    cf::PrintMedia media() const
    {
        return mediaCombo && mediaCombo->currentData().toInt() == 1 ? cf::PrintMedia::LP
                                                                  : cf::PrintMedia::PostcardP;
    }

    QString backendKey() const
    {
        return backendCombo ? backendCombo->currentData().toString() : QStringLiteral("direct");
    }

    const cf::Selphy::DeviceInfo* firstSupportedDetected() const
    {
        for (const cf::Selphy::DeviceInfo& d : detected) {
            if (d.supported)
                return &d;
        }
        return nullptr;
    }

    bool hasOpenErrors() const
    {
        for (const cf::Selphy::DeviceInfo& d : detected) {
            if (d.openError != 0)
                return true;
        }
        return false;
    }

    cf::Selphy::Model effectiveModel() const
    {
        const int data = modelCombo ? modelCombo->currentData().toInt() : -1;
        if (data == 0)
            return cf::Selphy::Model::CP200;
        if (data == 1)
            return cf::Selphy::Model::CP740;
        if (const cf::Selphy::DeviceInfo* d = firstSupportedDetected())
            return d->model;
        return cf::Selphy::Model::CP200;
    }

    QString modelString() const
    {
        return modelName(effectiveModel());
    }

    QString mediaName() const
    {
        return mediaProfileName(media());
    }

    QString profileKeyString() const
    {
        return QStringLiteral("%1 · %2 · %3")
            .arg(modelString(), cf::PrintProfile::backendDisplayName(backendKey()), mediaName());
    }

    QString targetTypeKey() const
    {
        return targetTypeCombo ? targetTypeCombo->currentData().toString() : QStringLiteral("sweep3");
    }

    cf::TargetType targetType() const
    {
        const QString k = targetTypeKey();
        if (k == QLatin1String("sweep4"))
            return cf::TargetType::PhotoSweep4x3;
        if (k == QLatin1String("neutral"))
            return cf::TargetType::NeutralReference;
        if (k == QLatin1String("gray"))
            return cf::TargetType::GrayCastMatrix;
        return cf::TargetType::PhotoSweep3x3;
    }

    cf::SweepAxis sweepAxis() const
    {
        const int d = axisCombo ? axisCombo->currentData().toInt() : 0;
        switch (d) {
        case 1: return cf::SweepAxis::DensityGamma_Tint;
        case 2: return cf::SweepAxis::RedCyan_BlueYellow;
        case 3: return cf::SweepAxis::Contrast_Saturation;
        default: return cf::SweepAxis::DensityGamma_Warmth;
        }
    }

    cf::SweepStep sweepStep() const
    {
        return stepCombo && stepCombo->currentData().toInt() == 1 ? cf::SweepStep::Coarse
                                                                 : cf::SweepStep::Fine;
    }

    bool verifyProfile() const
    {
        return verifyCheck && verifyCheck->isChecked();
    }

    // ----- profile management --------------------------------------------
    void saveStoreNow()
    {
        if (!profileDirty)
            return;
        QString err;
        if (store.save(&err))
            profileDirty = false;
        else if (statusLabel)
            statusLabel->setText(err);
    }

    void refreshProfileCombos(const QString& selectName = QString())
    {
        if (!profileCombo || !calProfileCombo)
            return;
        const QSignalBlocker b1(profileCombo);
        const QSignalBlocker b2(calProfileCombo);
        profileCombo->clear();
        calProfileCombo->clear();
        profileCombo->addItem(QStringLiteral("Uncalibrated — new profile"), -1);
        calProfileCombo->addItem(QStringLiteral("Uncalibrated — new profile"), -1);
        for (int i = 0; i < store.profiles().size(); ++i) {
            const QString name = store.profiles().at(i).name;
            profileCombo->addItem(name, i);
            calProfileCombo->addItem(name, i);
        }
        int want = -1;
        if (!selectName.isEmpty()) {
            for (int i = 0; i < store.profiles().size(); ++i) {
                if (store.profiles().at(i).name == selectName) {
                    want = i;
                    break;
                }
            }
        } else if (profilePersisted) {
            want = store.indexOfName(profile.name);
        }
        const int idx = want >= 0 ? want + 1 : 0;
        profileCombo->setCurrentIndex(idx);
        calProfileCombo->setCurrentIndex(idx);
    }

    void syncProfileControls()
    {
        const bool old = syncing;
        syncing = true;
        for (const SliderBinding& b : bindings) {
            if (!b.slider)
                continue;
            const int v = b.get ? b.get(profile) : b.slider->value();
            const QSignalBlocker sb(b.slider);
            b.slider->setValue(v);
            if (b.valueLabel)
                b.valueLabel->setText(b.format ? b.format(v) : QString::number(v));
        }
        if (iccEdit)
            iccEdit->setText(profile.iccPath);
        if (intentCombo) {
            const QSignalBlocker sb(intentCombo);
            intentCombo->setCurrentIndex(std::clamp(profile.renderingIntent, 0, 1));
        }
        if (bpcCheck) {
            const QSignalBlocker sb(bpcCheck);
            bpcCheck->setChecked(profile.blackPointCompensation);
        }
        if (noteEdit) {
            const QSignalBlocker sb(noteEdit);
            noteEdit->setText(profile.note);
        }
        if (profileBadge) {
            profileBadge->setText(profilePersisted ? QStringLiteral("Active") : QStringLiteral("Uncalibrated"));
            profileBadge->setStyleSheet(profilePersisted
                ? QStringLiteral("color:#FFB800; font-weight:bold;")
                : QStringLiteral("color:#9A9A9A;"));
        }
        if (profileKeyLabel)
            profileKeyLabel->setText(profileKeyString());
        syncing = old;
    }

    void loadProfileIndex(int comboIndex)
    {
        if (comboIndex < 0)
            return;
        if (comboIndex == 0) {
            profile = cf::PrintProfile{};
            profile.printerModel = modelString();
            profile.backend = backendKey();
            profile.mediaName = mediaName();
            profile.name = QStringLiteral("Uncalibrated");
            profilePersisted = false;
        } else {
            const int idx = comboIndex - 1;
            if (idx < 0 || idx >= store.profiles().size())
                return;
            profile = store.profiles().at(idx);
            profilePersisted = true;
        }
        refreshProfileCombos(profilePersisted ? profile.name : QString());
        syncProfileControls();
        updateTargetIndicator();
        repopulatePickCombo();
        schedulePreview();
    }

    void autoSelectProfile()
    {
        QString err;
        const cf::PrintProfile* found = store.findFor(modelString(), backendKey(), mediaName());
        if (found) {
            profile = *found;
            profilePersisted = true;
        } else {
            profile = cf::PrintProfile{};
            profile.printerModel = modelString();
            profile.backend = backendKey();
            profile.mediaName = mediaName();
            profile.name = QStringLiteral("Uncalibrated");
            profilePersisted = false;
        }
        refreshProfileCombos(profilePersisted ? profile.name : QString());
        syncProfileControls();
        updateTargetIndicator();
        repopulatePickCombo();
        schedulePreview();
        Q_UNUSED(err);
    }

    void ensureProfilePersisted()
    {
        if (profilePersisted)
            return;
        profile.printerModel = modelString();
        profile.backend = backendKey();
        profile.mediaName = mediaName();
        QString base = QStringLiteral("%1 · %2").arg(modelString(), mediaName());
        QString name = base;
        int n = 2;
        while (store.indexOfName(name) >= 0)
            name = QStringLiteral("%1 %2").arg(base).arg(n++);
        profile.name = name;
        store.profiles().append(profile);
        profilePersisted = true;
        profileDirty = true;
        refreshProfileCombos(profile.name);
        syncProfileControls();
        saveStoreNow();
    }

    void onProfileEdited()
    {
        if (syncing)
            return;
        ensureProfilePersisted();
        const int idx = store.indexOfName(profile.name);
        if (idx >= 0)
            store.profiles()[idx] = profile;
        profileDirty = true;
        saveTimer->start(220);
        if (profileBadge) {
            profileBadge->setText(QStringLiteral("Active"));
            profileBadge->setStyleSheet(QStringLiteral("color:#FFB800; font-weight:bold;"));
        }
        updateTargetIndicator();
        schedulePreview();
    }

    // ----- target/pick helpers -------------------------------------------
    void updateTargetIndicator()
    {
        if (!targetIndicator)
            return;
        const bool verify = verifyProfile();
        const bool needsSweep = targetType() == cf::TargetType::PhotoSweep3x3
            || targetType() == cf::TargetType::PhotoSweep4x3
            || targetType() == cf::TargetType::GrayCastMatrix;
        if (verify) {
            targetIndicator->setText(QStringLiteral("Verify current profile — active profile applied once (no double correction)"));
            targetIndicator->setStyleSheet(QStringLiteral("color:#FFB800;"));
        } else if (needsSweep && targetType() != cf::TargetType::NeutralReference) {
            targetIndicator->setText(QStringLiteral("Calibration target — bypasses active profile (candidate tiles applied once)"));
            targetIndicator->setStyleSheet(QStringLiteral("color:#C8C8C8;"));
        } else {
            targetIndicator->setText(QStringLiteral("Calibration target — bypasses active profile (raw reference)"));
            targetIndicator->setStyleSheet(QStringLiteral("color:#C8C8C8;"));
        }
        const bool pickable = needsSweep && !verify;
        if (pickTileCombo)
            pickTileCombo->setEnabled(pickable);
        if (applyTileBtn)
            applyTileBtn->setEnabled(pickable);
    }

    void repopulatePickCombo()
    {
        if (!pickTileCombo)
            return;
        const QSignalBlocker sb(pickTileCombo);
        pickTileCombo->clear();
        pickTileCombo->addItem(QStringLiteral("Pick winning tile…"), -1);
        const cf::TargetType type = targetType();
        const QStringList codes = cf::targetTileCodes(type);
        if (codes.isEmpty()) {
            pickTileCombo->addItem(QStringLiteral("—"), -1);
            return;
        }
        const cf::PrintProfile base = profile;
        pickBaseProfile = base;
        const int cols = cf::targetGridColumns(type);
        const int rows = cf::targetGridRows(type);
        for (int i = 0; i < codes.size(); ++i) {
            const int col = i % cols;
            const int row = i / cols;
            QString detail;
            if (type == cf::TargetType::GrayCastMatrix)
                detail = cf::grayCastTileLabel(base, sweepStep(), col, row);
            else if (type == cf::TargetType::PhotoSweep3x3 || type == cf::TargetType::PhotoSweep4x3)
                detail = cf::sweepTileLabel(base, sweepAxis(), sweepStep(), col, row, cols, rows);
            pickTileCombo->addItem(QStringLiteral("%1   %2").arg(codes.at(i), detail), i);
        }
        pickTileCombo->setCurrentIndex(0);
    }

    bool applyPickedTile(int tileLinearIndex)
    {
        const cf::TargetType type = targetType();
        const QStringList codes = cf::targetTileCodes(type);
        if (tileLinearIndex < 0 || tileLinearIndex >= codes.size())
            return false;
        const int cols = cf::targetGridColumns(type);
        const int col = tileLinearIndex % cols;
        const int row = tileLinearIndex / cols;
        cf::PrintProfile winner;
        if (type == cf::TargetType::GrayCastMatrix)
            winner = cf::grayCastTileProfile(pickBaseProfile, sweepStep(), col, row);
        else
            winner = cf::sweepTileProfile(pickBaseProfile, sweepAxis(), sweepStep(), col, row, cols,
                                          cf::targetGridRows(type));
        const QString keepName = profile.name;
        const QString keepModel = profile.printerModel;
        const QString keepBackend = profile.backend;
        const QString keepMedia = profile.mediaName;
        const QString keepSerial = profile.printerSerial;
        const QString keepNote = profile.note;
        const QString keepIcc = profile.iccPath;
        const int keepIntent = profile.renderingIntent;
        const bool keepBpc = profile.blackPointCompensation;
        profile = winner;
        profile.name = keepName;
        profile.printerModel = keepModel.isEmpty() ? modelString() : keepModel;
        profile.backend = keepBackend.isEmpty() ? backendKey() : keepBackend;
        profile.mediaName = keepMedia.isEmpty() ? mediaName() : keepMedia;
        profile.printerSerial = keepSerial;
        profile.note = keepNote;
        profile.iccPath = keepIcc;
        profile.renderingIntent = keepIntent;
        profile.blackPointCompensation = keepBpc;
        ensureProfilePersisted();
        const int idx = store.indexOfName(profile.name);
        if (idx >= 0)
            store.profiles()[idx] = profile;
        profileDirty = true;
        saveStoreNow();
        syncProfileControls();
        updateTargetIndicator();
        schedulePreview();
        if (statusLabel)
            statusLabel->setText(QStringLiteral("Applied winning tile %1 to profile “%2” — saved.")
                                     .arg(codes.at(tileLinearIndex), profile.name));
        return true;
    }

    cf::TargetOptions targetOptions() const
    {
        cf::TargetOptions opt;
        opt.type = targetType();
        opt.axis = sweepAxis();
        opt.step = sweepStep();
        opt.verifyProfile = verifyProfile();
        opt.baseProfile = profile;
        opt.sourcePhoto = fullRes;
        opt.profileName = profilePersisted ? profile.name : QStringLiteral("Uncalibrated");
        opt.profileSummaryText = cf::profileSummary(profile);
        opt.dateText = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
        opt.backendLabel = cf::PrintProfile::backendDisplayName(backendKey());
        opt.media = media();
        return opt;
    }

    QString targetCacheKey() const
    {
        return QStringLiteral("%1|%2|%3|%4|%5|%6|%7")
            .arg(targetTypeKey())
            .arg(axisCombo ? axisCombo->currentData().toInt() : 0)
            .arg(stepCombo ? stepCombo->currentData().toInt() : 0)
            .arg(verifyProfile() ? 1 : 0)
            .arg(int(media()))
            .arg(QString::fromUtf8(QJsonDocument(profile.toJson()).toJson(QJsonDocument::Compact)))
            .arg(fullRes.isNull() ? 0 : fullRes.cacheKey());
    }

    // ----- preview --------------------------------------------------------
    void schedulePreview()
    {
        if (previewTimer)
            previewTimer->start(45);
    }

    void updatePreviewNow()
    {
        if (!preview)
            return;
        QString err;
        if (loadError.isEmpty() == false && !fullRes.isNull())
            loadError.clear();
        if (targetPreviewCheck && targetPreviewCheck->isChecked()) {
            const QString key = targetCacheKey();
            if (targetPreviewCacheKey != key || targetPreviewCache.isNull()) {
                pickBaseProfile = profile;
                const cf::TargetResult res = cf::generateCalibrationTarget(targetOptions());
                targetPreviewCache = res.image;
                targetPreviewCacheKey = key;
                if (res.image.isNull() && !res.error.isEmpty())
                    err = res.error;
            }
            preview->setInteractive(false);
            preview->setImage(targetPreviewCache);
            if (previewInfo)
                previewInfo->setText(QStringLiteral("TARGET PREVIEW · %1×%2 · 300 dpi · %3")
                                         .arg(previewCanvasWidth()).arg(previewCanvasHeight())
                                         .arg(verifyProfile() ? QStringLiteral("Verify profile")
                                                              : QStringLiteral("Bypasses active profile")));
            if (!err.isEmpty() && statusLabel)
                statusLabel->setText(err);
            return;
        }
        if (fullRes.isNull()) {
            preview->setImage(QImage());
            if (previewInfo)
                previewInfo->setText(loadError);
            return;
        }
        cf::PrintComposeOptions opt;
        opt.media = media();
        opt.layout = layoutCombo && layoutCombo->currentData().toInt() == 1
            ? cf::PrintLayout::FitWithBorder : cf::PrintLayout::BorderlessFill;
        opt.cropOffset = cropOffset;
        opt.cropZoom = (opt.layout == cf::PrintLayout::BorderlessFill) ? cropZoom : 1.0;
        opt.autoRotate = true;
        opt.applyCalibration = applyCalCheck && applyCalCheck->isChecked();
        opt.softProof = softProofCheck && softProofCheck->isChecked();
        opt.profile = profile;
        const QSize fullCanvas = cf::printCanvasSize(media());
        opt.outputSize = QSize(std::max(1, fullCanvas.width() / 2), std::max(1, fullCanvas.height() / 2));
        QImage canvas = cf::composePrintCanvas(previewSource, opt, &err);
        if (canvas.isNull()) {
            if (statusLabel)
                statusLabel->setText(err.isEmpty() ? QStringLiteral("Preview failed") : err);
            return;
        }
        preview->setInteractive(opt.layout == cf::PrintLayout::BorderlessFill);
        preview->setCropOffset(cropOffset);
        preview->setCropZoom(opt.cropZoom);
        preview->setImage(canvas);
        if (previewInfo) {
            const QString layoutName = opt.layout == cf::PrintLayout::BorderlessFill
                ? QStringLiteral("Borderless Fill") : QStringLiteral("Fit with Border");
            QStringList tags;
            if (opt.applyCalibration)
                tags << (profilePersisted ? QStringLiteral("Calibration: %1").arg(profile.name)
                                          : QStringLiteral("Uncalibrated"));
            else
                tags << QStringLiteral("Calibration bypassed");
            if (opt.softProof)
                tags << QStringLiteral("Soft Proof (Paper Sim)");
            previewInfo->setText(QStringLiteral("PREVIEW · %1 × %2 px · 300 dpi · %3 · %4")
                                     .arg(previewCanvasWidth()).arg(previewCanvasHeight())
                                     .arg(layoutName, tags.join(QStringLiteral(" · "))));
        }
    }

    int previewCanvasWidth() const { return cf::printCanvasSize(media()).width(); }
    int previewCanvasHeight() const { return cf::printCanvasSize(media()).height(); }

    QImage makeFinalCanvas(QString* err) const
    {
        cf::PrintComposeOptions opt;
        opt.media = media();
        opt.layout = layoutCombo && layoutCombo->currentData().toInt() == 1
            ? cf::PrintLayout::FitWithBorder : cf::PrintLayout::BorderlessFill;
        opt.cropOffset = cropOffset;
        opt.cropZoom = (opt.layout == cf::PrintLayout::BorderlessFill) ? cropZoom : 1.0;
        opt.autoRotate = true;
        opt.applyCalibration = applyCalCheck && applyCalCheck->isChecked();
        opt.softProof = false; // paper simulation is preview-only, never sent
        opt.profile = profile;
        return cf::composePrintCanvas(fullRes, opt, err);
    }

    // ----- printer / CUPS -------------------------------------------------
    void refreshPrinters()
    {
        QString err;
        detected = cf::Selphy::detectPrinters(&err);
        printersScanned = true;
        if (!printerStatus)
            return;
        if (!detected.isEmpty()) {
            QStringList lines;
            bool anySupported = false;
            bool anyOpenError = false;
            for (const cf::Selphy::DeviceInfo& d : detected) {
                QString line = QStringLiteral("%1 %2 · USB %3:%4")
                                   .arg(d.supported ? QStringLiteral("●") : QStringLiteral("•"),
                                        d.modelName,
                                        QString::number(d.vendorId, 16).rightJustified(4, QLatin1Char('0')),
                                        QString::number(d.productId, 16).rightJustified(4, QLatin1Char('0')));
                if (!d.serial.isEmpty())
                    line += QStringLiteral(" · %1").arg(d.serial);
                if (d.openError != 0) {
                    anyOpenError = true;
                    line += QStringLiteral(" · ⚠ %1").arg(d.openErrorMessage);
                } else if (!d.supported) {
                    line += QStringLiteral(" · unsupported by Direct USB backend");
                } else {
                    anySupported = true;
                }
                lines.append(line);
            }
            printerStatus->setText(lines.join(QLatin1Char('\n')));
            if (anyOpenError)
                printerStatus->setStyleSheet(QStringLiteral("color:#FF9A5A; font-weight:bold;"));
            else if (anySupported)
                printerStatus->setStyleSheet(QStringLiteral("color:#FFB800; font-weight:bold;"));
            else
                printerStatus->setStyleSheet(QStringLiteral("color:#A8A8A8;"));
            // Auto-select Model for the actually connected supported printer
            // (e.g. CP740 04a9:3171) even if Dry Run / another model was set.
            if (const cf::Selphy::DeviceInfo* connected = firstSupportedDetected()) {
                if (modelCombo) {
                    const QSignalBlocker sb(modelCombo);
                    modelCombo->setCurrentIndex(connected->model == cf::Selphy::Model::CP740 ? 2 : 1);
                }
            }
        } else if (!err.isEmpty()) {
            printerStatus->setText(QStringLiteral("USB detection error: %1").arg(err));
            printerStatus->setStyleSheet(QStringLiteral("color:#FF9A5A; font-weight:bold;"));
        } else {
            printerStatus->setText(QStringLiteral("No Canon SELPHY CP-200 (04a9:307c) / CP740 (04a9:3171) detected on USB"));
            printerStatus->setStyleSheet(QStringLiteral("color:#A8A8A8;"));
        }
        updatePrinterUi();
        autoSelectProfile();
    }

    void refreshCups()
    {
        if (!cupsCombo)
            return;
        const QString prev = cupsCombo->currentData().toString();
        QString err;
        const QStringList printers = cf::Selphy::cupsPrinters(&err);
        const QSignalBlocker sb(cupsCombo);
        cupsCombo->clear();
        cupsCombo->addItem(printers.isEmpty() ? QStringLiteral("(default CUPS printer)")
                                              : QStringLiteral("(default CUPS printer)"),
                           QString());
        for (const QString& name : printers)
            cupsCombo->addItem(name, name);
        const int idx = cupsCombo->findData(prev);
        cupsCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }

    void updatePrinterUi()
    {
        const QString b = backendKey();
        const bool cups = b == QLatin1String("cups");
        if (cupsCombo)
            cupsCombo->setEnabled(cups);
        if (modelCombo)
            modelCombo->setEnabled(true);
        if (refreshBtn)
            refreshBtn->setEnabled(true);
        if (preview)
            preview->update();
    }

    // ----- actions --------------------------------------------------------
    QString askSavePath(const QString& title, const QString& defaultName,
                        const QString& rawFilter, const QString& pngFilter, bool rawFirst,
                        QString* pickedFilter = nullptr)
    {
        QString selected;
        if (rawFirst) {
            const QString f1 = rawFilter.isEmpty() ? QStringLiteral("PNG image (*.png)") : rawFilter;
            const QString f2 = pngFilter.isEmpty() ? QStringLiteral("PNG image (*.png)") : pngFilter;
            const QString filters = f1 + QStringLiteral(";;") + f2;
            QString path = QFileDialog::getSaveFileName(q, title, QDir::home().filePath(defaultName), filters, &selected);
            if (pickedFilter)
                *pickedFilter = selected;
            return path;
        }
        QString filters = pngFilter;
        if (!rawFilter.isEmpty())
            filters += QStringLiteral(";;") + rawFilter;
        QString path = QFileDialog::getSaveFileName(q, title, QDir::home().filePath(defaultName), filters, &selected);
        if (pickedFilter)
            *pickedFilter = selected;
        return path;
    }

    bool saveCanvasToDisk(const QImage& canvas, bool allowRaw, QString* err)
    {
        if (canvas.isNull()) {
            if (err)
                *err = QStringLiteral("No print image to save");
            return false;
        }
        const cf::Selphy::Model model = effectiveModel();
        const QString rawFilter = QStringLiteral("Raw spool (*.raw)");
        const QString pngFilter = QStringLiteral("PNG image (*.png)");
        const QString def = QStringLiteral("%1_%2.%3")
            .arg(allowRaw ? QStringLiteral("print") : QStringLiteral("calibration"),
                 media() == cf::PrintMedia::LP ? QStringLiteral("L") : QStringLiteral("P"),
                 allowRaw ? QStringLiteral("raw") : QStringLiteral("png"));
        QString selected;
        QString path = askSavePath(allowRaw ? QStringLiteral("Dry Run — Save Print")
                                            : QStringLiteral("Save Calibration Target PNG"),
                                   def, allowRaw ? rawFilter : QString(), pngFilter,
                                   allowRaw, &selected);
        if (path.trimmed().isEmpty())
            return false;
        if (QFileInfo(path).suffix().isEmpty()) {
            const bool rawSelected = allowRaw && (selected.isEmpty() || selected.contains(QStringLiteral(".raw")));
            path += rawSelected ? QStringLiteral(".raw") : QStringLiteral(".png");
        }
        const QString suffix = QFileInfo(path).suffix().toLower();
        if (suffix == QLatin1String("raw") && allowRaw) {
            if (!cf::Selphy::saveDryRun(canvas, media(), model, path, err))
                return false;
        } else if (suffix == QLatin1String("png")) {
            QImage img = canvas.format() == QImage::Format_RGB888 ? canvas : canvas.convertToFormat(QImage::Format_RGB888);
            if (img.isNull() || !img.save(path, "PNG")) {
                if (err)
                    *err = QStringLiteral("Cannot save PNG: %1").arg(path);
                return false;
            }
        } else {
            if (err)
                *err = QStringLiteral("Dry Run supports .raw or .png output");
            return false;
        }
        if (statusLabel)
            statusLabel->setText(QStringLiteral("Saved %1 (%2 bytes)")
                                     .arg(QFileInfo(path).fileName()).arg(QFileInfo(path).size()));
        return true;
    }

    bool runBackendPrint(const QImage& canvas, int copies, const QString& what)
    {
        const QString backend = backendKey();
        if (backend == QLatin1String("dryrun")) {
            QString err;
            if (!saveCanvasToDisk(canvas, true, &err)) {
                if (!err.isEmpty() && statusLabel)
                    statusLabel->setText(err);
                return false;
            }
            if (statusLabel)
                statusLabel->setText(QStringLiteral("Dry Run — no paper used. %1").arg(statusLabel->text()));
            return true;
        }
        if (progress) {
            progress->setValue(0);
            progress->setVisible(true);
        }
        auto setProgress = [this](int copy, int total, int pct, const QString& msg) {
            Q_UNUSED(copy);
            Q_UNUSED(total);
            if (progress)
                progress->setValue(std::clamp(pct, 0, 100));
            if (statusLabel)
                statusLabel->setText(msg);
            if (q)
                QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
        };
        cf::Selphy::PrintResult res;
        if (backend == QLatin1String("cups")) {
            const QString printer = cupsCombo ? cupsCombo->currentData().toString() : QString();
            res = cf::Selphy::printViaCups(canvas, media(), printer, copies, setProgress);
        } else {
            const cf::Selphy::Model model = effectiveModel();
            res = cf::Selphy::printDirect(canvas, media(), model, copies, QString(), setProgress);
        }
        if (!res.ok) {
            const QString msg = res.error.isEmpty() ? QStringLiteral("Print failed") : res.error;
            if (statusLabel)
                statusLabel->setText(QStringLiteral("%1 failed: %2").arg(what, msg));
            if (progress) {
                progress->setVisible(false);
                progress->setValue(0);
            }
            QMessageBox::warning(q, QStringLiteral("Print — Cutting Floor"), msg);
            return false;
        }
        if (progress)
            progress->setValue(100);
        if (statusLabel)
            statusLabel->setText(QStringLiteral("%1 complete — %2 cop%3 sent.")
                                     .arg(what).arg(copies).arg(copies == 1 ? QStringLiteral("y") : QStringLiteral("ies")));
        return true;
    }

    void printCurrent()
    {
        if (fullRes.isNull()) {
            QMessageBox::warning(q, QStringLiteral("Print — Cutting Floor"), loadError);
            return;
        }
        saveStoreNow();
        QString err;
        const QImage canvas = makeFinalCanvas(&err);
        if (canvas.isNull()) {
            QMessageBox::warning(q, QStringLiteral("Print — Cutting Floor"),
                                 err.isEmpty() ? QStringLiteral("Cannot prepare print canvas") : err);
            return;
        }
        const int copies = copiesSpin ? std::clamp(copiesSpin->value(), 1, 99) : 1;
        runBackendPrint(canvas, copies, QStringLiteral("Print"));
    }

    void printTarget()
    {
        saveStoreNow();
        const cf::TargetOptions opt = targetOptions();
        pickBaseProfile = profile;
        const cf::TargetResult res = cf::generateCalibrationTarget(opt);
        if (res.image.isNull()) {
            QMessageBox::warning(q, QStringLiteral("Print Target — Cutting Floor"),
                                 res.error.isEmpty() ? QStringLiteral("Cannot generate calibration target") : res.error);
            return;
        }
        const QString what = QStringLiteral("Calibration target");
        if (backendKey() == QLatin1String("dryrun")) {
            QString err;
            if (!saveCanvasToDisk(res.image, true, &err)) {
                if (!err.isEmpty())
                    QMessageBox::warning(q, QStringLiteral("Save Target — Cutting Floor"), err);
            }
            return;
        }
        runBackendPrint(res.image, 1, what);
    }

    void saveTargetPng()
    {
        saveStoreNow();
        const cf::TargetOptions opt = targetOptions();
        pickBaseProfile = profile;
        const cf::TargetResult res = cf::generateCalibrationTarget(opt);
        if (res.image.isNull()) {
            QMessageBox::warning(q, QStringLiteral("Save Target — Cutting Floor"),
                                 res.error.isEmpty() ? QStringLiteral("Cannot generate calibration target") : res.error);
            return;
        }
        QString selected;
        const QString def = QStringLiteral("calibration_%1_%2.png")
            .arg(targetTypeKey(), QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmm")));
        const QString path = askSavePath(QStringLiteral("Save Calibration Target PNG"), def,
                                         QString(), QStringLiteral("PNG image (*.png)"), false, &selected);
        if (path.trimmed().isEmpty())
            return;
        QString out = path;
        if (QFileInfo(out).suffix().isEmpty())
            out += QStringLiteral(".png");
        QImage img = res.image;
        if (img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
        if (img.isNull() || !img.save(out, "PNG")) {
            QMessageBox::warning(q, QStringLiteral("Save Target — Cutting Floor"),
                                 QStringLiteral("Cannot save PNG: %1").arg(out));
            return;
        }
        if (statusLabel)
            statusLabel->setText(QStringLiteral("Saved target %1 (%2 bytes)")
                                     .arg(QFileInfo(out).fileName()).arg(QFileInfo(out).size()));
    }

    void showPrintFaq()
    {
        auto* popup = new PrintFaqPopup(q);
        popup->setObjectName(QStringLiteral("printFaqPopup"));
        popup->setTextFormat(Qt::RichText);
        popup->setText(QStringLiteral(
            "<b>Calibration in 1 sheet</b><br>"
            "1. Turn off Night Color / blue-light filter on the ThinkPad.<br>"
            "2. <b>PRINT → Dry Run</b> or <b>Print Target</b> — print one target sheet.<br>"
            "3. Let the dry print settle 1–2 min; compare in neutral daylight.<br>"
            "4. Pick the winning tile (A1..C4) → <b>Apply to Profile</b> → Export profile for another laptop."));
        popup->setStyleSheet(QStringLiteral(
            "QLabel { background:#0A0A0A; color:#E8E8E8; border:1px solid #444444; padding:12px; font-size:10pt; }"));
        popup->adjustSize();
        const QPoint anchor = QCursor::pos();
        popup->move(anchor - QPoint(popup->width() + 8, 8));
        popup->show();
        popup->setFocus(Qt::PopupFocusReason);
    }

    // ----- UI construction ------------------------------------------------
    QLabel* sectionLabel(const QString& text, QWidget* parent)
    {
        auto* l = new QLabel(text, parent);
        l->setObjectName(QStringLiteral("printSectionLabel"));
        return l;
    }

    QSlider* addSliderRow(QFormLayout* form, const QString& label, int minV, int maxV,
                          std::function<int(const cf::PrintProfile&)> get,
                          std::function<void(cf::PrintProfile&, int)> set,
                          std::function<QString(int)> fmt = {})
    {
        auto* row = new QWidget(form->parentWidget());
        auto* hl = new QHBoxLayout(row);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(8);
        auto* slider = new NoWheelSlider(Qt::Horizontal, row);
        slider->setRange(minV, maxV);
        slider->setSingleStep(1);
        slider->setPageStep(std::max(1, (maxV - minV) / 10));
        slider->setFocusPolicy(Qt::NoFocus);
        auto* val = new QLabel(row);
        val->setObjectName(QStringLiteral("printValueLabel"));
        val->setFixedWidth(54);
        val->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        hl->addWidget(slider, 1);
        hl->addWidget(val, 0);
        const int initial = get(profile);
        slider->setValue(initial);
        val->setText(fmt ? fmt(initial) : QString::number(initial));
        QObject::connect(slider, &QSlider::valueChanged, q, [this, slider, val, set, fmt](int v) {
            if (val)
                val->setText(fmt ? fmt(v) : QString::number(v));
            if (syncing)
                return;
            if (set) {
                set(profile, v);
                onProfileEdited();
            }
            Q_UNUSED(slider);
        });
        form->addRow(label, row);
        bindings.append(SliderBinding{slider, val, get, set, fmt});
        return slider;
    }

    void buildUi()
    {
        q->setObjectName(QStringLiteral("printDialog"));
        q->setWindowTitle(QStringLiteral("Print — Cutting Floor"));
        q->setModal(true);
        q->resize(1560, 900);
        q->setMinimumSize(1200, 740);
        q->setSizeGripEnabled(false);

        previewTimer = new QTimer(q);
        previewTimer->setSingleShot(true);
        previewTimer->setInterval(45);
        QObject::connect(previewTimer, &QTimer::timeout, q, [this]() { updatePreviewNow(); });
        saveTimer = new QTimer(q);
        saveTimer->setSingleShot(true);
        saveTimer->setInterval(220);
        QObject::connect(saveTimer, &QTimer::timeout, q, [this]() { saveStoreNow(); });

        auto* root = new QVBoxLayout(q);
        root->setContentsMargins(18, 14, 18, 14);
        root->setSpacing(10);

        // Header row: title, subtitle, helper ?.
        auto* header = new QHBoxLayout;
        header->setContentsMargins(0, 0, 0, 0);
        header->setSpacing(10);
        auto* title = new QLabel(QStringLiteral("Print"), q);
        title->setObjectName(QStringLiteral("dialogTitle"));
        header->addWidget(title, 0);
        auto* subtitle = new QLabel(QStringLiteral("%1  ·  10×15 cm 300 dpi  ·  Canon SELPHY CP-200 / CP740")
                                        .arg(QFileInfo(sourcePath).fileName()), q);
        subtitle->setObjectName(QStringLiteral("dialogSubtitle"));
        header->addWidget(subtitle, 1);
        auto* faqBtn = new QToolButton(q);
        faqBtn->setObjectName(QStringLiteral("printFaqButton"));
        faqBtn->setText(QStringLiteral("?"));
        faqBtn->setFixedSize(22, 22);
        faqBtn->setFocusPolicy(Qt::NoFocus);
        faqBtn->setCursor(Qt::PointingHandCursor);
        faqBtn->setToolTip(QStringLiteral("Calibration in 1 sheet — quick FAQ"));
        QObject::connect(faqBtn, &QToolButton::clicked, q, [this]() { showPrintFaq(); });
        header->addWidget(faqBtn, 0);
        root->addLayout(header);

        auto* body = new QHBoxLayout;
        body->setContentsMargins(0, 0, 0, 0);
        body->setSpacing(14);
        root->addLayout(body, 1);

        // ---- left preview column (~70%) ----
        auto* left = new QWidget(q);
        left->setObjectName(QStringLiteral("printLeftPanel"));
        auto* leftLay = new QVBoxLayout(left);
        leftLay->setContentsMargins(0, 0, 0, 0);
        leftLay->setSpacing(8);
        preview = new PrintPreviewWidget(left);
        preview->onOffsetChanged = [this](const QPointF& off) {
            cropOffset = off;
            schedulePreview();
        };
        preview->onZoomChanged = [this](double zoom) {
            cropZoom = std::clamp(zoom, 1.0, 3.0);
            schedulePreview();
        };
        leftLay->addWidget(preview, 1);
        auto* previewControls = new QHBoxLayout;
        previewControls->setContentsMargins(0, 0, 0, 0);
        previewControls->setSpacing(14);
        applyCalCheck = new QCheckBox(QStringLiteral("Apply Calibration"), left);
        applyCalCheck->setChecked(true);
        applyCalCheck->setFocusPolicy(Qt::NoFocus);
        softProofCheck = new QCheckBox(QStringLiteral("Soft Proof (Paper Sim)"), left);
        softProofCheck->setFocusPolicy(Qt::NoFocus);
        targetPreviewCheck = new QCheckBox(QStringLiteral("Target Preview"), left);
        targetPreviewCheck->setFocusPolicy(Qt::NoFocus);
        resetOffsetBtn = new QPushButton(QStringLiteral("Center crop"), left);
        resetOffsetBtn->setObjectName(QStringLiteral("miniButton"));
        resetOffsetBtn->setFocusPolicy(Qt::NoFocus);
        resetOffsetBtn->setCursor(Qt::PointingHandCursor);
        previewControls->addWidget(applyCalCheck, 0);
        previewControls->addWidget(softProofCheck, 0);
        previewControls->addWidget(targetPreviewCheck, 0);
        previewControls->addStretch(1);
        previewControls->addWidget(resetOffsetBtn, 0);
        leftLay->addLayout(previewControls);
        previewInfo = new QLabel(left);
        previewInfo->setObjectName(QStringLiteral("printHintLabel"));
        previewInfo->setWordWrap(true);
        leftLay->addWidget(previewInfo, 0);
        body->addWidget(left, 7);

        // ---- right tabbed panel (~30%) ----
        auto* rightWrap = new QWidget(q);
        rightWrap->setObjectName(QStringLiteral("printRightPanel"));
        rightWrap->setMinimumWidth(460);
        auto* rightLay = new QVBoxLayout(rightWrap);
        rightLay->setContentsMargins(0, 0, 0, 0);
        rightLay->setSpacing(0);
        auto* tabs = new QTabWidget(rightWrap);
        tabs->setObjectName(QStringLiteral("printTabs"));
        tabs->setDocumentMode(true);
        rightLay->addWidget(tabs, 1);
        body->addWidget(rightWrap, 3);

        // ============ PRINT TAB ============
        auto* printScroll = new QScrollArea(tabs);
        printScroll->setWidgetResizable(true);
        printScroll->setFrameShape(QFrame::NoFrame);
        printScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        cf::touch::enableTouchScroll(printScroll, Qt::Vertical);
        cf::touch::setTouchScrollDragStart(printScroll, 10);
        auto* printPage = new QWidget(printScroll);
        auto* printLay = new QVBoxLayout(printPage);
        printLay->setContentsMargins(12, 12, 12, 12);
        printLay->setSpacing(8);

        printLay->addWidget(sectionLabel(QStringLiteral("LAYOUT"), printPage));
        auto* layoutForm = new QFormLayout;
        layoutForm->setContentsMargins(0, 0, 0, 0);
        layoutForm->setHorizontalSpacing(10);
        layoutForm->setVerticalSpacing(6);
        layoutForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        mediaCombo = new NoWheelComboBox(printPage);
        mediaCombo->addItem(QStringLiteral("Postcard 10×15 (P) · 1872×1248 · KP-108IN"), 0);
        mediaCombo->addItem(QStringLiteral("L 89×119 mm · 1456×1100 · KP-36IP"), 1);
        layoutCombo = new NoWheelComboBox(printPage);
        layoutCombo->addItem(QStringLiteral("Borderless Fill"), 0);
        layoutCombo->addItem(QStringLiteral("Fit with Border"), 1);
        copiesSpin = new NoWheelSpinBox(printPage);
        copiesSpin->setRange(1, 99);
        copiesSpin->setValue(1);
        copiesSpin->setFixedWidth(72);
        layoutForm->addRow(QStringLiteral("Media"), mediaCombo);
        layoutForm->addRow(QStringLiteral("Layout"), layoutCombo);
        layoutForm->addRow(QStringLiteral("Copies"), copiesSpin);
        printLay->addLayout(layoutForm);
        auto* cropHint = new QLabel(QStringLiteral("Borderless Fill: drag to shift crop · pinch to zoom · dashed = safe area, dimmed = bleed."), printPage);
        cropHint->setObjectName(QStringLiteral("printHintLabel"));
        cropHint->setWordWrap(true);
        printLay->addWidget(cropHint);

        printLay->addSpacing(4);
        printLay->addWidget(sectionLabel(QStringLiteral("PRINTER"), printPage));
        auto* printerRow = new QHBoxLayout;
        printerRow->setContentsMargins(0, 0, 0, 0);
        printerRow->setSpacing(8);
        printerStatus = new QLabel(QStringLiteral("Checking USB…"), printPage);
        printerStatus->setObjectName(QStringLiteral("printPrinterStatus"));
        printerStatus->setWordWrap(true);
        refreshBtn = new QPushButton(QStringLiteral("Refresh"), printPage);
        refreshBtn->setObjectName(QStringLiteral("ghostButton"));
        refreshBtn->setAccessibleName(QStringLiteral("Refresh USB printers"));
        refreshBtn->setFocusPolicy(Qt::NoFocus);
        refreshBtn->setCursor(Qt::PointingHandCursor);
        printerRow->addWidget(printerStatus, 1);
        printerRow->addWidget(refreshBtn, 0);
        printLay->addLayout(printerRow);
        auto* printerForm = new QFormLayout;
        printerForm->setContentsMargins(0, 0, 0, 0);
        printerForm->setHorizontalSpacing(10);
        printerForm->setVerticalSpacing(6);
        printerForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        modelCombo = new NoWheelComboBox(printPage);
        modelCombo->setObjectName(QStringLiteral("printModelCombo"));
        modelCombo->addItem(QStringLiteral("Auto (USB detected)"), -1);
        modelCombo->addItem(QStringLiteral("Canon SELPHY CP-200"), 0);
        modelCombo->addItem(QStringLiteral("Canon SELPHY CP740"), 1);
        backendCombo = new NoWheelComboBox(printPage);
        backendCombo->addItem(QStringLiteral("Direct USB (Embedded)"), QStringLiteral("direct"));
        backendCombo->addItem(QStringLiteral("CUPS / Gutenprint"), QStringLiteral("cups"));
        backendCombo->addItem(QStringLiteral("Dry Run (Save .raw / .png)"), QStringLiteral("dryrun"));
        cupsCombo = new NoWheelComboBox(printPage);
        cupsCombo->addItem(QStringLiteral("(default CUPS printer)"), QString());
        printerForm->addRow(QStringLiteral("Model"), modelCombo);
        printerForm->addRow(QStringLiteral("Backend"), backendCombo);
        printerForm->addRow(QStringLiteral("CUPS queue"), cupsCombo);
        printLay->addLayout(printerForm);
        auto* backendHint = new QLabel(QStringLiteral("Direct USB uses libusb-1.0 only when Refresh / Print is pressed; Dry Run saves a PNG canvas or a verified CP-200/CP740 .raw spool without paper."), printPage);
        backendHint->setObjectName(QStringLiteral("printHintLabel"));
        backendHint->setWordWrap(true);
        printLay->addWidget(backendHint);

        printLay->addSpacing(4);
        printLay->addWidget(sectionLabel(QStringLiteral("CALIBRATION PROFILE"), printPage));
        profileCombo = new NoWheelComboBox(printPage);
        profileCombo->addItem(QStringLiteral("Uncalibrated — new profile"), -1);
        auto* badgeRow = new QHBoxLayout;
        badgeRow->setContentsMargins(0, 0, 0, 0);
        badgeRow->setSpacing(8);
        profileBadge = new QLabel(QStringLiteral("Uncalibrated"), printPage);
        profileBadge->setObjectName(QStringLiteral("printProfileBadge"));
        profileKeyLabel = new QLabel(printKeyString(), printPage);
        profileKeyLabel->setObjectName(QStringLiteral("printHintLabel"));
        profileKeyLabel->setWordWrap(true);
        badgeRow->addWidget(profileBadge, 0);
        badgeRow->addWidget(profileKeyLabel, 1);
        printLay->addWidget(profileCombo);
        printLay->addLayout(badgeRow);

        auto* actions = new QHBoxLayout;
        actions->setContentsMargins(0, 0, 0, 0);
        actions->setSpacing(8);
        printBtn = new QPushButton(QStringLiteral("Print"), printPage);
        printBtn->setObjectName(QStringLiteral("exportAsButton"));
        printBtn->setMinimumHeight(32);
        printBtn->setFocusPolicy(Qt::NoFocus);
        printBtn->setCursor(Qt::PointingHandCursor);
        saveBtn = new QPushButton(QStringLiteral("Save .raw / .png"), printPage);
        saveBtn->setObjectName(QStringLiteral("overwriteButton"));
        saveBtn->setMinimumHeight(32);
        saveBtn->setFocusPolicy(Qt::NoFocus);
        saveBtn->setCursor(Qt::PointingHandCursor);
        actions->addWidget(printBtn, 0);
        actions->addWidget(saveBtn, 0);
        actions->addStretch(1);
        printLay->addLayout(actions);
        progress = new QProgressBar(printPage);
        progress->setRange(0, 100);
        progress->setValue(0);
        progress->setTextVisible(false);
        progress->setFixedHeight(8);
        progress->setVisible(false);
        printLay->addWidget(progress);
        statusLabel = new QLabel(QStringLiteral("Ready"), printPage);
        statusLabel->setObjectName(QStringLiteral("printStatusLabel"));
        statusLabel->setWordWrap(true);
        printLay->addWidget(statusLabel);
        printLay->addStretch(1);
        printScroll->setWidget(printPage);
        tabs->addTab(printScroll, QStringLiteral("PRINT"));

        // ============ CALIBRATE TAB ============
        auto* calScroll = new QScrollArea(tabs);
        calScroll->setWidgetResizable(true);
        calScroll->setFrameShape(QFrame::NoFrame);
        calScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        cf::touch::enableTouchScroll(calScroll, Qt::Vertical);
        cf::touch::setTouchScrollDragStart(calScroll, 10);
        auto* calPage = new QWidget(calScroll);
        auto* calLay = new QVBoxLayout(calPage);
        calLay->setContentsMargins(12, 12, 12, 12);
        calLay->setSpacing(8);

        calLay->addWidget(sectionLabel(QStringLiteral("PROFILES"), calPage));
        calProfileCombo = new NoWheelComboBox(calPage);
        calProfileCombo->addItem(QStringLiteral("Uncalibrated — new profile"), -1);
        calLay->addWidget(calProfileCombo);
        auto* profRow1 = new QHBoxLayout;
        profRow1->setContentsMargins(0, 0, 0, 0);
        profRow1->setSpacing(4);
        auto makeSmallBtn = [&](const QString& text, const QString& tip) {
            auto* b = new QPushButton(text, calPage);
            b->setObjectName(QStringLiteral("miniButton"));
            b->setFocusPolicy(Qt::NoFocus);
            b->setCursor(Qt::PointingHandCursor);
            b->setToolTip(tip);
            return b;
        };
        newBtn = makeSmallBtn(QStringLiteral("New"), QStringLiteral("Create a new profile for the current printer/backend/media"));
        dupBtn = makeSmallBtn(QStringLiteral("Duplicate"), QStringLiteral("Duplicate the active profile"));
        renameBtn = makeSmallBtn(QStringLiteral("Rename"), QStringLiteral("Rename the active profile"));
        deleteBtn = makeSmallBtn(QStringLiteral("Delete"), QStringLiteral("Delete the active profile"));
        resetBtn = makeSmallBtn(QStringLiteral("Reset"), QStringLiteral("Reset tone/gray balance/ICC to neutral"));
        for (QPushButton* b : {newBtn, dupBtn, renameBtn, deleteBtn, resetBtn})
            profRow1->addWidget(b, 0);
        profRow1->addStretch(1);
        calLay->addLayout(profRow1);
        auto* profRow2 = new QHBoxLayout;
        profRow2->setContentsMargins(0, 0, 0, 0);
        profRow2->setSpacing(4);
        exportBtn = makeSmallBtn(QStringLiteral("Export Profile…"), QStringLiteral("Export JSON with embedded ICC for another laptop"));
        importBtn = makeSmallBtn(QStringLiteral("Import Profile…"), QStringLiteral("Import a .json profile (and embedded ICC)"));
        profRow2->addWidget(exportBtn, 0);
        profRow2->addWidget(importBtn, 0);
        profRow2->addStretch(1);
        calLay->addLayout(profRow2);
        noteEdit = new QLineEdit(calPage);
        noteEdit->setPlaceholderText(QStringLiteral("Note — paper batch / ribbon revision"));
        noteEdit->setFocusPolicy(Qt::ClickFocus);
        calLay->addWidget(noteEdit);

        calLay->addSpacing(4);
        calLay->addWidget(sectionLabel(QStringLiteral("TONE"), calPage));
        auto* toneForm = new QFormLayout;
        toneForm->setContentsMargins(0, 0, 0, 0);
        toneForm->setHorizontalSpacing(10);
        toneForm->setVerticalSpacing(4);
        toneForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        addSliderRow(toneForm, QStringLiteral("Density"), -50, 50,
                     [](const cf::PrintProfile& p) { return p.density; },
                     [](cf::PrintProfile& p, int v) { p.density = v; });
        addSliderRow(toneForm, QStringLiteral("Gamma"), 60, 160,
                     [](const cf::PrintProfile& p) { return std::clamp(static_cast<int>(std::lround(p.gamma * 100.0)), 60, 160); },
                     [](cf::PrintProfile& p, int v) { p.gamma = v / 100.0; },
                     [](int v) { return QString::number(v / 100.0, 'f', 2); });
        addSliderRow(toneForm, QStringLiteral("Black Lift"), 0, 25,
                     [](const cf::PrintProfile& p) { return p.blackLift; },
                     [](cf::PrintProfile& p, int v) { p.blackLift = v; });
        addSliderRow(toneForm, QStringLiteral("Highlight Roll-off"), 0, 40,
                     [](const cf::PrintProfile& p) { return p.highlightRolloff; },
                     [](cf::PrintProfile& p, int v) { p.highlightRolloff = v; });
        addSliderRow(toneForm, QStringLiteral("Contrast"), -50, 50,
                     [](const cf::PrintProfile& p) { return p.contrast; },
                     [](cf::PrintProfile& p, int v) { p.contrast = v; });
        addSliderRow(toneForm, QStringLiteral("Saturation"), -50, 50,
                     [](const cf::PrintProfile& p) { return p.saturation; },
                     [](cf::PrintProfile& p, int v) { p.saturation = v; });
        calLay->addLayout(toneForm);

        calLay->addSpacing(4);
        calLay->addWidget(sectionLabel(QStringLiteral("GRAY BALANCE — GLOBAL / SHADOWS / HIGHLIGHTS"), calPage));
        auto* balForm = new QFormLayout;
        balForm->setContentsMargins(0, 0, 0, 0);
        balForm->setHorizontalSpacing(10);
        balForm->setVerticalSpacing(3);
        balForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        addSliderRow(balForm, QStringLiteral("Global C↔R"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.globalR; },
                     [](cf::PrintProfile& p, int v) { p.globalR = v; });
        addSliderRow(balForm, QStringLiteral("Global M↔G"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.globalG; },
                     [](cf::PrintProfile& p, int v) { p.globalG = v; });
        addSliderRow(balForm, QStringLiteral("Global Y↔B"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.globalB; },
                     [](cf::PrintProfile& p, int v) { p.globalB = v; });
        addSliderRow(balForm, QStringLiteral("Shadows C↔R"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.shadowR; },
                     [](cf::PrintProfile& p, int v) { p.shadowR = v; });
        addSliderRow(balForm, QStringLiteral("Shadows M↔G"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.shadowG; },
                     [](cf::PrintProfile& p, int v) { p.shadowG = v; });
        addSliderRow(balForm, QStringLiteral("Shadows Y↔B"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.shadowB; },
                     [](cf::PrintProfile& p, int v) { p.shadowB = v; });
        addSliderRow(balForm, QStringLiteral("Highlights C↔R"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.highlightR; },
                     [](cf::PrintProfile& p, int v) { p.highlightR = v; });
        addSliderRow(balForm, QStringLiteral("Highlights M↔G"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.highlightG; },
                     [](cf::PrintProfile& p, int v) { p.highlightG = v; });
        addSliderRow(balForm, QStringLiteral("Highlights Y↔B"), -30, 30,
                     [](const cf::PrintProfile& p) { return p.highlightB; },
                     [](cf::PrintProfile& p, int v) { p.highlightB = v; });
        calLay->addLayout(balForm);

        calLay->addSpacing(4);
        calLay->addWidget(sectionLabel(QStringLiteral("OPTIONAL ICC (lcms2)"), calPage));
        auto* iccRow = new QHBoxLayout;
        iccRow->setContentsMargins(0, 0, 0, 0);
        iccRow->setSpacing(4);
        iccEdit = new QLineEdit(calPage);
        iccEdit->setReadOnly(true);
        iccEdit->setPlaceholderText(QStringLiteral("No ICC — parametric pipeline only"));
        auto* iccBrowse = new QPushButton(QStringLiteral("Browse…"), calPage);
        iccBrowse->setObjectName(QStringLiteral("miniButton"));
        iccBrowse->setFocusPolicy(Qt::NoFocus);
        auto* iccClear = new QPushButton(QStringLiteral("Clear"), calPage);
        iccClear->setObjectName(QStringLiteral("miniButton"));
        iccClear->setFocusPolicy(Qt::NoFocus);
        iccRow->addWidget(iccEdit, 1);
        iccRow->addWidget(iccBrowse, 0);
        iccRow->addWidget(iccClear, 0);
        calLay->addLayout(iccRow);
        auto* iccForm = new QFormLayout;
        iccForm->setContentsMargins(0, 0, 0, 0);
        iccForm->setHorizontalSpacing(10);
        iccForm->setVerticalSpacing(4);
        intentCombo = new NoWheelComboBox(calPage);
        intentCombo->addItem(QStringLiteral("Perceptual"), 0);
        intentCombo->addItem(QStringLiteral("Relative Colorimetric"), 1);
        bpcCheck = new QCheckBox(QStringLiteral("Black Point Compensation"), calPage);
        bpcCheck->setChecked(true);
        bpcCheck->setFocusPolicy(Qt::NoFocus);
        iccForm->addRow(QStringLiteral("Intent"), intentCombo);
        iccForm->addRow(QString(), bpcCheck);
        calLay->addLayout(iccForm);

        calLay->addSpacing(4);
        calLay->addWidget(sectionLabel(QStringLiteral("1-SHEET CALIBRATION TARGET"), calPage));
        targetIndicator = new QLabel(calPage);
        targetIndicator->setWordWrap(true);
        targetIndicator->setObjectName(QStringLiteral("printTargetIndicator"));
        calLay->addWidget(targetIndicator);
        auto* targetForm = new QFormLayout;
        targetForm->setContentsMargins(0, 0, 0, 0);
        targetForm->setHorizontalSpacing(10);
        targetForm->setVerticalSpacing(4);
        targetForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        targetTypeCombo = new NoWheelComboBox(calPage);
        targetTypeCombo->addItem(QStringLiteral("Photo Sweep Grid 3×3"), QStringLiteral("sweep3"));
        targetTypeCombo->addItem(QStringLiteral("Photo Sweep Grid 4×3 (A1..C4)"), QStringLiteral("sweep4"));
        targetTypeCombo->addItem(QStringLiteral("Neutral & Color Reference"), QStringLiteral("neutral"));
        targetTypeCombo->addItem(QStringLiteral("Gray Cast Matrix 3×3"), QStringLiteral("gray"));
        axisCombo = new NoWheelComboBox(calPage);
        axisCombo->addItem(QStringLiteral("Density/Gamma ↔ Warmth (Blue–Yellow)"), 0);
        axisCombo->addItem(QStringLiteral("Density/Gamma ↔ Tint (Green–Magenta)"), 1);
        axisCombo->addItem(QStringLiteral("Red–Cyan ↔ Blue–Yellow"), 2);
        axisCombo->addItem(QStringLiteral("Contrast ↔ Saturation"), 3);
        stepCombo = new NoWheelComboBox(calPage);
        stepCombo->addItem(QStringLiteral("Fine"), 0);
        stepCombo->addItem(QStringLiteral("Coarse"), 1);
        verifyCheck = new QCheckBox(QStringLiteral("Verify current profile"), calPage);
        verifyCheck->setFocusPolicy(Qt::NoFocus);
        verifyCheck->setToolTip(QStringLiteral("Generate a verification card with the active profile applied once (no double correction)"));
        pickTileCombo = new NoWheelComboBox(calPage);
        pickTileCombo->addItem(QStringLiteral("Pick winning tile…"), -1);
        applyTileBtn = new QPushButton(QStringLiteral("Apply to Profile"), calPage);
        applyTileBtn->setObjectName(QStringLiteral("overwriteButton"));
        applyTileBtn->setFocusPolicy(Qt::NoFocus);
        applyTileBtn->setCursor(Qt::PointingHandCursor);
        targetForm->addRow(QStringLiteral("Target"), targetTypeCombo);
        targetForm->addRow(QStringLiteral("Axis X / Y"), axisCombo);
        targetForm->addRow(QStringLiteral("Step"), stepCombo);
        targetForm->addRow(QString(), verifyCheck);
        targetForm->addRow(QStringLiteral("Pick winning tile"), pickTileCombo);
        targetForm->addRow(QString(), applyTileBtn);
        calLay->addLayout(targetForm);
        auto* targetActions = new QHBoxLayout;
        targetActions->setContentsMargins(0, 0, 0, 0);
        targetActions->setSpacing(8);
        printTargetBtn = new QPushButton(QStringLiteral("Print Target"), calPage);
        printTargetBtn->setObjectName(QStringLiteral("exportAsButton"));
        printTargetBtn->setMinimumHeight(32);
        printTargetBtn->setFocusPolicy(Qt::NoFocus);
        printTargetBtn->setCursor(Qt::PointingHandCursor);
        saveTargetBtn = new QPushButton(QStringLiteral("Save Target PNG"), calPage);
        saveTargetBtn->setObjectName(QStringLiteral("overwriteButton"));
        saveTargetBtn->setMinimumHeight(32);
        saveTargetBtn->setFocusPolicy(Qt::NoFocus);
        saveTargetBtn->setCursor(Qt::PointingHandCursor);
        targetActions->addWidget(printTargetBtn, 0);
        targetActions->addWidget(saveTargetBtn, 0);
        targetActions->addStretch(1);
        calLay->addLayout(targetActions);
        auto* memo = new QLabel(QStringLiteral("• Turn off Night Color / blue-light filter on the ThinkPad.\n"
                                               "• Judge the dry print in neutral daylight (1–2 min after output)."), calPage);
        memo->setObjectName(QStringLiteral("printMemoLabel"));
        memo->setWordWrap(true);
        calLay->addWidget(memo);
        calLay->addStretch(1);
        calScroll->setWidget(calPage);
        tabs->addTab(calScroll, QStringLiteral("CALIBRATE"));

        // ---- wiring ----
        // Profile combos
        QObject::connect(profileCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int idx) { if (!syncing) loadProfileIndex(idx); });
        QObject::connect(calProfileCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int idx) { if (!syncing) loadProfileIndex(idx); });

        // Preview switches
        QObject::connect(applyCalCheck, &QCheckBox::toggled, q, [this](bool) { schedulePreview(); });
        QObject::connect(softProofCheck, &QCheckBox::toggled, q, [this](bool) { schedulePreview(); });
        QObject::connect(targetPreviewCheck, &QCheckBox::toggled, q, [this](bool) {
            targetPreviewCacheKey.clear();
            schedulePreview();
        });
        QObject::connect(resetOffsetBtn, &QPushButton::clicked, q, [this]() {
            cropOffset = QPointF(0.0, 0.0);
            cropZoom = 1.0;
            if (preview) {
                preview->setCropOffset(cropOffset);
                preview->setCropZoom(cropZoom);
            }
            updatePreviewNow();
        });

        // Layout/media/backend
        QObject::connect(mediaCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int) {
                             saveStoreNow();
                             refreshProfileCombos();
                             autoSelectProfile();
                             repopulatePickCombo();
                             schedulePreview();
                         });
        QObject::connect(layoutCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int) {
                             cropOffset = QPointF(0, 0);
                             cropZoom = 1.0;
                             if (preview) {
                                 preview->setCropOffset(cropOffset);
                                 preview->setCropZoom(cropZoom);
                             }
                             schedulePreview();
                         });
        QObject::connect(modelCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int) { saveStoreNow(); autoSelectProfile(); repopulatePickCombo(); });
        QObject::connect(backendCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q,
                         [this](int) {
                             saveStoreNow();
                             updatePrinterUi();
                             autoSelectProfile();
                             repopulatePickCombo();
                             updateTargetIndicator();
                         });
        QObject::connect(refreshBtn, &QPushButton::clicked, q, [this]() {
            refreshPrinters();
            refreshCups();
            if (statusLabel) {
                if (detected.isEmpty())
                    statusLabel->setText(QStringLiteral("USB scan: no Canon SELPHY detected (libusb context released)."));
                else if (hasOpenErrors())
                    statusLabel->setText(QStringLiteral("USB scan completed with permission/USB errors — see PRINTER status above."));
                else
                    statusLabel->setText(QStringLiteral("USB scan complete — %1 device(s) (libusb context released).").arg(detected.size()));
            }
        });
        QObject::connect(printBtn, &QPushButton::clicked, q, [this]() { printCurrent(); });
        QObject::connect(saveBtn, &QPushButton::clicked, q, [this]() {
            saveStoreNow();
            QString err;
            const QImage canvas = makeFinalCanvas(&err);
            if (canvas.isNull()) {
                QMessageBox::warning(q, QStringLiteral("Save .raw / .png"), err);
                return;
            }
            if (!saveCanvasToDisk(canvas, true, &err) && !err.isEmpty())
                QMessageBox::warning(q, QStringLiteral("Save .raw / .png"), err);
        });

        // Profile management
        QObject::connect(newBtn, &QPushButton::clicked, q, [this]() {
            bool ok = false;
            const QString def = QStringLiteral("%1 · %2").arg(modelString(), mediaName());
            const QString name = QInputDialog::getText(q, QStringLiteral("New Profile"),
                                                       QStringLiteral("Profile name:"), QLineEdit::Normal, def, &ok);
            if (!ok || name.trimmed().isEmpty())
                return;
            cf::PrintProfile p;
            p.name = name.trimmed();
            while (store.indexOfName(p.name) >= 0)
                p.name += QStringLiteral(" *");
            p.printerModel = modelString();
            p.backend = backendKey();
            p.mediaName = mediaName();
            store.profiles().append(p);
            profileDirty = true;
            saveStoreNow();
            loadProfileIndex(store.indexOfName(p.name) + 1);
        });
        QObject::connect(dupBtn, &QPushButton::clicked, q, [this]() {
            ensureProfilePersisted();
            const int idx = store.indexOfName(profile.name);
            if (idx >= 0 && store.duplicate(idx)) {
                profileDirty = false;
                const int n = store.profiles().size() - 1;
                loadProfileIndex(n + 1);
            }
        });
        QObject::connect(renameBtn, &QPushButton::clicked, q, [this]() {
            ensureProfilePersisted();
            const int idx = store.indexOfName(profile.name);
            if (idx < 0)
                return;
            bool ok = false;
            const QString name = QInputDialog::getText(q, QStringLiteral("Rename Profile"),
                                                       QStringLiteral("New name:"), QLineEdit::Normal, profile.name, &ok);
            if (!ok || name.trimmed().isEmpty())
                return;
            if (store.rename(idx, name.trimmed())) {
                profile.name = name.trimmed();
                refreshProfileCombos(profile.name);
                syncProfileControls();
                profileDirty = false;
            }
        });
        QObject::connect(deleteBtn, &QPushButton::clicked, q, [this]() {
            if (!profilePersisted)
                return;
            const int idx = store.indexOfName(profile.name);
            if (idx < 0)
                return;
            if (QMessageBox::question(q, QStringLiteral("Delete Profile"),
                                      QStringLiteral("Delete profile “%1”?").arg(profile.name)) != QMessageBox::Yes)
                return;
            store.remove(idx);
            profileDirty = false;
            profilePersisted = false;
            loadProfileIndex(0);
            autoSelectProfile();
        });
        QObject::connect(resetBtn, &QPushButton::clicked, q, [this]() {
            if (profilePersisted) {
                const int idx = store.indexOfName(profile.name);
                if (idx >= 0) {
                    store.reset(idx);
                    profile.resetTone();
                    profileDirty = false;
                    syncProfileControls();
                    updateTargetIndicator();
                    schedulePreview();
                }
            } else {
                profile.resetTone();
                syncProfileControls();
                schedulePreview();
            }
        });
        QObject::connect(exportBtn, &QPushButton::clicked, q, [this]() {
            ensureProfilePersisted();
            const int idx = store.indexOfName(profile.name);
            if (idx < 0)
                return;
            QString def = profile.name;
            def.replace(QLatin1Char(' '), QLatin1Char('_'));
            const QString path = QFileDialog::getSaveFileName(
                q, QStringLiteral("Export Profile"), QDir::home().filePath(def + QStringLiteral(".json")),
                QStringLiteral("Cutting Floor profile (*.json)"));
            if (path.isEmpty())
                return;
            QString err;
            if (!store.exportProfile(idx, path, &err))
                QMessageBox::warning(q, QStringLiteral("Export Profile"), err);
            else if (statusLabel)
                statusLabel->setText(QStringLiteral("Exported profile to %1").arg(QFileInfo(path).fileName()));
        });
        QObject::connect(importBtn, &QPushButton::clicked, q, [this]() {
            const QString path = QFileDialog::getOpenFileName(
                q, QStringLiteral("Import Profile"), QDir::homePath(),
                QStringLiteral("Cutting Floor profile (*.json);;All files (*)"));
            if (path.isEmpty())
                return;
            cf::PrintProfile imported;
            QString err;
            if (!store.importProfile(path, &imported, &err)) {
                QMessageBox::warning(q, QStringLiteral("Import Profile"), err);
                return;
            }
            profileDirty = false;
            refreshProfileCombos(imported.name);
            const int idx = store.indexOfName(imported.name);
            loadProfileIndex(idx >= 0 ? idx + 1 : 0);
            if (statusLabel)
                statusLabel->setText(QStringLiteral("Imported profile “%1”.").arg(imported.name));
        });
        QObject::connect(noteEdit, &QLineEdit::editingFinished, q, [this]() {
            if (syncing)
                return;
            profile.note = noteEdit->text();
            onProfileEdited();
        });

        // ICC
        QObject::connect(iccBrowse, &QPushButton::clicked, q, [this]() {
            const QString path = QFileDialog::getOpenFileName(
                q, QStringLiteral("Choose ICC Profile"), QDir::homePath(),
                QStringLiteral("ICC profiles (*.icc *.icm);;All files (*)"));
            if (path.isEmpty())
                return;
            ensureProfilePersisted();
            const QString adopted = store.adoptIcc(path, profile.name);
            profile.iccPath = adopted.isEmpty() ? path : adopted;
            onProfileEdited();
            syncProfileControls();
        });
        QObject::connect(iccClear, &QPushButton::clicked, q, [this]() {
            profile.iccPath.clear();
            onProfileEdited();
            syncProfileControls();
        });
        QObject::connect(intentCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q, [this](int idx) {
            if (syncing)
                return;
            profile.renderingIntent = std::clamp(idx, 0, 1);
            onProfileEdited();
        });
        QObject::connect(bpcCheck, &QCheckBox::toggled, q, [this](bool on) {
            if (syncing)
                return;
            profile.blackPointCompensation = on;
            onProfileEdited();
        });

        // Target controls
        QObject::connect(targetTypeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q, [this](int) {
            repopulatePickCombo();
            updateTargetIndicator();
            targetPreviewCacheKey.clear();
            schedulePreview();
        });
        QObject::connect(axisCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q, [this](int) {
            repopulatePickCombo();
            targetPreviewCacheKey.clear();
            schedulePreview();
        });
        QObject::connect(stepCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q, [this](int) {
            repopulatePickCombo();
            targetPreviewCacheKey.clear();
            schedulePreview();
        });
        QObject::connect(verifyCheck, &QCheckBox::toggled, q, [this](bool) {
            repopulatePickCombo();
            updateTargetIndicator();
            targetPreviewCacheKey.clear();
            schedulePreview();
        });
        QObject::connect(pickTileCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), q, [this](int idx) {
            if (syncing || idx <= 0)
                return;
            const int tileIndex = pickTileCombo->itemData(idx).toInt();
            if (tileIndex >= 0)
                applyPickedTile(tileIndex);
        });
        QObject::connect(applyTileBtn, &QPushButton::clicked, q, [this]() {
            const int idx = pickTileCombo ? pickTileCombo->currentIndex() : 0;
            if (idx <= 0) {
                if (statusLabel)
                    statusLabel->setText(QStringLiteral("Pick a winning tile first (A1..C4)."));
                return;
            }
            const int tileIndex = pickTileCombo->itemData(idx).toInt();
            if (tileIndex >= 0)
                applyPickedTile(tileIndex);
        });
        QObject::connect(printTargetBtn, &QPushButton::clicked, q, [this]() { printTarget(); });
        QObject::connect(saveTargetBtn, &QPushButton::clicked, q, [this]() { saveTargetPng(); });

        // Keep every right-panel combo shrinkable so the 30% panel never
        // develops a horizontal scrollbar or clips value labels.
        for (QComboBox* c : q->findChildren<QComboBox*>()) {
            c->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            c->setMinimumContentsLength(6);
            c->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            c->setMinimumWidth(0);
            if (QAbstractItemView* view = c->view()) {
                view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
                cf::touch::enableTouchScroll(view, Qt::Vertical);
                cf::touch::setTouchScrollDragStart(view, 10);
            }
        }
        for (QLabel* l : {targetIndicator, backendHint, profileKeyLabel, cropHint}) {
            if (l)
                l->setMinimumWidth(0);
        }
        if (targetIndicator)
            targetIndicator->setWordWrap(true);
    }

    QString printKeyString() const
    {
        return QStringLiteral("Profile key: %1").arg(profileKeyString());
    }
};

PrintDialog::PrintDialog(const QString& sourcePath, const cf::EditParams& editParams, QWidget* parent)
    : QDialog(parent)
    , d(new Impl(this, sourcePath, editParams))
{
    d->buildUi();
    // Initialize controls from defaults, then query USB (context is created and
    // destroyed inside detectPrinters; no handle stays open).
    d->refreshCups();
    d->refreshPrinters();
    d->repopulatePickCombo();
    d->updateTargetIndicator();
    d->updatePreviewNow();
    if (!d->loadError.isEmpty()) {
        d->statusLabel->setText(d->loadError);
        if (d->printBtn)
            d->printBtn->setEnabled(false);
        if (d->saveBtn)
            d->saveBtn->setEnabled(false);
    }
    d->syncing = false;
    // Repopulate pick combo after profile auto-selection has settled.
    d->repopulatePickCombo();
    d->syncProfileControls();
    d->updateTargetIndicator();
}

PrintDialog::~PrintDialog()
{
    d.reset();
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}
