// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/picture/CodeCanvas.h"

#include "core/Types.h"
#include "engine/video/Text.h"

#include <QFontMetricsF>
#include <QJSEngine>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>

namespace Picture::CodeScene {

namespace {

constexpr double kFar = 1e6;        // coordinates beyond it are drawn at it
constexpr int kMaxElements = 200000; // of one path
constexpr int kMaxSaves = 500;
constexpr int kMaxText = 5000;      // characters of one text
constexpr size_t kMaxGradients = 50000; // of one picture
constexpr double kRefPx = 200;      // font size the outlines are made at

double limited(double v) { return std::clamp(v, -kFar, kFar); }
template <typename... D> bool finite(D... v) { return (std::isfinite(v) && ...); }

struct ModeInfo { const char* id; QPainter::CompositionMode mode; };
constexpr ModeInfo kModes[] = {
    {"source-over", QPainter::CompositionMode_SourceOver}, {"destination-over", QPainter::CompositionMode_DestinationOver},
    {"source-in", QPainter::CompositionMode_SourceIn},     {"destination-in", QPainter::CompositionMode_DestinationIn},
    {"source-out", QPainter::CompositionMode_SourceOut},   {"destination-out", QPainter::CompositionMode_DestinationOut},
    {"source-atop", QPainter::CompositionMode_SourceAtop}, {"destination-atop", QPainter::CompositionMode_DestinationAtop},
    {"xor", QPainter::CompositionMode_Xor},                {"copy", QPainter::CompositionMode_Source},
    {"lighter", QPainter::CompositionMode_Plus},           {"multiply", QPainter::CompositionMode_Multiply},
    {"screen", QPainter::CompositionMode_Screen},          {"overlay", QPainter::CompositionMode_Overlay},
    {"darken", QPainter::CompositionMode_Darken},          {"lighten", QPainter::CompositionMode_Lighten},
    {"color-dodge", QPainter::CompositionMode_ColorDodge}, {"color-burn", QPainter::CompositionMode_ColorBurn},
    {"hard-light", QPainter::CompositionMode_HardLight},   {"soft-light", QPainter::CompositionMode_SoftLight},
    {"difference", QPainter::CompositionMode_Difference},  {"exclusion", QPainter::CompositionMode_Exclusion},
};

// Characters drawn from a colour font (an outline of them is empty)
bool hasEmoji(const QString& s)
{
    for (const uint c : s.toUcs4())
        if ((c >= 0x1F000 && c < 0x1FB00) || (c >= 0x2600 && c < 0x27C0) || c == 0xFE0F) return true;
    return false;
}

} // namespace

bool parseColor(const QString& text, QColor* out)
{
    const QString s = text.trimmed().toLower();
    if (s.isEmpty()) return false;
    if (s[0] == '#') {
        bool ok = false;
        s.mid(1).toUInt(&ok, 16);
        QString h = s.mid(1);
        if (!ok) return false;
        if (h.size() == 3 || h.size() == 4) {
            QString d;
            for (const QChar c : h) d += QString(2, c);
            h = d;
        }
        if (h.size() != 6 && h.size() != 8) return false;
        const auto byte = [&](int i) { return h.mid(i, 2).toInt(nullptr, 16); };
        *out = QColor(byte(0), byte(2), byte(4), h.size() == 8 ? byte(6) : 255); // CSS: the opacity last
        return true;
    }
    if (const qsizetype open = s.indexOf('('); open > 0 && s.endsWith(')')) {
        const QString kind = s.left(open).trimmed();
        static const QRegularExpression split(QStringLiteral("[\\s,/]+"));
        const QStringList parts = s.mid(open + 1).chopped(1).trimmed().split(split, Qt::SkipEmptyParts);
        if (parts.size() < 3 || parts.size() > 4) return false;
        double v[4] = {0, 0, 0, 1};
        bool percent[4] = {};
        for (int i = 0; i < parts.size(); ++i) {
            QString p = parts[i];
            percent[i] = p.endsWith('%');
            if (percent[i]) p.chop(1);
            if (p.endsWith(QLatin1String("deg"))) p.chop(3);
            bool ok = false;
            v[i] = p.toDouble(&ok);
            if (!ok || !std::isfinite(v[i])) return false;
        }
        const double a = std::clamp(percent[3] ? v[3] / 100 : v[3], 0.0, 1.0);
        if (kind == QLatin1String("rgb") || kind == QLatin1String("rgba")) {
            const auto c = [&](int i) { return std::clamp((percent[i] ? v[i] / 100 : v[i] / 255), 0.0, 1.0); };
            *out = QColor::fromRgbF(float(c(0)), float(c(1)), float(c(2)), float(a));
            return true;
        }
        if (kind == QLatin1String("hsl") || kind == QLatin1String("hsla")) {
            const double hue = std::fmod(std::fmod(v[0], 360.0) + 360.0, 360.0) / 360.0;
            *out = QColor::fromHslF(float(std::min(hue, 0.999999)), float(std::clamp(v[1] / 100, 0.0, 1.0)),
                                    float(std::clamp(v[2] / 100, 0.0, 1.0)), float(a)).toRgb();
            return true;
        }
        return false;
    }
    const QColor named = QColor::fromString(s);
    if (!named.isValid()) return false;
    *out = named;
    return true;
}

QBrush CanvasGradient::brush() const
{
    if (this->stops.isEmpty()) return Qt::NoBrush;
    QGradientStops stops = this->stops;
    std::stable_sort(stops.begin(), stops.end(), [](const QGradientStop& a, const QGradientStop& b) { return a.first < b.first; });
    bool reversed = false;
    const auto with = [&](QGradient g) {
        // Two stops at one place are a hard edge; QGradient would keep only the last of them
        for (int i = 1; i < stops.size(); ++i)
            if (stops[i].first <= stops[i - 1].first) stops[i].first = std::min(1.0, stops[i - 1].first + 1e-5);
        if (reversed) {
            std::reverse(stops.begin(), stops.end());
            for (QGradientStop& s : stops) s.first = 1 - s.first;
        }
        g.setStops(stops);
        return QBrush(g);
    };
    const std::vector<double>& v = values;
    if (kind == Linear) return with(QLinearGradient(v[0], v[1], v[2], v[3]));
    if (kind == Conic) {
        // Canvas runs clockwise from the angle, Qt counter-clockwise
        reversed = true;
        return with(QConicalGradient(v[1], v[2], -v[0] * 180 / M_PI));
    }
    // From the circle (0..2) to the circle (3..5); Qt wants the larger one as the outer
    reversed = v[2] > v[5];
    const int inner = reversed ? 3 : 0, outer = reversed ? 0 : 3;
    return with(QRadialGradient(QPointF(v[outer], v[outer + 1]), std::max(1e-3, v[outer + 2]),
                                QPointF(v[inner], v[inner + 1]), std::max(0.0, v[inner + 2])));
}

void Canvas::addColorStop(int gradient, double at, const QString& color)
{
    QColor c;
    if (gradient < 0 || size_t(gradient) >= m_gradients.size()) return;
    if (!(at >= 0 && at <= 1)) {
        m_js->throwError(QJSValue::RangeError, QStringLiteral("addColorStop: the place must be 0..1"));
        return;
    }
    if (!parseColor(color, &c)) {
        error(QStringLiteral("addColorStop: unknown color '%1'").arg(color.left(40)));
        return;
    }
    if (QGradientStops& stops = m_gradients[size_t(gradient)].stops; stops.size() < 256) stops.append({at, c});
}

void Canvas::begin(QPainter* painter, const QHash<QString, QImage>* images)
{
    m_p = painter;
    m_images = images;
    m_base = painter->transform();
    m = State{};
    m.fill.value = m.stroke.value = QStringLiteral("#000000");
    m_stack.clear();
    m_path = {};
    m_pathCtm = {};
    m_gradients.clear();
    if (m_faces.size() > 64) m_faces.clear();
    if (m_smaller.size() > 16) m_smaller.clear();
}

void Canvas::finish()
{
    for (size_t i = 0; i < m_stack.size(); ++i) m_p->restore();
    m_stack.clear();
    m_p = &m_idle;
    m_images = nullptr;
    m = State{};
    m_gradients.clear();
}

void Canvas::error(const QString& what) { m_js->throwError(QJSValue::TypeError, what); }

void Canvas::setPaint(Paint& p, const QJSValue& v, int gradient, const char* name)
{
    if (gradient >= 0 && size_t(gradient) < m_gradients.size()) {
        p.gradient = gradient;
        p.value = v;
        return;
    }
    QColor c;
    if (!v.isString() || !parseColor(v.toString(), &c)) {
        error(QStringLiteral("%1: unknown color '%2'").arg(QLatin1String(name), v.toString().left(40)));
        return;
    }
    p.gradient = -1;
    p.color = c;
    p.value = v;
}

QString Canvas::lineCap() const
{
    return m.cap == Qt::RoundCap ? QStringLiteral("round") : m.cap == Qt::SquareCap ? QStringLiteral("square") : QStringLiteral("butt");
}
void Canvas::setLineCap(const QString& v)
{
    if (v == QLatin1String("round")) m.cap = Qt::RoundCap;
    else if (v == QLatin1String("square")) m.cap = Qt::SquareCap;
    else if (v == QLatin1String("butt")) m.cap = Qt::FlatCap;
    else error(QStringLiteral("lineCap must be butt, round or square"));
}
QString Canvas::lineJoin() const
{
    return m.join == Qt::RoundJoin ? QStringLiteral("round") : m.join == Qt::BevelJoin ? QStringLiteral("bevel") : QStringLiteral("miter");
}
void Canvas::setLineJoin(const QString& v)
{
    if (v == QLatin1String("round")) m.join = Qt::RoundJoin;
    else if (v == QLatin1String("bevel")) m.join = Qt::BevelJoin;
    else if (v == QLatin1String("miter")) m.join = Qt::MiterJoin;
    else error(QStringLiteral("lineJoin must be miter, round or bevel"));
}
void Canvas::setLineDashOffset(double v)
{
    if (finite(v)) m.dashOffset = limited(v);
}
void Canvas::setComposite(const QString& v)
{
    for (const ModeInfo& i : kModes)
        if (v == QLatin1String(i.id)) {
            m.composite = v;
            m.mode = i.mode;
            return;
        }
    error(QStringLiteral("globalCompositeOperation: unknown mode '%1'").arg(v.left(40)));
}
void Canvas::setTextAlign(const QString& v)
{
    if (!QStringList{"left", "right", "center", "start", "end"}.contains(v)) error(QStringLiteral("textAlign must be left, center or right"));
    else m.align = v;
}
void Canvas::setTextBaseline(const QString& v)
{
    if (!QStringList{"alphabetic", "top", "middle", "bottom", "hanging", "ideographic"}.contains(v))
        error(QStringLiteral("textBaseline must be alphabetic, top, middle or bottom"));
    else m.baseline = v;
}
void Canvas::setLetterSpacing(const QJSValue& v)
{
    QString s = v.toString().trimmed();
    if (s.endsWith(QLatin1String("px"))) s.chop(2);
    bool ok = false;
    const double px = s.toDouble(&ok);
    if (!ok || !finite(px)) {
        error(QStringLiteral("letterSpacing is a length like '4px'"));
        return;
    }
    m.spacing = v;
    m.spacingPx = std::clamp(px, -1000.0, 1000.0);
}
void Canvas::setShadowColor(const QString& v)
{
    QColor c;
    if (!parseColor(v, &c)) error(QStringLiteral("shadowColor: unknown color '%1'").arg(v.left(40)));
    else m.shadow = c;
}

void Canvas::save()
{
    if (m_stack.size() >= size_t(kMaxSaves)) {
        error(QStringLiteral("more than %1 save() without restore()").arg(kMaxSaves));
        return;
    }
    m_stack.push_back(m);
    m_p->save();
}
void Canvas::restore()
{
    if (m_stack.empty()) return;
    m = std::move(m_stack.back());
    m_stack.pop_back();
    m_p->restore();
}
void Canvas::translate(double x, double y)
{
    if (finite(x, y)) m.ctm.translate(limited(x), limited(y));
}
void Canvas::rotate(double radians)
{
    if (finite(radians)) m.ctm.rotateRadians(radians);
}
void Canvas::scale(double x, double y)
{
    if (finite(x, y)) m.ctm.scale(limited(x), limited(y));
}
void Canvas::transform(double a, double b, double c, double d, double e, double f)
{
    if (finite(a, b, c, d, e, f)) m.ctm = QTransform(a, b, c, d, limited(e), limited(f)) * m.ctm;
}
void Canvas::setTransform(double a, double b, double c, double d, double e, double f)
{
    if (finite(a, b, c, d, e, f)) m.ctm = QTransform(a, b, c, d, limited(e), limited(f));
}
void Canvas::resetTransform() { m.ctm = {}; }

bool Canvas::usable() const
{
    const double det = m.ctm.determinant();
    return std::isfinite(det) && std::abs(det) > 1e-9;
}

void Canvas::place()
{
    if (m_pathCtm == m.ctm || !usable()) return;
    if (!m_path.isEmpty()) {
        const Qt::FillRule rule = m_path.fillRule();
        m_path = (m_pathCtm * m.ctm.inverted()).map(m_path);
        m_path.setFillRule(rule);
    }
    m_pathCtm = m.ctm;
}

bool Canvas::room()
{
    if (!usable()) return false;
    place();
    if (m_path.elementCount() < kMaxElements) return true;
    error(QStringLiteral("a path with more than %1 points (beginPath() missing?)").arg(kMaxElements));
    return false;
}

void Canvas::beginPath()
{
    m_path = {};
    m_pathCtm = m.ctm;
}
void Canvas::closePath() { m_path.closeSubpath(); }
void Canvas::moveTo(double x, double y)
{
    if (finite(x, y) && room()) m_path.moveTo(limited(x), limited(y));
}
void Canvas::lineTo(double x, double y)
{
    if (!finite(x, y) || !room()) return;
    if (m_path.elementCount() == 0) m_path.moveTo(limited(x), limited(y));
    else m_path.lineTo(limited(x), limited(y));
}
void Canvas::bezierCurveTo(double x1, double y1, double x2, double y2, double x, double y)
{
    if (!finite(x1, y1, x2, y2, x, y) || !room()) return;
    if (m_path.elementCount() == 0) m_path.moveTo(limited(x1), limited(y1));
    m_path.cubicTo(limited(x1), limited(y1), limited(x2), limited(y2), limited(x), limited(y));
}
void Canvas::quadraticCurveTo(double x1, double y1, double x, double y)
{
    if (!finite(x1, y1, x, y) || !room()) return;
    if (m_path.elementCount() == 0) m_path.moveTo(limited(x1), limited(y1));
    m_path.quadTo(limited(x1), limited(y1), limited(x), limited(y));
}
void Canvas::arc(double x, double y, double radius, double from, double to, bool counterclockwise)
{
    ellipse(x, y, radius, radius, 0, from, to, counterclockwise);
}
void Canvas::ellipse(double x, double y, double rx, double ry, double rotation, double from, double to, bool counterclockwise)
{
    if (!finite(x, y, rx, ry, rotation, from, to) || !room()) return;
    if (rx < 0 || ry < 0) {
        error(QStringLiteral("arc: the radius is negative"));
        return;
    }
    constexpr double kTurn = 2 * M_PI;
    double sweep = counterclockwise ? from - to : to - from;
    sweep = sweep >= kTurn ? kTurn : std::fmod(std::fmod(sweep, kTurn) + kTurn, kTurn);
    if (counterclockwise) sweep = -sweep;
    rx = limited(rx);
    ry = limited(ry);
    const QRectF box(-rx, -ry, 2 * rx, 2 * ry);
    QPainterPath p;
    if (rx <= 0 || ry <= 0) p.moveTo(0, 0);
    else {
        // Qt counts angles counter-clockwise
        p.arcMoveTo(box, -from * 180 / M_PI);
        p.arcTo(box, -from * 180 / M_PI, -sweep * 180 / M_PI);
    }
    QTransform t;
    t.translate(limited(x), limited(y));
    if (rotation != 0) t.rotateRadians(rotation);
    p = t.map(p);
    if (m_path.elementCount() == 0) m_path = p;
    else { // (not connectPath: it drops a moveTo right before, the centre of a pie slice)
        m_path.lineTo(p.elementAt(0));
        for (int i = 1; i + 2 < p.elementCount(); i += 3) m_path.cubicTo(p.elementAt(i), p.elementAt(i + 1), p.elementAt(i + 2));
    }
    m_path.setFillRule(Qt::WindingFill);
}
void Canvas::arcTo(double x1, double y1, double x2, double y2, double radius)
{
    if (!finite(x1, y1, x2, y2, radius) || !room()) return;
    if (m_path.elementCount() == 0) m_path.moveTo(limited(x1), limited(y1));
    const QPointF p0 = m_path.currentPosition(), p1(limited(x1), limited(y1)), p2(limited(x2), limited(y2));
    const QPointF a = p0 - p1, b = p2 - p1;
    const double la = std::hypot(a.x(), a.y()), lb = std::hypot(b.x(), b.y());
    const double cross = a.x() * b.y() - a.y() * b.x(), dot = a.x() * b.x() + a.y() * b.y();
    if (la < 1e-9 || lb < 1e-9 || radius <= 0 || std::abs(cross) < 1e-9 * la * lb) {
        m_path.lineTo(p1);
        return;
    }
    const double angle = std::atan2(std::abs(cross), dot);
    const double reach = radius / std::tan(angle / 2);
    const QPointF start = p1 + a / la * reach, end = p1 + b / lb * reach;
    const QPointF mid = a / la + b / lb;
    const double lm = std::hypot(mid.x(), mid.y());
    const QPointF centre = p1 + mid / lm * (radius / std::sin(angle / 2));
    m_path.lineTo(start);
    arc(centre.x(), centre.y(), radius, std::atan2(start.y() - centre.y(), start.x() - centre.x()),
        std::atan2(end.y() - centre.y(), end.x() - centre.x()), cross > 0);
}
void Canvas::rect(double x, double y, double w, double h)
{
    if (!finite(x, y, w, h) || !room()) return;
    m_path.moveTo(limited(x), limited(y));
    m_path.lineTo(limited(x + w), limited(y));
    m_path.lineTo(limited(x + w), limited(y + h));
    m_path.lineTo(limited(x), limited(y + h));
    m_path.closeSubpath();
}
void Canvas::roundRect(double x, double y, double w, double h, const QJSValue& radii)
{
    if (!finite(x, y, w, h) || !room()) return;
    double r[4]; // top left, top right, bottom right, bottom left
    if (radii.isArray()) {
        const int n = radii.property(QStringLiteral("length")).toInt();
        const auto v = [&](int i) { return radii.property(quint32(i)).toNumber(); };
        if (n < 1 || n > 4) {
            error(QStringLiteral("roundRect: 1 to 4 radii"));
            return;
        }
        r[0] = v(0);
        r[1] = n > 1 ? v(1) : r[0];
        r[2] = n > 2 ? v(2) : r[0];
        r[3] = n > 3 ? v(3) : r[1];
    } else {
        std::fill(r, r + 4, radii.isUndefined() ? 0.0 : radii.toNumber());
    }
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    for (double& q : r) q = std::isfinite(q) ? std::clamp(q, 0.0, std::min(w, h) / 2) : 0.0;
    const auto corner = [&](double cx, double cy, double radius, double degrees) {
        if (radius > 0) m_path.arcTo(QRectF(cx - radius, cy - radius, 2 * radius, 2 * radius), degrees, -90);
        else m_path.lineTo(cx, cy);
    };
    m_path.moveTo(x + r[0], y);
    corner(x + w - r[1], y + r[1], r[1], 90);
    corner(x + w - r[2], y + h - r[2], r[2], 0);
    corner(x + r[3], y + h - r[3], r[3], -90);
    corner(x + r[0], y + r[0], r[0], 180);
    m_path.closeSubpath();
}

void Canvas::apply(QPainter& p) const
{
    p.setTransform(m.ctm * m_base);
}

void Canvas::drawShaded(const QRectF& bounds, const std::function<void(QPainter&)>& paint)
{
    if (!usable()) return;
    if (m.shadow.alpha() > 0 && (m.shadowBlur > 0 || m.shadowX != 0 || m.shadowY != 0) && m.alpha > 0) {
        const double s = std::sqrt(std::abs(m_base.determinant())); // blur and offset do not follow the script's transform
        const double reach = m.shadowBlur * s;
        const QRectF device(0, 0, m_p->device()->width(), m_p->device()->height());
        const QPointF offset(m.shadowX * s, m.shadowY * s);
        const QRectF shape = (m.ctm * m_base).mapRect(bounds).translated(offset);
        const QRectF wanted = shape.adjusted(-reach - 2, -reach - 2, reach + 2, reach + 2)
                              & device.adjusted(-reach - 2, -reach - 2, reach + 2, reach + 2);
        // A soft shadow has no detail: blurred on a smaller picture
        const int k = std::clamp(int(reach / 6), 1, 8);
        const int w = int(std::ceil(wanted.width() / k)) + 1, h = int(std::ceil(wanted.height() / k)) + 1;
        if (!wanted.isEmpty() && w < 8192 && h < 8192) {
            QImage shadow(w, h, QImage::Format_ARGB32_Premultiplied);
            shadow.fill(Qt::transparent);
            {
                QPainter q(&shadow);
                q.setRenderHints(m_p->renderHints());
                q.setTransform(m.ctm * m_base * QTransform::fromTranslate(offset.x() - wanted.x(), offset.y() - wanted.y())
                               * QTransform::fromScale(1.0 / k, 1.0 / k));
                paint(q);
            }
            std::vector<uint8_t> plane(size_t(w) * h);
            for (int y = 0; y < h; ++y) {
                const auto* line = reinterpret_cast<const QRgb*>(shadow.constScanLine(y));
                for (int x = 0; x < w; ++x) plane[size_t(y) * w + x] = uint8_t(qAlpha(line[x]));
            }
            if (reach > 0) Text::blurPlane(plane, w, h, reach / k);
            const double strength = m.shadow.alphaF();
            QRgb tint[256];
            for (int a = 0; a < 256; ++a)
                tint[a] = qPremultiply(qRgba(m.shadow.red(), m.shadow.green(), m.shadow.blue(), int(std::lround(a * strength))));
            for (int y = 0; y < h; ++y) {
                auto* line = reinterpret_cast<QRgb*>(shadow.scanLine(y));
                for (int x = 0; x < w; ++x) line[x] = tint[plane[size_t(y) * w + x]];
            }
            m_p->setTransform(QTransform::fromScale(k, k) * QTransform::fromTranslate(wanted.x(), wanted.y()));
            m_p->setOpacity(m.alpha);
            m_p->setCompositionMode(m.mode);
            m_p->drawImage(QPointF(0, 0), shadow);
        }
    }
    apply(*m_p);
    m_p->setOpacity(m.alpha);
    m_p->setCompositionMode(m.mode);
    paint(*m_p);
}

void Canvas::fillPath(const QPainterPath& path, const Paint& paint)
{
    if (path.isEmpty()) return;
    const QBrush brush = this->brush(paint);
    drawShaded(path.controlPointRect(), [&](QPainter& p) { p.fillPath(path, brush); });
}

QPen Canvas::pen(double pathLength) const
{
    QPen pen(brush(m.stroke), m.lineWidth, Qt::SolidLine, m.cap, m.join);
    pen.setMiterLimit(m.miter);
    double sum = 0;
    for (double d : m.dash) sum += d;
    if (!m.dash.isEmpty() && sum > 0 && pathLength / sum < 20000) { // dashes nobody could see: a plain line
        QList<qreal> pattern = m.dash.size() % 2 ? m.dash + m.dash : m.dash;
        for (qreal& d : pattern) d /= m.lineWidth; // Qt counts in line widths
        pen.setDashPattern(pattern);
        pen.setDashOffset(m.dashOffset / m.lineWidth);
    }
    return pen;
}

void Canvas::strokePath(const QPainterPath& path)
{
    if (path.elementCount() < 2) return;
    const QPen pen = this->pen(m.dash.isEmpty() ? 0 : path.length());
    const double g = m.lineWidth / 2 * (m.join == Qt::MiterJoin ? std::min(m.miter, 4.0) : 1.5) + 1;
    drawShaded(path.controlPointRect().adjusted(-g, -g, g, g), [&](QPainter& p) { p.strokePath(path, pen); });
}

void Canvas::fill(const QString& rule)
{
    if (!usable()) return;
    place();
    m_path.setFillRule(rule == QLatin1String("evenodd") ? Qt::OddEvenFill : Qt::WindingFill);
    fillPath(m_path, m.fill);
}
void Canvas::stroke()
{
    if (!usable()) return;
    place();
    strokePath(m_path);
}
void Canvas::clip(const QString& rule)
{
    if (!usable()) return;
    place();
    m_path.setFillRule(rule == QLatin1String("evenodd") ? Qt::OddEvenFill : Qt::WindingFill);
    apply(*m_p);
    m_p->setClipPath(m_path, m_p->hasClipping() ? Qt::IntersectClip : Qt::ReplaceClip);
}
void Canvas::fillRect(double x, double y, double w, double h)
{
    if (!finite(x, y, w, h)) return;
    QPainterPath p;
    p.addRect(QRectF(limited(x), limited(y), limited(w), limited(h)).normalized());
    fillPath(p, m.fill);
}
void Canvas::strokeRect(double x, double y, double w, double h)
{
    if (!finite(x, y, w, h)) return;
    QPainterPath p;
    p.addRect(QRectF(limited(x), limited(y), limited(w), limited(h)).normalized());
    strokePath(p);
}
void Canvas::clearRect(double x, double y, double w, double h)
{
    if (!finite(x, y, w, h) || !usable()) return;
    apply(*m_p);
    m_p->setOpacity(1);
    m_p->setCompositionMode(QPainter::CompositionMode_Clear);
    m_p->fillRect(QRectF(limited(x), limited(y), limited(w), limited(h)).normalized(), Qt::black);
}
void Canvas::setLineDash(const QJSValue& lengths)
{
    QList<double> dash;
    const int n = lengths.property(QStringLiteral("length")).toInt();
    if (!lengths.isArray() || n > 64) {
        error(QStringLiteral("setLineDash: a list of up to 64 lengths"));
        return;
    }
    for (int i = 0; i < n; ++i) {
        const double v = lengths.property(quint32(i)).toNumber();
        if (!(v >= 0) || !std::isfinite(v)) return; // like a browser: ignored
        dash << std::max(v, 1e-3);
    }
    m.dash = dash;
}
QJSValue Canvas::getLineDash()
{
    QJSValue out = m_js->newArray(uint(m.dash.size()));
    for (int i = 0; i < m.dash.size(); ++i) out.setProperty(quint32(i), m.dash[i]);
    return out;
}

void Canvas::setFont(const QString& v)
{
    static const QRegularExpression size(QStringLiteral("(^|\\s)\\d*\\.?\\d+px"));
    if (v.size() > 300 || !size.match(v).hasMatch()) {
        error(QStringLiteral("font: write it like 'bold 64px sans-serif' (size in px), not '%1'").arg(v.left(40)));
        return;
    }
    m.font = v;
}

const Canvas::Face& Canvas::face(const QString& spec)
{
    if (const auto it = m_faces.constFind(spec); it != m_faces.cend()) return *it;
    static const QRegularExpression form(QStringLiteral("^(.*?)(\\d*\\.?\\d+)px(?:\\s*/\\s*\\S+)?\\s*(.*)$"));
    const QRegularExpressionMatch match = form.match(spec.trimmed());
    Face f;
    f.px = std::clamp(match.captured(2).toDouble(), 0.01, 20000.0);
    QStringList families;
    for (QString name : match.captured(3).split(',', Qt::SkipEmptyParts)) {
        name = name.trimmed().remove('"').remove('\'');
        if (name.isEmpty()) continue;
        const QString lower = name.toLower();
        if (lower == QLatin1String("sans-serif") || lower == QLatin1String("system-ui") || lower == QLatin1String("sans"))
            name = TitleStyle{}.fontFamily(); // the font of the titles: "Sans" does not exist on Windows
#ifdef Q_OS_WIN
        else if (lower == QLatin1String("monospace")) name = QStringLiteral("Consolas");
        else if (lower == QLatin1String("serif")) name = QStringLiteral("Georgia");
#endif
        families << name;
    }
    if (families.isEmpty()) families << TitleStyle{}.fontFamily();
    f.font.setFamilies(families);
    f.font.setPixelSize(int(kRefPx));
    f.font.setHintingPreference(QFont::PreferNoHinting);
    for (const QString& word : match.captured(1).toLower().split(' ', Qt::SkipEmptyParts)) {
        bool number = false;
        const int weight = word.toInt(&number);
        if (word == QLatin1String("italic") || word == QLatin1String("oblique")) f.font.setItalic(true);
        else if (word == QLatin1String("bold")) f.font.setWeight(QFont::Bold);
        else if (number) f.font.setWeight(QFont::Weight(std::clamp(weight, 1, 1000)));
    }
    return *m_faces.insert(spec, f);
}

void Canvas::drawText(const QString& given, double x, double y, double maxWidth, bool stroke)
{
    if (!finite(x, y) || given.isEmpty() || !usable()) return;
    QString text = given.left(kMaxText);
    text.replace('\n', ' ').replace('\t', ' ');
    const Face& f = face(m.font);
    const double k = f.px / kRefPx;
    QFont font = f.font;
    if (m.spacingPx != 0) font.setLetterSpacing(QFont::AbsoluteSpacing, m.spacingPx / k);
    const QFontMetricsF fm(font);
    const double width = fm.horizontalAdvance(text) - (m.spacingPx != 0 ? m.spacingPx / k : 0);
    const double squeeze = maxWidth > 0 && width * k > maxWidth ? maxWidth / (width * k) : 1.0;
    const bool right = m.align == QLatin1String("right") || m.align == QLatin1String("end");
    const double dx = m.align == QLatin1String("center") ? -width / 2 : right ? -width : 0;
    double dy = 0;
    if (m.baseline == QLatin1String("top") || m.baseline == QLatin1String("hanging")) dy = fm.capHeight();
    else if (m.baseline == QLatin1String("middle")) dy = fm.capHeight() / 2; // the capitals' middle: centred to the eye
    else if (m.baseline != QLatin1String("alphabetic")) dy = -fm.descent();
    QTransform t;
    t.translate(limited(x), limited(y));
    t.scale(k * squeeze, k);
    if (!stroke && hasEmoji(text)) {
        const QPen pen(brush(m.fill), 0);
        drawShaded(t.mapRect(QRectF(dx, dy - fm.ascent() * 1.2, width, fm.height() * 1.4)), [&](QPainter& p) {
            p.save();
            p.setTransform(t, true);
            p.setFont(font);
            p.setPen(pen);
            p.drawText(QPointF(dx, dy), text);
            p.restore();
        });
        return;
    }
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    path.addText(dx, dy, font, text);
    path = t.map(path);
    path.setFillRule(Qt::WindingFill);
    if (stroke) strokePath(path);
    else fillPath(path, m.fill);
}
void Canvas::fillText(const QString& text, double x, double y, double maxWidth) { drawText(text, x, y, maxWidth, false); }
void Canvas::strokeText(const QString& text, double x, double y, double maxWidth) { drawText(text, x, y, maxWidth, true); }

QJSValue Canvas::measureText(const QString& text)
{
    const Face& f = face(m.font);
    const double k = f.px / kRefPx;
    QFont font = f.font;
    if (m.spacingPx != 0) font.setLetterSpacing(QFont::AbsoluteSpacing, m.spacingPx / k);
    const QFontMetricsF fm(font);
    const QString shown = text.left(kMaxText);
    const QRectF ink = fm.tightBoundingRect(shown);
    QJSValue o = m_js->newObject();
    o.setProperty(QStringLiteral("width"), fm.horizontalAdvance(shown) * k);
    o.setProperty(QStringLiteral("actualBoundingBoxAscent"), -ink.top() * k);
    o.setProperty(QStringLiteral("actualBoundingBoxDescent"), ink.bottom() * k);
    o.setProperty(QStringLiteral("fontBoundingBoxAscent"), fm.ascent() * k);
    o.setProperty(QStringLiteral("fontBoundingBoxDescent"), fm.descent() * k);
    return o;
}

int Canvas::addGradient(CanvasGradient::Kind kind, std::vector<double> values)
{
    if (m_gradients.size() >= kMaxGradients) {
        error(QStringLiteral("more than %1 gradients in one picture").arg(kMaxGradients));
        return -1;
    }
    m_gradients.push_back({kind, std::move(values), {}});
    return int(m_gradients.size()) - 1;
}
int Canvas::createLinearGradient(double x0, double y0, double x1, double y1)
{
    if (!finite(x0, y0, x1, y1)) {
        error(QStringLiteral("createLinearGradient: x0, y0, x1, y1 must be numbers"));
        return -1;
    }
    return addGradient(CanvasGradient::Linear, {x0, y0, x1, y1});
}
int Canvas::createRadialGradient(double x0, double y0, double r0, double x1, double y1, double r1)
{
    if (!finite(x0, y0, r0, x1, y1, r1) || r0 < 0 || r1 < 0) {
        error(QStringLiteral("createRadialGradient: x0, y0, r0, x1, y1, r1 must be numbers, the radii not negative"));
        return -1;
    }
    return addGradient(CanvasGradient::Radial, {x0, y0, r0, x1, y1, r1});
}
int Canvas::createConicGradient(double from, double x, double y)
{
    if (!finite(from, x, y)) {
        error(QStringLiteral("createConicGradient: angle, x, y must be numbers"));
        return -1;
    }
    return addGradient(CanvasGradient::Conic, {from, x, y});
}

const QImage* Canvas::image(const QString& name)
{
    if (m_images)
        if (const auto it = m_images->constFind(name); it != m_images->cend() && !it->isNull()) return &*it;
    const QStringList names = m_images ? QStringList(m_images->keys()) : QStringList();
    error(names.isEmpty() ? QStringLiteral("drawImage: the clip has no picture '%1' (op code: images)").arg(name.left(60))
                          : QStringLiteral("drawImage: the clip has no picture '%1', only: %2").arg(name.left(60), names.join(QLatin1String(", "))));
    return nullptr;
}

void Canvas::drawImage(const QString& name, double a, double b, double c, double d, double e, double f, double g, double h)
{
    const QImage* img = image(name);
    if (!img || !finite(a, b)) return;
    QRectF source(0, 0, img->width(), img->height()), target;
    if (finite(c, d, e, f, g, h)) {
        source = QRectF(a, b, c, d);
        target = QRectF(e, f, g, h);
    } else if (finite(c, d)) target = QRectF(a, b, c, d);
    else target = QRectF(a, b, img->width(), img->height());
    if (source.width() <= 0 || source.height() <= 0 || target.isEmpty() || !usable()) return;
    // Drawn much smaller than it is: halved first, or fine detail flickers
    const QRectF shown = (m.ctm * m_base).mapRect(target);
    const double ratio = std::min(source.width() / std::max(1.0, shown.width()), source.height() / std::max(1.0, shown.height()));
    QImage picture = *img;
    if (const int level = ratio >= 2 ? std::min(6, int(std::log2(ratio))) : 0; level > 0) {
        QImage& small = m_smaller[{img->cacheKey(), level}];
        if (small.isNull())
            small = img->scaled(std::max(1, img->width() >> level), std::max(1, img->height() >> level), Qt::IgnoreAspectRatio,
                                Qt::SmoothTransformation);
        const double kx = double(small.width()) / img->width(), ky = double(small.height()) / img->height();
        source = QRectF(source.x() * kx, source.y() * ky, source.width() * kx, source.height() * ky);
        picture = small;
    }
    drawShaded(target, [&](QPainter& p) { p.drawImage(target, picture, source); });
}

QJSValue Canvas::imageSize(const QString& name)
{
    const QImage* img = image(name);
    if (!img) return {};
    QJSValue o = m_js->newObject();
    o.setProperty(QStringLiteral("width"), img->width());
    o.setProperty(QStringLiteral("height"), img->height());
    return o;
}

void Sound::begin(const CodeTimesRef& times, double fps)
{
    m_times = times;
    m_fps = fps > 0 ? fps : 25;
}

QString Sound::key() const
{
    return m_times.data ? QString::number(m_fps, 'g', 17) + ' ' + m_times.key() : QString();
}

QJSValue Sound::words() const
{
    const int n = m_times.data ? int(m_times.data->words.size()) : 0;
    QJSValue list = m_js->newArray(uint(n));
    for (int i = 0; i < n; ++i) {
        const CodeTimes::Word& w = m_times.data->words[i];
        QJSValue o = m_js->newObject();
        o.setProperty(QStringLiteral("text"), w.text);
        o.setProperty(QStringLiteral("start"), w.from / m_fps);
        o.setProperty(QStringLiteral("end"), w.to / m_fps);
        list.setProperty(quint32(i), o);
    }
    return list;
}

QJSValue Sound::beats() const
{
    const int n = m_times.data ? int(m_times.data->beats.size()) : 0;
    QJSValue list = m_js->newArray(uint(n));
    for (int i = 0; i < n; ++i) {
        const CodeTimes::Beat& b = m_times.data->beats[i];
        QJSValue o = m_js->newObject();
        o.setProperty(QStringLiteral("t"), b.at / m_fps);
        o.setProperty(QStringLiteral("strong"), b.strong);
        list.setProperty(quint32(i), o);
    }
    return list;
}

} // namespace Picture::CodeScene
