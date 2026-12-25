// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Where and when a short stretch of a recording moves, for `check`'s impact hints (core/ExportCheck.h): about 6 times a
// second a picture on a small gray copy against the one about 1/12 s before. Over so short a step a slow camera barely moves the
// background, so what changes is mostly the figure: its box. Cached per file and range in CacheLocation/motion.
// Blocking, safe to call from several threads.

#include <QRectF>
#include <QSize>
#include <QString>
#include <QVector>

#include <atomic>
#include <optional>

namespace MotionScan {

inline constexpr double kMaxSeconds = 20; // longer ranges are not looked at (long takes, talking heads)

inline constexpr double kBin = 0.5; // s: the moving cells are kept per stretch of this length

struct Result {
    QSize source;           // the source picture, upright
    double from = 0;        // seconds in the file of the first value
    double step = 0;        // seconds per value (pair of pictures)
    QVector<float> moving;  // per pair: part of it that changed (0..1); 0 at a cut
    // Changed pixels per cell (cells.width() x cells.height()), summed per kBin from `from`, and the pictures compared
    QSize cells;
    QVector<QVector<int>> bins;
    QVector<int> pairs;
    // Box of the areas moving between these seconds of the file, fractions of the upright picture; null = nothing moves
    QRectF figure(double fromS, double toS) const;
};

// nullopt: the file cannot be read, the range is longer than kMaxSeconds, or `cancel` turned true (nothing is cached then)
std::optional<Result> scan(const QString& file, double from, double to, const std::atomic<bool>* cancel = nullptr);

} // namespace MotionScan
