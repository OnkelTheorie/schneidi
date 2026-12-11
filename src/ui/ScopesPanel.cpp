// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/ScopesPanel.h"

#include "app/Theme.h"
#include "core/I18n.h"
#include "engine/Background.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QSettings>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

namespace {
constexpr int kMinIntervalMs = 40; // at most ~25 analyses per second
constexpr double kZoomStep = 1.25; // per 120-unit wheel notch (~3 notches = 2x, ~9 = 8x)
using Scopes::kMaxLevel;
using Scopes::kMaxZoom;
using Scopes::kMinZoom;

bool zoomsX(Scopes::Type t)
{
    return t == Scopes::Type::Vectorscope || t == Scopes::Type::Histogram;
}

bool zoomsY(Scopes::Type t)
{
    return t != Scopes::Type::Histogram;
}
} // namespace

// Drawing area: background, trace (scaled up with smoothing), graticule with labels in Theme colours,
// per-type wheel zoom around cursor (1x..8x), drag pan when zoomed, double click to reset.
class ScopeView : public QWidget {
public:
    std::function<void()> onViewChange;

    explicit ScopeView(QWidget* parent = nullptr) : QWidget(parent)
    {
        setMinimumSize(220, 160);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setToolTip(T("Mausrad: Zoom · Ziehen: Verschieben · Doppelklick: Zurücksetzen"));
    }
    void set(Scopes::Type type, const Scopes::Data* data, const QImage& trace)
    {
        m_type = type;
        m_data = data;
        m_trace = trace;
        m_panning = false;
        updateCursor();
        update();
    }
    QSizeF plotSize() const
    {
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay:
            return wavePlotRect().size();
        case Scopes::Type::Vectorscope:
            return vectorPlotRect().size();
        case Scopes::Type::Histogram:
            return histPlotRect().size();
        }
        return size();
    }
    double zoom() const { return state().zoom; }
    void setZoom(double z, double centerX, double centerY)
    {
        ZoomState& s = state();
        s.zoom = std::clamp(z, kMinZoom, kMaxZoom);
        const double span = 1.0 / s.zoom;
        s.minX = zoomsX(m_type) ? centerX - span * 0.5 : 0.0;
        s.minY = zoomsY(m_type) ? centerY - span * 0.5 : 0.0;
        clamp(s, m_type);
        updateCursor();
        update();
        if (onViewChange) onViewChange();
    }
    void resetZoom()
    {
        state() = {};
        m_panning = false;
        updateCursor();
        update();
        if (onViewChange) onViewChange();
    }
    QRectF visibleNormRect() const
    {
        const ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay:
            return QRectF(0.0, s.minY, 1.0, span);
        case Scopes::Type::Histogram:
            return QRectF(s.minX, 0.0, span, 1.0);
        case Scopes::Type::Vectorscope:
            return QRectF(s.minX, s.minY, span, span);
        }
        return QRectF(0.0, 0.0, 1.0, 1.0);
    }
    QPointF valueAt(const QPointF& pos) const
    {
        const ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay: {
            const QRectF r = wavePlotRect();
            const double fx = (pos.x() - r.left()) / r.width();
            const double fy = (r.bottom() - pos.y()) / r.height();
            return {fx, s.minY + fy * span};
        }
        case Scopes::Type::Histogram: {
            const QRectF r = histPlotRect();
            const double fx = (pos.x() - r.left()) / r.width();
            const double fy = (r.bottom() - pos.y()) / r.height();
            return {s.minX + fx * span, fy};
        }
        case Scopes::Type::Vectorscope: {
            const QRectF r = vectorPlotRect();
            const double fx = (pos.x() - r.left()) / r.width();
            const double fy = (pos.y() - r.top()) / r.height();
            const double u = s.minX + fx * span;
            const double v = s.minY + fy * span;
            return {u - 0.5, 0.5 - v};
        }
        }
        return {};
    }
    QVector<int> graticuleLabels() const
    {
        if (m_type == Scopes::Type::Vectorscope) return {};
        const ZoomState& s = state();
        const double lo = m_type == Scopes::Type::Histogram ? s.minX : s.minY;
        const double hi = lo + 1.0 / s.zoom;
        QVector<int> out;
        for (const Scopes::GraticuleTick& t : Scopes::graticuleTicks(lo, hi))
            if (t.major) out << t.level;
        return out;
    }
    QString zoomIndicatorText() const
    {
        const double z = state().zoom;
        if (z <= kMinZoom + 1e-3) return {};
        return QString("x%1").arg(QString::number(z, 'f', 1).replace('.', I18n::decimalPoint()));
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), Theme::viewerBg);
        QFont f = font();
        f.setPointSizeF(std::max(6.5, f.pointSizeF() * 0.8));
        p.setFont(f);
        QRectF indicatorArea;
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay:
            indicatorArea = wavePlotRect();
            paintWave(p, indicatorArea);
            break;
        case Scopes::Type::Vectorscope:
            indicatorArea = vectorPlotRect();
            paintVector(p, indicatorArea);
            break;
        case Scopes::Type::Histogram:
            indicatorArea = histPlotRect();
            paintHistogram(p, indicatorArea);
            break;
        }
        paintZoomIndicator(p, indicatorArea);
    }
    void wheelEvent(QWheelEvent* e) override
    {
        const double notches = e->angleDelta().y() / 120.0;
        if (notches == 0.0) {
            e->ignore();
            return;
        }
        ZoomState& s = state();
        const double oldSpan = 1.0 / s.zoom;
        const double nextZoom = std::clamp(s.zoom * std::pow(kZoomStep, notches), kMinZoom, kMaxZoom);
        const double newSpan = 1.0 / nextZoom;
        const QPointF pos = e->position();
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay: {
            const QRectF r = wavePlotRect();
            const double fy = std::clamp((r.bottom() - pos.y()) / r.height(), 0.0, 1.0);
            const double anchor = s.minY + fy * oldSpan;
            s.zoom = nextZoom;
            s.minY = anchor - fy * newSpan;
            break;
        }
        case Scopes::Type::Histogram: {
            const QRectF r = histPlotRect();
            const double fx = std::clamp((pos.x() - r.left()) / r.width(), 0.0, 1.0);
            const double anchor = s.minX + fx * oldSpan;
            s.zoom = nextZoom;
            s.minX = anchor - fx * newSpan;
            break;
        }
        case Scopes::Type::Vectorscope: {
            const QRectF r = vectorPlotRect();
            const double fx = std::clamp((pos.x() - r.left()) / r.width(), 0.0, 1.0);
            const double fy = std::clamp((pos.y() - r.top()) / r.height(), 0.0, 1.0);
            const double anchorX = s.minX + fx * oldSpan;
            const double anchorY = s.minY + fy * oldSpan;
            s.zoom = nextZoom;
            s.minX = anchorX - fx * newSpan;
            s.minY = anchorY - fy * newSpan;
            break;
        }
        }
        clamp(s, m_type);
        updateCursor();
        update();
        if (onViewChange) onViewChange();
        e->accept();
    }
    void resizeEvent(QResizeEvent* e) override
    {
        QWidget::resizeEvent(e);
        if (onViewChange) onViewChange();
    }
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton && state().zoom > kMinZoom + 1e-3) {
            m_panning = true;
            m_panPress = e->position();
            m_panStartX = state().minX;
            m_panStartY = state().minY;
            setCursor(Qt::ClosedHandCursor);
            e->accept();
            return;
        }
        QWidget::mousePressEvent(e);
    }
    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (!m_panning) {
            QWidget::mouseMoveEvent(e);
            return;
        }
        if (!(e->buttons() & Qt::LeftButton)) {
            m_panning = false;
            updateCursor();
            return;
        }
        ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        const QPointF delta = e->position() - m_panPress;
        switch (m_type) {
        case Scopes::Type::Waveform:
        case Scopes::Type::Parade:
        case Scopes::Type::Overlay:
            s.minY = m_panStartY + (delta.y() / wavePlotRect().height()) * span;
            break;
        case Scopes::Type::Histogram:
            s.minX = m_panStartX - (delta.x() / histPlotRect().width()) * span;
            break;
        case Scopes::Type::Vectorscope: {
            const QRectF r = vectorPlotRect();
            s.minX = m_panStartX - (delta.x() / r.width()) * span;
            s.minY = m_panStartY - (delta.y() / r.height()) * span;
            break;
        }
        }
        clamp(s, m_type);
        update();
        e->accept();
    }
    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (m_panning && e->button() == Qt::LeftButton) {
            m_panning = false;
            updateCursor();
            e->accept();
            return;
        }
        QWidget::mouseReleaseEvent(e);
    }
    void mouseDoubleClickEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton) {
            resetZoom();
            e->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(e);
    }

