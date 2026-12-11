// SPDX-License-Identifier: AGPL-3.0-only
// Scopes of the Color page: computation on known images (histogram/waveform/parade/vectorscope values),
// downsampling, pixel formats, trace images, and the panel (worker thread, newest frame wins, type switch, offscreen).
// SCOPES_DUMP=dir saves the panel grabs as PNG for a visual check.

#include "check.h"

#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "app/Theme.h"
#include "core/I18n.h"
#include "engine/Engine.h"
#include "ui/Scopes.h"
#include "ui/ScopesPanel.h"

#include <QApplication>
#include <QComboBox>
#include <QElapsedTimer>
#include <QImage>
#include <QMouseEvent>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <QWheelEvent>
#include <clocale>
#include <cmath>

namespace {

using Scopes::Type;

QImage solid(int w, int h, QColor c, QImage::Format f = QImage::Format_RGBA8888)
{
    QImage img(w, h, f);
    img.fill(c);
    return img;
}

void testSolid()
{
    // Mid grey 1920x1080 -> 480x270 samples, everything in bin 128, vectorscope centre
    const Scopes::Data d = Scopes::compute(solid(1920, 1080, QColor(128, 128, 128)));
    CHECK_EQ(d.columns, 480);
    CHECK_EQ(d.rows, 270);
    CHECK_EQ(d.samples, 480 * 270);
    for (int ch = 0; ch < 4; ++ch) CHECK_EQ(d.hist[ch][128], quint32(d.samples));
    CHECK_EQ(d.hist[0][127] + d.hist[0][129], 0u);
    bool wave = true;
    for (int x = 0; x < d.columns; ++x)
        wave = wave && d.wave(x, 128) == quint32(d.rows) && d.parade(0, x, 128) == quint32(d.rows)
               && d.parade(2, x, 128) == quint32(d.rows);
    CHECK(wave);
    double cb, cr;
    Scopes::chroma(0.5, 0.5, 0.5, &cb, &cr);
    CHECK(std::abs(cb) < 1e-9 && std::abs(cr) < 1e-9);
    CHECK_EQ(d.vec(Scopes::vectorCell(0, 0)), quint32(d.samples));

    // Pure red: luma 54 (0.2126 * 255), R at 255, G/B at 0, vectorscope top left (red target direction)
    CHECK_EQ(Scopes::luma(255, 0, 0), 54);
    CHECK_EQ(Scopes::luma(255, 255, 255), 255);
    CHECK_EQ(Scopes::luma(0, 0, 0), 0);
    const Scopes::Data r = Scopes::compute(solid(320, 180, QColor(255, 0, 0)));
    CHECK_EQ(r.columns, 320);
    CHECK_EQ(r.rows, 180);
    CHECK_EQ(r.hist[0][255], quint32(r.samples));
    CHECK_EQ(r.hist[1][0], quint32(r.samples));
    CHECK_EQ(r.hist[2][0], quint32(r.samples));
    CHECK_EQ(r.hist[3][54], quint32(r.samples));
    CHECK_EQ(r.wave(10, 54), quint32(r.rows));
    CHECK_EQ(r.parade(0, 10, 255), quint32(r.rows));
    CHECK_EQ(r.parade(1, 10, 0), quint32(r.rows));
    Scopes::chroma(1, 0, 0, &cb, &cr);
    const QPoint red = Scopes::vectorCell(cb, cr);
    CHECK_EQ(r.vec(red), quint32(r.samples));
    CHECK(red.x() < Scopes::kVectorSize / 2 && red.y() < 8); // left of centre, at the top edge
    // Blue lies right (Cb > 0), green bottom left
    Scopes::chroma(0, 0, 1, &cb, &cr);
    CHECK(Scopes::vectorCell(cb, cr).x() > 240);
    Scopes::chroma(0, 1, 0, &cb, &cr);
    CHECK(Scopes::vectorCell(cb, cr).x() < 128 && Scopes::vectorCell(cb, cr).y() > 200);
}

void testPatterns()
{
    // Horizontal ramp 0..255: column x has its whole column at level x (waveform and every parade channel)
    QImage ramp(256, 64, QImage::Format_RGB32);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 256; ++x) ramp.setPixel(x, y, qRgb(x, x, x));
    const Scopes::Data d = Scopes::compute(ramp);
    CHECK_EQ(d.columns, 256);
    bool ok = true;
    for (int x = 0; x < 256; ++x) ok = ok && d.wave(x, x) == 64u && d.parade(1, x, x) == 64u;
    CHECK(ok);
    for (int i = 0; i < 256; ++i) ok = ok && d.hist[3][i] == 64u;
    CHECK(ok); // flat histogram

