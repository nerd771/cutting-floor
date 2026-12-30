// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/editparams.h"

#include <QDialog>
#include <memory>

// Black Cutting Floor Print dialog: canvas preview (Borderless Fill drag /
// Fit with Border / calibration / soft proof / target preview) and right-side
// PRINT / CALIBRATE tabs for Canon SELPHY CP-200/CP740 Direct USB, CUPS or
// Dry Run, plus one-sheet color calibration and profile management.
class PrintDialog : public QDialog {
    Q_OBJECT
public:
    PrintDialog(const QString& sourcePath, const cf::EditParams& editParams,
                QWidget* parent = nullptr);
    ~PrintDialog() override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