private:
    struct ZoomState {
        double zoom = kMinZoom;
        double minX = 0.0;
        double minY = 0.0;
    };
    static int typeIndex(Scopes::Type t) { return std::clamp(int(t), 0, 4); }
    ZoomState& state() { return m_zooms[typeIndex(m_type)]; }
    const ZoomState& state() const { return m_zooms[typeIndex(m_type)]; }
    static void clamp(ZoomState& s, Scopes::Type t)
    {
        s.zoom = std::clamp(s.zoom, kMinZoom, kMaxZoom);
        const double span = 1.0 / s.zoom;
        s.minX = zoomsX(t) ? std::clamp(s.minX, 0.0, 1.0 - span) : 0.0;
        s.minY = zoomsY(t) ? std::clamp(s.minY, 0.0, 1.0 - span) : 0.0;
    }
    void updateCursor()
    {
        if (m_panning) setCursor(Qt::ClosedHandCursor);
        else if (state().zoom > kMinZoom + 1e-3) setCursor(Qt::OpenHandCursor);
        else unsetCursor();
    }
    QRectF wavePlotRect() const
    {
        const int labelW = fontMetrics().horizontalAdvance("1023") + 6;
        return QRectF(labelW, 8, std::max(1.0, double(width() - labelW - 8)), std::max(1.0, double(height() - 16)));
    }
    QRectF vectorPlotRect() const
    {
        const double side = std::max(1.0, double(std::min(width(), height())) - 16.0);
        return QRectF((width() - side) / 2.0, (height() - side) / 2.0, side, side);
    }
    QRectF histPlotRect() const
    {
        return QRectF(8, 8, std::max(1.0, double(width() - 16)), std::max(1.0, double(height() - 24)));
    }
    void levelGrid(QPainter& p, const QRectF& r, bool vertical, double vMin, double vMax) const
    {
        const QVector<Scopes::GraticuleTick> ticks = Scopes::graticuleTicks(vMin, vMax);
        double lastLabelRight = -1e9;
        const int labelMinW = p.fontMetrics().horizontalAdvance("1023") + 6;
        for (int idx = 0; idx < ticks.size(); ++idx) {
            const Scopes::GraticuleTick& tick = ticks[idx];
            p.setPen(QPen(Theme::alpha(Theme::textFaint, tick.major ? 150 : 80), 1));
            if (vertical) {
                const double x = r.left() + tick.norm * r.width();
                p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
                if (tick.major) {
                    const double w = std::max(36.0, double(labelMinW));
                    Qt::Alignment align = Qt::AlignHCenter;
                    double left = x - w / 2.0;
                    if (tick.norm <= 0.01) {
                        align = Qt::AlignLeft;
                        left = x;
                    } else if (tick.norm >= 0.99) {
                        align = Qt::AlignRight;
                        left = x - w;
                    }
                    if (left >= lastLabelRight + 2.0) {
                        p.setPen(Theme::textDim);
                        p.drawText(QRectF(left, r.bottom() + 1, w, 14), align | Qt::AlignTop,
                                   QString::number(tick.level));
                        lastLabelRight = left + w;
                    }
                }
            } else {
                const double y = r.bottom() - tick.norm * r.height();
                p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
                if (tick.major) {
                    p.setPen(Theme::textDim);
                    p.drawText(QRectF(0, y - 8, r.left() - 4, 16), Qt::AlignRight | Qt::AlignVCenter,
                               QString::number(tick.level));
                }
            }
        }
    }
    void paintWave(QPainter& p, const QRectF& r) const
    {
        const ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        const double vMin = s.minY;
        const double vMax = vMin + span;
        if (!m_trace.isNull()) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.setCompositionMode(QPainter::CompositionMode_Plus);
            // Row 0 of m_trace is level 255 (v = 1), bottom row is level 0 (v = 0). Full width stays visible.
            const QRectF src(0.0, (1.0 - vMax) * m_trace.height(), m_trace.width(), span * m_trace.height());
            p.drawImage(r, m_trace, src);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }
        levelGrid(p, r, false, vMin, vMax);
        if (m_type == Scopes::Type::Parade) {
            p.setPen(QPen(Theme::alpha(Theme::textFaint, 200), 1));
            for (int i = 1; i < 3; ++i) {
                const double x = r.left() + r.width() * i / 3.0;
                p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
            }
        }
    }
    void paintVector(QPainter& p, const QRectF& r) const
    {
        const ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        const QPointF c(r.left() + (0.5 - s.minX) / span * r.width(), r.top() + (0.5 - s.minY) / span * r.height());
        const double radius = (r.width() / 2.0) * s.zoom;
        p.save();
        p.setClipRect(r);
        p.setRenderHint(QPainter::Antialiasing);
        // Outer circle (|chroma| = 0.5), inner saturation rings when zoomed, cross, skin tone line (I line, 123°)
        p.setPen(QPen(Theme::alpha(Theme::textFaint, 150), 1));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(c, radius, radius);
        if (s.zoom > kMinZoom + 1e-3) {
            p.setPen(QPen(Theme::alpha(Theme::textFaint, 70), 1, Qt::DotLine));
            for (double frac : {0.25, 0.5, 0.75}) {
                p.drawEllipse(c, radius * frac, radius * frac);
                const QPointF lp(c.x() + radius * frac + 2, c.y() - 10);
                if (r.contains(lp)) {
                    p.setPen(Theme::textDim);
                    p.drawText(QRectF(lp.x(), lp.y(), 32, 12), Qt::AlignLeft | Qt::AlignVCenter,
                               QString("%1%").arg(int(frac * 100)));
                    p.setPen(QPen(Theme::alpha(Theme::textFaint, 70), 1, Qt::DotLine));
                }
            }
        }
        p.setPen(QPen(Theme::alpha(Theme::textFaint, 90), 1));
        p.drawLine(QPointF(c.x() - radius, c.y()), QPointF(c.x() + radius, c.y()));
        p.drawLine(QPointF(c.x(), c.y() - radius), QPointF(c.x(), c.y() + radius));
        const double skin = 123.0 * M_PI / 180.0;
        p.setPen(QPen(Theme::alpha(Theme::scopeSkin, 150), 1, Qt::DashLine));
        p.drawLine(c, c + QPointF(std::cos(skin), -std::sin(skin)) * radius);
        if (!m_trace.isNull()) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.setCompositionMode(QPainter::CompositionMode_Plus);
            const QRectF src(s.minX * m_trace.width(), s.minY * m_trace.height(), span * m_trace.width(),
                             span * m_trace.height());
            p.drawImage(r, m_trace, src);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }
        // 75 % colour bar targets
        struct Target { const char* name; double r, g, b; QColor color; };
        const Target targets[] = {
            {"R", 0.75, 0, 0, Theme::scopeRed},
            {"Mg", 0.75, 0, 0.75, Theme::mix(Theme::scopeRed, Theme::scopeBlue, 0.5)},
            {"B", 0, 0, 0.75, Theme::scopeBlue},
            {"Cy", 0, 0.75, 0.75, Theme::mix(Theme::scopeGreen, Theme::scopeBlue, 0.5)},
            {"G", 0, 0.75, 0, Theme::scopeGreen},
            {"Yl", 0.75, 0.75, 0, Theme::mix(Theme::scopeRed, Theme::scopeGreen, 0.5)},
        };
        for (const Target& t : targets) {
            double cb, cr;
            Scopes::chroma(t.r, t.g, t.b, &cb, &cr);
            const QPointF pt = c + QPointF(cb, -cr) * (radius / 0.5);
            p.setPen(QPen(Theme::alpha(t.color, 200), 1));
            p.setBrush(Qt::NoBrush);
            p.drawRect(QRectF(pt.x() - 5, pt.y() - 5, 10, 10));
            const QPointF dir = (pt - c) / std::max(1.0, std::hypot(pt.x() - c.x(), pt.y() - c.y()));
            const QPointF lp = pt + dir * 16;
            p.drawText(QRectF(lp.x() - 12, lp.y() - 8, 24, 16), Qt::AlignCenter, t.name);
        }
        p.restore();
    }
    void paintHistogram(QPainter& p, const QRectF& r) const
    {
        const ZoomState& s = state();
        const double span = 1.0 / s.zoom;
        const double vMin = s.minX;
        const double vMax = vMin + span;
        levelGrid(p, r, true, vMin, vMax);
        if (!m_data || m_data->isEmpty()) return;
        // Height: largest bin of the inner levels (clipped black/white would flatten everything else)
        quint32 peak = 0;
        for (int ch = 0; ch < 3; ++ch)
            for (int i = 1; i < Scopes::kLevels - 1; ++i) peak = std::max(peak, m_data->hist[ch][i]);
        if (peak == 0)
            for (int ch = 0; ch < 3; ++ch) peak = std::max(peak, *std::max_element(m_data->hist[ch].begin(), m_data->hist[ch].end()));
        if (peak == 0) return;
        p.save();
        p.setClipRect(r);
        p.setRenderHint(QPainter::Antialiasing);
        p.setCompositionMode(QPainter::CompositionMode_Plus);
        const QColor colors[3] = {Theme::scopeRed, Theme::scopeGreen, Theme::scopeBlue};
        auto xOf = [&](double u) { return r.left() + (u - vMin) / span * r.width(); };
        for (int ch = 0; ch < 3; ++ch) {
            QPainterPath path(QPointF(xOf(0.0), r.bottom()));
            for (int i = 0; i < Scopes::kLevels; ++i) {
                const double h = std::min(1.0, double(m_data->hist[ch][i]) / peak);
                path.lineTo(xOf((i + 0.5) / Scopes::kLevels), r.bottom() - h * r.height());
            }
            path.lineTo(xOf(1.0), r.bottom());
            path.closeSubpath();
            p.setPen(QPen(Theme::alpha(colors[ch], 220), 1));
            p.setBrush(Theme::alpha(colors[ch], 90));
            p.drawPath(path);
        }
        p.restore();
    }
    void paintZoomIndicator(QPainter& p, const QRectF& r) const
    {
        const QString text = zoomIndicatorText();
        if (text.isEmpty() || r.width() < 40 || r.height() < 24) return;
        const QFontMetrics fm = p.fontMetrics();
        const double bw = fm.horizontalAdvance(text) + 10;
        const double bh = fm.height() + 4;
        const QRectF badge(r.right() - bw - 4, r.top() + 4, bw, bh);
        p.save();
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(Theme::border, 1));
        p.setBrush(Theme::alpha(Theme::panel, 210));
        p.drawRoundedRect(badge, 3, 3);
        p.setPen(Theme::primary);
        p.drawText(badge, Qt::AlignCenter, text);
        p.restore();
    }

    Scopes::Type m_type = Scopes::Type::Waveform;
    const Scopes::Data* m_data = nullptr;
    QImage m_trace;
    std::array<ZoomState, 5> m_zooms{};
    bool m_panning = false;
    QPointF m_panPress;
    double m_panStartX = 0.0;
    double m_panStartY = 0.0;
};