    // Top half black, bottom half white: each column split 50/50 between 0 and 255
    QImage split = solid(200, 100, Qt::black, QImage::Format_RGB32);
    for (int y = 50; y < 100; ++y)
        for (int x = 0; x < 200; ++x) split.setPixel(x, y, qRgb(255, 255, 255));
    const Scopes::Data s = Scopes::compute(split);
    CHECK_EQ(s.wave(0, 0), 50u);
    CHECK_EQ(s.wave(199, 255), 50u);
    CHECK_EQ(s.wave(100, 128), 0u);
    CHECK_EQ(s.hist[3][0], 10000u);
    CHECK_EQ(s.hist[3][255], 10000u);

    // 75 % colour bars hit the vectorscope targets of the panel
    const QColor bars[] = {QColor(191, 0, 0), QColor(191, 0, 191), QColor(0, 0, 191),
                           QColor(0, 191, 191), QColor(0, 191, 0), QColor(191, 191, 0)};
    QImage strip(6 * 10, 10, QImage::Format_RGBA8888);
    for (int i = 0; i < 6; ++i)
        for (int y = 0; y < 10; ++y)
            for (int x = 0; x < 10; ++x) strip.setPixelColor(i * 10 + x, y, bars[i]);
    const Scopes::Data b = Scopes::compute(strip);
    for (const QColor& c : bars) {
        double cb, cr;
        Scopes::chroma(c.redF(), c.greenF(), c.blueF(), &cb, &cr);
        const QPoint at = Scopes::vectorCell(cb, cr);
        // integer luma may move the hit by one cell
        quint32 near = 0;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) near += b.vec(at + QPoint(dx, dy));
        CHECK_EQ(near, 100u);
    }
}

void testFormatsAndDownsampling()
{
    // Same picture in different formats -> same result (grey/indexed formats are converted)
    QImage src(300, 200, QImage::Format_RGB32);
    for (int y = 0; y < 200; ++y)
        for (int x = 0; x < 300; ++x) src.setPixel(x, y, qRgb(x % 256, y, (x * 7 + y) % 256));
    const Scopes::Data a = Scopes::compute(src);
    const Scopes::Data b = Scopes::compute(src.convertToFormat(QImage::Format_RGBA8888));
    const Scopes::Data c = Scopes::compute(src.convertToFormat(QImage::Format_RGB888));
    CHECK(a.luma == b.luma && a.vector == b.vector && a.hist == b.hist);
    CHECK(a.luma == c.luma && a.rgb == c.rgb);
    const Scopes::Data g = Scopes::compute(solid(64, 64, QColor(77, 77, 77), QImage::Format_Grayscale8));
    CHECK_EQ(g.hist[3][77], quint32(g.samples));

    // Downsampling: point sampling every n-th pixel, sizes rounded up
    const Scopes::Data d = Scopes::compute(solid(1000, 700, Qt::white), 480, 270);
    CHECK_EQ(d.columns, 334); // step 3
    CHECK_EQ(d.rows, 234);    // step 3
    const Scopes::Data e = Scopes::compute(solid(100, 50, Qt::white), 480, 270);
    CHECK_EQ(e.columns, 100);
    CHECK_EQ(e.rows, 50);
    CHECK(Scopes::compute(QImage()).isEmpty());

    // A full HD frame stays cheap (budget is generous for slow CI machines)
    QImage big(1920, 1080, QImage::Format_RGBA8888);
    big.fill(QColor(30, 90, 200));
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < 10; ++i) Scopes::compute(big);
    CHECK(t.elapsed() < 10 * 50);
}

void testTraces()
{
    const Scopes::Data d = Scopes::compute(solid(100, 40, QColor(128, 128, 128)));
    const QImage w = Scopes::trace(d, Type::Waveform);
    CHECK_EQ(w.size(), QSize(100, Scopes::kLevels));
    CHECK_EQ(qAlpha(w.pixel(5, 255 - 128)), 255); // level 128, bottom row = level 0
    CHECK_EQ(qAlpha(w.pixel(5, 255 - 129)), 0);
    CHECK_EQ(qAlpha(w.pixel(5, 255)), 0);
    CHECK_EQ(QColor(w.pixel(5, 127)).rgb(), Theme::scopeTrace.rgb());
    const QImage p = Scopes::trace(d, Type::Parade);
    CHECK_EQ(p.size(), QSize(300, Scopes::kLevels));
    CHECK_EQ(QColor(p.pixel(5, 127)).rgb(), Theme::scopeRed.rgb());
    CHECK_EQ(QColor(p.pixel(105, 127)).rgb(), Theme::scopeGreen.rgb());
    CHECK_EQ(QColor(p.pixel(205, 127)).rgb(), Theme::scopeBlue.rgb());
    const QImage v = Scopes::trace(d, Type::Vectorscope);
    CHECK_EQ(v.size(), QSize(Scopes::kVectorSize, Scopes::kVectorSize));
    const QPoint centre = Scopes::vectorCell(0, 0);
    CHECK_EQ(qAlpha(v.pixel(centre)), 255);
    CHECK_EQ(qAlpha(v.pixel(10, 10)), 0);
    CHECK(Scopes::trace(d, Type::Histogram).isNull());
    CHECK(Scopes::trace(Scopes::Data(), Type::Waveform).isNull());

    CHECK_EQ(Scopes::intensity(0, 100), 0.0);
    CHECK(Scopes::intensity(1, 100) > 0.2);
    CHECK(Scopes::intensity(1, 100) < Scopes::intensity(10, 100));
    CHECK_EQ(Scopes::intensity(1000, 100), 1.0);
}

bool waitFor(ScopesPanel& panel, int ms = 3000)
{
    QSignalSpy spy(&panel, &ScopesPanel::analysed);
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        if (!spy.isEmpty() && !panel.busy()) {
            // let a pending re-analysis finish too
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
            if (!panel.busy()) return true;
        }
        spy.wait(50);
    }
    return false;
}

// In a real MainWindow the engine may send its own preview frame at any time, and the newest frame wins: feed the test
// frame until its analysis is the one shown (under load an engine frame can land right after ours)
bool showsHist(ScopesPanel& panel, const QImage& frame, int channel, int level, int ms = 15000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        panel.setFrame(frame);
        if (waitFor(panel) && panel.data().samples > 0
            && panel.data().hist[channel][level] == quint32(panel.data().samples))
            return true;
    }
    return false;
}

void testPanel()
{
    const QString dump = qEnvironmentVariable("SCOPES_DUMP");
    ScopesPanel panel;
    panel.setType(Type::Waveform);
    panel.resize(480, 300);

    // Hidden: frames are only remembered
    panel.setFrame(solid(320, 180, QColor(255, 0, 0)));
    QCoreApplication::processEvents();
    CHECK(!panel.busy());
    CHECK(panel.data().isEmpty());

    // Shown: the remembered frame is analysed on the worker thread
    panel.show();
    CHECK(waitFor(panel));
    CHECK_EQ(panel.data().hist[0][255], quint32(panel.data().samples));

    // Many frames in a row (playback): newest frame wins, nothing piles up
    for (int i = 0; i < 60; ++i) panel.setFrame(solid(320, 180, QColor(i, i, i)));
    CHECK(waitFor(panel));
    CHECK_EQ(panel.data().hist[3][59], quint32(panel.data().samples));

    // A test picture: ramp + colour bars, all four scopes draw something besides the background
    QImage pic(640, 360, QImage::Format_RGBA8888);
    for (int y = 0; y < 360; ++y)
        for (int x = 0; x < 640; ++x) {
            const int v = x * 255 / 639;
            pic.setPixelColor(x, y, y < 180 ? QColor(v, v, v) : QColor::fromHsv(x * 359 / 639, 200, 200));
        }
    panel.setFrame(pic);
    CHECK(waitFor(panel));
    auto busyPixels = [](const QImage& img) {
        int n = 0;
        const QRgb bg = Theme::viewerBg.rgb();
        for (int y = 40; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x) n += QColor(img.pixel(x, y)).rgb() != bg;
        return n;
    };
    const Type types[] = {Type::Waveform, Type::Parade, Type::Vectorscope, Type::Histogram, Type::Overlay};
    const char* names[] = {"waveform", "parade", "vectorscope", "histogram", "overlay"};
    for (int i = 0; i < 5; ++i) {
        panel.setType(types[i]);
        if (types[i] != Type::Waveform) CHECK(waitFor(panel));
        CHECK(panel.type() == types[i]);
        const QImage g = panel.grab().toImage();
        CHECK(busyPixels(g) > 500);
        if (!dump.isEmpty()) g.save(QDir(dump).filePath(QString("scope-%1.png").arg(names[i])));
    }
    // Combo box follows and switches the type
    auto* combo = panel.findChild<QComboBox*>();
    if (CHECK(combo)) {
        CHECK_EQ(combo->count(), 5);
        combo->setCurrentIndex(0);
        CHECK(panel.type() == Type::Waveform);
    }
}