ScopesPanel::ScopesPanel(QWidget* parent) : QWidget(parent)
{
    setObjectName("Panel");
    auto* title = new QLabel(T("Messanzeigen"));
    title->setObjectName("PanelTitle");
    m_combo = new QComboBox;
    m_combo->addItem(T("Wellenform"), int(Scopes::Type::Waveform));
    m_combo->addItem(T("Parade"), int(Scopes::Type::Parade));
    m_combo->addItem(T("RGB-Überlagerung"), int(Scopes::Type::Overlay));
    m_combo->addItem(T("Vektorskop"), int(Scopes::Type::Vectorscope));
    m_combo->addItem(T("Histogramm"), int(Scopes::Type::Histogram));
    m_combo->setToolTip(T("Art der Messanzeige (berechnet aus dem Vorschaubild nach der Farbkorrektur)"));
    m_combo->setFocusPolicy(Qt::NoFocus);
    auto* head = new QHBoxLayout;
    head->setContentsMargins(0, 0, 8, 0);
    head->setSpacing(6);
    head->addWidget(title);
    head->addStretch(1);
    head->addWidget(m_combo);

    m_view = new ScopeView;
    m_view->onViewChange = [this] {
        if (!m_frame.isNull() && targetAnalysisSize() != m_lastSize) {
            m_pending = true;
            dispatch();
        }
    };
    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    lay->addLayout(head);
    lay->addWidget(m_view, 1);

    m_thread = new QThread(this);
    m_thread->setObjectName("scopes");
    m_worker = new QObject;
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread->start(QThread::LowPriority);
    QMetaObject::invokeMethod(m_worker, [] { Background::lowerThisThread(Background::Level::Low); });

    m_throttle = new QTimer(this);
    m_throttle->setSingleShot(true);
    connect(m_throttle, &QTimer::timeout, this, &ScopesPanel::dispatch);

    const int saved = QSettings().value("color/scope", int(Scopes::Type::Waveform)).toInt();
    m_type = Scopes::Type(std::clamp(saved, 0, 4));
    m_combo->setCurrentIndex(m_combo->findData(int(m_type)));
    connect(m_combo, &QComboBox::currentIndexChanged, this, [this] {
        setType(Scopes::Type(m_combo->currentData().toInt()));
        QSettings().setValue("color/scope", int(m_type));
    });
    m_view->set(m_type, &m_data, {});
}

ScopesPanel::~ScopesPanel()
{
    m_thread->quit();
    m_thread->wait();
}

void ScopesPanel::setType(Scopes::Type type)
{
    if (type == m_type) return;
    m_type = type;
    if (const int i = m_combo->findData(int(type)); i != m_combo->currentIndex()) m_combo->setCurrentIndex(i);
    m_view->set(m_type, &m_data, {});
    // New trace for the shown frame
    if (!m_frame.isNull()) {
        m_pending = true;
        dispatch();
    }
}

bool ScopesPanel::busy() const
{
    return m_busy || m_throttle->isActive();
}

double ScopesPanel::zoom() const { return m_view->zoom(); }
void ScopesPanel::setZoom(double zoom, double normCenterX, double normCenterY)
{
    m_view->setZoom(zoom, normCenterX, normCenterY);
}
void ScopesPanel::resetZoom() { m_view->resetZoom(); }
QRectF ScopesPanel::visibleNormRect() const { return m_view->visibleNormRect(); }
QPointF ScopesPanel::valueAt(const QPointF& viewPos) const { return m_view->valueAt(viewPos); }
QVector<int> ScopesPanel::graticuleLabels() const { return m_view->graticuleLabels(); }
QString ScopesPanel::zoomIndicatorText() const { return m_view->zoomIndicatorText(); }
QWidget* ScopesPanel::viewWidget() const { return m_view; }