void sendWheel(QWidget* w, const QPointF& pos, int angleY)
{
    QWheelEvent ev(pos, w->mapToGlobal(pos), QPoint(), QPoint(0, angleY), Qt::NoButton, Qt::NoModifier,
                   Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(w, &ev);
}

void sendDrag(QWidget* w, const QPointF& from, const QPointF& to)
{
    QMouseEvent press(QEvent::MouseButtonPress, from, w->mapToGlobal(from), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent move(QEvent::MouseMove, to, w->mapToGlobal(to), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, to, w->mapToGlobal(to), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(w, &press);
    QCoreApplication::sendEvent(w, &move);
    QCoreApplication::sendEvent(w, &release);
}

void sendDoubleClick(QWidget* w, const QPointF& pos)
{
    QMouseEvent dbl(QEvent::MouseButtonDblClick, pos, w->mapToGlobal(pos), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(w, &dbl);
}

void testZoomAndGraticule()
{
    // 1. Graticule ticks at 1x and 2x (bottom half, middle, top half) and 4x
    auto majorLevels = [](double lo, double hi) {
        QVector<int> out;
        for (const Scopes::GraticuleTick& t : Scopes::graticuleTicks(lo, hi))
            if (t.major) out << t.level;
        return out;
    };
    CHECK_EQ(majorLevels(0.0, 1.0), (QVector<int>{0, 256, 512, 768, 1023}));
    CHECK_EQ(majorLevels(0.0, 0.5), (QVector<int>{0, 128, 256, 384, 512}));
    CHECK_EQ(majorLevels(0.25, 0.75), (QVector<int>{256, 384, 512, 640, 768}));
    CHECK_EQ(majorLevels(0.5, 1.0), (QVector<int>{512, 640, 768, 896, 1023}));
    CHECK_EQ(majorLevels(0.0, 0.25), (QVector<int>{0, 64, 128, 192, 256}));

    ScopesPanel panel;
    panel.resize(520, 360);
    panel.show();
    QCoreApplication::processEvents();
    QWidget* view = panel.viewWidget();
    if (!CHECK(view)) return;

    // 2. Waveform: vertical zoom around cursor, full width kept, pan, limits 1..8, double-click reset
    panel.setType(Type::Waveform);
    CHECK_EQ(panel.zoom(), 1.0);
    CHECK(panel.zoomIndicatorText().isEmpty());
    const QPointF waveCursor(view->width() * 0.4, view->height() * 0.72);
    const QPointF waveBefore = panel.valueAt(waveCursor);
    sendWheel(view, waveCursor, 120);
    CHECK(panel.zoom() > 1.0 && panel.zoom() < 8.0);
    CHECK(!panel.zoomIndicatorText().isEmpty());
    const QPointF waveAfter = panel.valueAt(waveCursor);
    CHECK(std::abs(waveAfter.y() - waveBefore.y()) < 1e-4); // value under cursor stayed under cursor
    CHECK_EQ(panel.visibleNormRect().x(), 0.0);
    CHECK_EQ(panel.visibleNormRect().width(), 1.0); // full picture width stays visible

    // Pan vertically while zoomed
    const double yMinBeforePan = panel.visibleNormRect().y();
    sendDrag(view, QPointF(view->width() * 0.5, view->height() * 0.4), QPointF(view->width() * 0.5, view->height() * 0.65));
    CHECK(panel.visibleNormRect().y() > yMinBeforePan);

    // Limits 1x..8x
    for (int i = 0; i < 40; ++i) sendWheel(view, waveCursor, 120);
    CHECK(std::abs(panel.zoom() - Scopes::kMaxZoom) < 1e-6);
    for (int i = 0; i < 60; ++i) sendWheel(view, waveCursor, -120);
    CHECK(std::abs(panel.zoom() - Scopes::kMinZoom) < 1e-6);
    CHECK(panel.zoomIndicatorText().isEmpty());

    // Graticule labels at 2x on shadows (0..0.5)
    panel.setZoom(2.0, 0.5, 0.25);
    CHECK_EQ(panel.zoomIndicatorText(), QString("x2") + I18n::decimalPoint() + "0");
    const QVector<int> labels2x = panel.graticuleLabels();
    CHECK_EQ(labels2x, (QVector<int>{0, 128, 256, 384, 512}));

    // Double click resets zoom
    sendDoubleClick(view, waveCursor);
    CHECK_EQ(panel.zoom(), 1.0);
    CHECK_EQ(panel.visibleNormRect(), QRectF(0, 0, 1, 1));
    CHECK(panel.zoomIndicatorText().isEmpty());

    // 3. Parade: vertical zoom only, full width kept
    panel.setType(Type::Parade);
    const QPointF paradeCursor(view->width() * 0.6, view->height() * 0.35);
    const QPointF paradeBefore = panel.valueAt(paradeCursor);
    sendWheel(view, paradeCursor, 240);
    CHECK(panel.zoom() > 1.0);
    CHECK(std::abs(panel.valueAt(paradeCursor).y() - paradeBefore.y()) < 1e-4);
    CHECK_EQ(panel.visibleNormRect().width(), 1.0);

    // 4. Vectorscope: 2D zoom around cursor; center stays neutral when zooming at center
    panel.setType(Type::Vectorscope);
    CHECK_EQ(panel.zoom(), 1.0); // per-scope-type zoom: Parade's zoom did not carry over
    const QPointF vecCenter(view->width() * 0.5, view->height() * 0.5);
    const QPointF neutralBefore = panel.valueAt(vecCenter);
    CHECK(std::abs(neutralBefore.x()) < 1e-2 && std::abs(neutralBefore.y()) < 1e-2);
    sendWheel(view, vecCenter, 240);
    const QPointF neutralAfter = panel.valueAt(vecCenter);
    CHECK(std::abs(neutralAfter.x() - neutralBefore.x()) < 1e-4);
    CHECK(std::abs(neutralAfter.y() - neutralBefore.y()) < 1e-4);

    // Off-center cursor zoom keeps the chroma point under the cursor
    panel.resetZoom();
    const QPointF skinPos(view->width() * 0.5 - 30.0, view->height() * 0.5 - 40.0);
    const QPointF chromaBefore = panel.valueAt(skinPos);
    sendWheel(view, skinPos, 240);
    const QPointF chromaAfter = panel.valueAt(skinPos);
    CHECK(std::abs(chromaAfter.x() - chromaBefore.x()) < 1e-4);
    CHECK(std::abs(chromaAfter.y() - chromaBefore.y()) < 1e-4);
    CHECK(panel.visibleNormRect().width() < 1.0 && panel.visibleNormRect().height() < 1.0);

    // Vectorscope drag pans in both axes
    const QRectF vecBeforePan = panel.visibleNormRect();
    sendDrag(view, vecCenter, vecCenter + QPointF(30, 25));
    const QRectF vecAfterPan = panel.visibleNormRect();
    CHECK(vecAfterPan.x() != vecBeforePan.x() && vecAfterPan.y() != vecBeforePan.y());
    sendDoubleClick(view, vecCenter);
    CHECK_EQ(panel.zoom(), 1.0);

    // 5. Histogram: horizontal zoom around cursor, graticule follows visible range
    panel.setType(Type::Histogram);
    const QPointF histCursor(view->width() * 0.3, view->height() * 0.5);
    const QPointF histBefore = panel.valueAt(histCursor);
    sendWheel(view, histCursor, 240);
    CHECK(panel.zoom() > 1.0);
    CHECK(std::abs(panel.valueAt(histCursor).x() - histBefore.x()) < 1e-4);
    CHECK_EQ(panel.visibleNormRect().y(), 0.0);
    CHECK_EQ(panel.visibleNormRect().height(), 1.0);
    panel.setZoom(2.0, 0.75, 0.5);
    CHECK_EQ(panel.graticuleLabels(), (QVector<int>{512, 640, 768, 896, 1023}));

    // 6. Per-type persistence in session, not saved across instances
    panel.setType(Type::Parade);
    CHECK(panel.zoom() > 1.0); // Parade kept its zoom while we worked on Vectorscope & Histogram
    ScopesPanel fresh;
    fresh.setType(Type::Parade);
    CHECK_EQ(fresh.zoom(), 1.0); // not saved in QSettings
}

void testHighResAnalysis()
{
    // 1. analysisSizeFor scales with view size and zoom, capped for playback speed
    const Scopes::AnalysisSize smallW = Scopes::analysisSizeFor(Type::Waveform, {400, 260}, 1.0);
    CHECK_EQ(smallW.maxColumns, 480);
    CHECK_EQ(smallW.maxRows, 270);
    CHECK_EQ(smallW.vectorSize, 256);

    const Scopes::AnalysisSize bigW = Scopes::analysisSizeFor(Type::Waveform, {1400, 800}, 1.0);
    CHECK_EQ(bigW.maxColumns, Scopes::kMaxAnalysisColumns);
    CHECK_EQ(bigW.maxRows, Scopes::kMaxAnalysisRows);
    // Capped even on a 4K display
    const Scopes::AnalysisSize hugeW = Scopes::analysisSizeFor(Type::Waveform, {3840, 2160}, 1.0);
    CHECK_EQ(hugeW.maxColumns, Scopes::kMaxAnalysisColumns);
    CHECK_EQ(hugeW.maxRows, Scopes::kMaxAnalysisRows);

    const Scopes::AnalysisSize smallV = Scopes::analysisSizeFor(Type::Vectorscope, {260, 260}, 1.0);
    CHECK_EQ(smallV.vectorSize, 256);
    const Scopes::AnalysisSize bigV = Scopes::analysisSizeFor(Type::Vectorscope, {800, 800}, 1.0);
    CHECK_EQ(bigV.vectorSize, Scopes::kMaxVectorSize);
    const Scopes::AnalysisSize zoomedV = Scopes::analysisSizeFor(Type::Vectorscope, {260, 260}, 2.0);
    CHECK_EQ(zoomedV.vectorSize, Scopes::kMaxVectorSize);

    // 2. High-res vectorscope compute + trace produces 512x512 grid with accurate colour placement
    const QImage frame = solid(1920, 1080, QColor(128, 128, 128));
    const Scopes::Data hi = Scopes::compute(frame, 960, 540, 512);
    CHECK_EQ(hi.columns, 960);
    CHECK_EQ(hi.rows, 540);
    CHECK_EQ(hi.vectorSize, 512);
    CHECK_EQ(hi.vec(Scopes::vectorCell(0, 0, 512)), quint32(hi.samples));
    const QImage hiTrace = Scopes::trace(hi, Type::Vectorscope);
    CHECK_EQ(hiTrace.size(), QSize(512, 512));
    CHECK_EQ(qAlpha(hiTrace.pixel(Scopes::vectorCell(0, 0, 512))), 255);

    // Pure red lands at the expected 512x512 vectorCell
    double cb, cr;
    Scopes::chroma(1, 0, 0, &cb, &cr);
    const Scopes::Data hiRed = Scopes::compute(solid(320, 180, QColor(255, 0, 0)), 480, 270, 512);
    CHECK_EQ(hiRed.vec(Scopes::vectorCell(cb, cr, 512)), quint32(hiRed.samples));

    // 3. Panel re-analyses at higher resolution when resized big (and keeps the throttle)
    ScopesPanel panel;
    panel.setType(Type::Waveform);
    panel.resize(420, 280);
    panel.show();
    panel.setFrame(frame);
    CHECK(waitFor(panel));
    CHECK_EQ(panel.data().columns, 480);

    panel.resize(1200, 760);
    QCoreApplication::processEvents();
    CHECK(waitFor(panel));
    CHECK_EQ(panel.data().columns, Scopes::kMaxAnalysisColumns);

    panel.setType(Type::Vectorscope);
    CHECK(waitFor(panel));
    CHECK_EQ(panel.data().vectorSize, Scopes::kMaxVectorSize);

    // 4. Performance check & measurement printout: 1080p at default vs max cap
    QImage grad(1920, 1080, QImage::Format_RGBA8888);
    for (int y = 0; y < 1080; ++y) {
        uchar* p = grad.scanLine(y);
        for (int x = 0; x < 1920; ++x) {
            p[x * 4 + 0] = uchar(x * 255 / 1919);
            p[x * 4 + 1] = uchar(y * 255 / 1079);
            p[x * 4 + 2] = uchar(((x + y) * 127) / 1919);
            p[x * 4 + 3] = 255;
        }
    }
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < 10; ++i) {
        const Scopes::Data d = Scopes::compute(grad, 480, 270, 256);
        (void)Scopes::trace(d, Type::Waveform);
    }
    const qint64 msSmall = t.elapsed();
    t.restart();
    for (int i = 0; i < 10; ++i) {
        const Scopes::Data d = Scopes::compute(grad, 960, 540, 512);
        (void)Scopes::trace(d, Type::Vectorscope);
    }
    const qint64 msBig = t.elapsed();
    std::printf("scopes 1080p bench (10x): 480x270/256 wave=%lld ms (%.1f ms/frame), 960x540/512 vec=%lld ms (%.1f ms/frame)\n",
                (long long)msSmall, msSmall / 10.0, (long long)msBig, msBig / 10.0);
    // Only reported, not checked: a wall-clock limit fails on a loaded machine or slow CI runner (the bench measures it)
    (void)msBig;
}

void testDetachAndGeometry()
{
    // 1. Placement logic: saved screen present vs gone (fallback to main window's screen) vs never saved
    const QVector<ScopesWindow::ScreenInfo> two{{"DP-1", {0, 0, 1920, 1040}}, {"DP-2", {1920, 0, 1920, 1040}}};
    const QRect savedOnSecond(2100, 120, 900, 600);
    const QRect kept = ScopesWindow::placeGeometry(savedOnSecond, "DP-2", two, two[0].available);
    CHECK_EQ(kept, savedOnSecond);

    // Saved screen unplugged -> placed on main window's screen, size preserved
    const QVector<ScopesWindow::ScreenInfo> one{two[0]};
    const QRect fallback = ScopesWindow::placeGeometry(savedOnSecond, "DP-2", one, two[0].available);
    CHECK(two[0].available.contains(fallback));
    CHECK_EQ(fallback.size(), savedOnSecond.size());

    // Never saved -> sensible default size inside main window's screen
    const QRect initial = ScopesWindow::placeGeometry({}, {}, one, two[0].available);
    CHECK(two[0].available.contains(initial));
    CHECK(initial.width() >= 600 && initial.height() >= 400);

    // 2. Full MainWindow detach/reattach lifecycle: one ScopesPanel instance, placeholder, analysis keeps delivering,
    //    geometry & detached state persisted and restored on next start
    QSettings().remove("color");
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    {
        MainWindow w(&engine);
        w.disableAutosave();
        w.resize(1600, 950);
        w.show();
        for (const auto& e : InputBindings::instance().entries())
            if (e.id == "page_color" && e.action) e.action->trigger();
        QCoreApplication::processEvents();

        ScopesPanel* scopes = w.scopesPanel();
        if (!CHECK(scopes)) return;
        CHECK(!w.scopesDetached());
        auto* detachBtn = scopes->findChild<QToolButton*>("scopes_detach");
        if (!CHECK(detachBtn)) return;

        // Detach via header button -> same single ScopesPanel moves into top-level ScopesWindow
        detachBtn->click();
        QCoreApplication::processEvents();
        CHECK(w.scopesDetached());
        CHECK(w.scopesPanel() == scopes);
        CHECK(scopes->isDetached());
        ScopesWindow* win = w.scopesWindow();
        if (!CHECK(win && win->isVisible() && win->panel() == scopes)) return;
        CHECK_EQ(w.findChildren<ScopesPanel*>().size(), qsizetype(0)); // moved out, not duplicated

        // Placeholder with back button is visible on the Color page while detached
        auto* backBtn = w.findChild<QToolButton*>("scopes_reattach");
        CHECK(backBtn && backBtn->isVisible());

        // Analysis still delivers results while detached
        CHECK(showsHist(*scopes, solid(320, 180, QColor(0, 255, 0)), 1, 255));

        // Clicking placeholder "back" button reattaches the same ScopesPanel
        backBtn->click();
        QCoreApplication::processEvents();
        CHECK(!w.scopesDetached());
        CHECK(w.scopesPanel() == scopes);
        CHECK(!scopes->isDetached());
        CHECK_EQ(w.findChildren<ScopesPanel*>().size(), qsizetype(1));
        CHECK(scopes->isVisible());

        // Analysis still delivers results after reattaching
        CHECK(showsHist(*scopes, solid(320, 180, QColor(0, 0, 255)), 2, 255));

        // Detach again, close the scope window -> reattaches cleanly
        detachBtn->click();
        QCoreApplication::processEvents();
        if (!CHECK(w.scopesWindow())) return;
        w.scopesWindow()->close();
        QCoreApplication::processEvents();
        CHECK(!w.scopesDetached());
        CHECK(w.scopesPanel() == scopes);
        CHECK(scopes->isVisible());

        // Detach, move/resize, then close MainWindow -> geometry & detached flag saved for next start
        detachBtn->click();
        QCoreApplication::processEvents();
        if (!CHECK(w.scopesWindow())) return;
        w.scopesWindow()->setGeometry(60, 70, 640, 440);
        QCoreApplication::processEvents();
        w.close();
        QCoreApplication::processEvents();
    }

    CHECK(QSettings().value("color/scopesDetached", false).toBool());
    const QRect savedRect = ScopesWindow::loadSavedRect();
    CHECK(savedRect.isValid());
    CHECK_EQ(savedRect.size(), QSize(640, 440));

    // Next start restores scopes detached with saved size and working analysis
    {
        MainWindow w2(&engine);
        w2.disableAutosave();
        w2.resize(1600, 950);
        w2.show();
        QCoreApplication::processEvents();
        CHECK(w2.scopesDetached());
        ScopesWindow* win2 = w2.scopesWindow();
        ScopesPanel* scopes2 = w2.scopesPanel();
        if (CHECK(win2 && scopes2 && win2->isVisible())) {
            CHECK_EQ(win2->size(), QSize(640, 440));
            CHECK(showsHist(*scopes2, solid(320, 180, QColor(200, 100, 50)), 0, 200));
        }
        w2.close();
    }
    QSettings().remove("color");
}

// Offscreen screenshot of the whole Color page: scopes sit right of the wheels and show the real preview frame
void testColorPage(const QString& dir)
{
    const QString clip = Check::makeMedia(QDir(dir).filePath("bars.mp4"),
                                          {"-f", "lavfi", "-i", "smptebars=size=640x360:rate=25:duration=2", "-c:v",
                                           "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!clip.isEmpty())) return;
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 950);
    w.show();
    w.importFiles({clip}, true);
    for (const auto& e : InputBindings::instance().entries())
        if (e.id == "page_color" && e.action) e.action->trigger();
    auto* scopes = w.findChild<ScopesPanel*>();
    if (!CHECK(scopes)) return;
    scopes->setType(Type::Vectorscope);
    QElapsedTimer t;
    t.start();
    // wait until the scopes analysed a real frame of the clip (bars -> many colours in the vectorscope)
    auto ready = [&] {
        if (scopes->data().isEmpty() || scopes->busy()) return false;
        int cells = 0;
        for (quint32 v : scopes->data().vector) cells += v > 0;
        return cells > 20;
    };
    while (t.elapsed() < 15000 && !ready()) QSignalSpy(scopes, &ScopesPanel::analysed).wait(100);
    CHECK(ready());
    CHECK(scopes->isVisible());
    CHECK(scopes->width() > 250 && scopes->height() > 200);
    const QImage shot = w.grab().toImage();
    const QRect area(scopes->mapTo(&w, QPoint(0, 0)), scopes->size());
    CHECK(QRect(QPoint(0, 0), shot.size()).contains(area));
    int traced = 0;
    for (int y = area.top() + 30; y <= area.bottom(); ++y)
        for (int x = area.left(); x <= area.right(); ++x) traced += QColor(shot.pixel(x, y)).rgb() != Theme::viewerBg.rgb();
    CHECK(traced > 1000);
    if (const QString dump = qEnvironmentVariable("SCOPES_DUMP"); !dump.isEmpty())
        shot.save(QDir(dump).filePath("color-page.png"));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("scopes");
    testSolid();
    testPatterns();
    testFormatsAndDownsampling();
    testTraces();
    testPanel();
    testZoomAndGraticule();
    testHighResAnalysis();
    testDetachAndGeometry();
    if (!Check::haveFfmpeg()) {
        std::printf("Hinweis: ffmpeg fehlt, Color-Seite übersprungen\n");
        return Check::result();
    }
    QTemporaryDir tmp;
    if (CHECK(tmp.isValid())) testColorPage(tmp.path());
    return Check::result();
}