void ScopesPanel::setFrame(const QImage& frame)
{
    m_frame = frame;
    m_pending = true;
    dispatch();
}

void ScopesPanel::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    dispatch();
}

Scopes::AnalysisSize ScopesPanel::targetAnalysisSize() const
{
    return Scopes::analysisSizeFor(m_type, (m_view->plotSize() * devicePixelRatioF()).toSize(), m_view->zoom());
}

void ScopesPanel::dispatch()
{
    if (!m_pending || m_busy || m_frame.isNull() || !isVisible()) return;
    if (m_sinceDispatch.isValid() && m_sinceDispatch.elapsed() < kMinIntervalMs) {
        if (!m_throttle->isActive()) m_throttle->start(int(kMinIntervalMs - m_sinceDispatch.elapsed()));
        return;
    }
    m_pending = false;
    m_busy = true;
    m_sinceDispatch.start();
    const QImage frame = m_frame; // shared, read-only in the worker
    const Scopes::Type type = m_type;
    const Scopes::AnalysisSize sz = targetAnalysisSize();
    // The destructor waits for the worker thread, so the panel outlives every running analysis; a result posted
    // after the panel is gone is dropped with the panel's event queue.
    ScopesPanel* self = this;
    QMetaObject::invokeMethod(m_worker, [self, frame, type, sz] {
        Scopes::Data data = Scopes::compute(frame, sz.maxColumns, sz.maxRows, sz.vectorSize);
        QImage trace = Scopes::trace(data, type);
        QMetaObject::invokeMethod(self, [self, data = std::move(data), trace, type, sz] {
            self->m_busy = false;
            if (type == self->m_type && sz == self->targetAnalysisSize()) self->onResult(data, trace, sz);
            else self->m_pending = true; // type or view size changed meanwhile -> analyse again
            self->dispatch();
        });
    });
}

void ScopesPanel::onResult(const Scopes::Data& data, const QImage& trace, Scopes::AnalysisSize size)
{
    m_lastSize = size;
    m_data = data;
    m_view->set(m_type, &m_data, trace);
    emit analysed();
}
