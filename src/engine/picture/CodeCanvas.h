// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The Canvas-2D commands a code clip's script calls (CodeScene.h) on a QPainter. The script never holds this object: its
// `ctx` is a plain one in front of it (assets/codeclip/prelude.js, facade: a new command must be listed there), because
// every QObject also answers to connect(), objectName, deleteLater() … Coordinates are
// project pixels whatever the size drawn; a path keeps its place when the transform changes afterwards, like in a
// browser. Unknown colours, modes and pictures are errors (a browser ignores them silently). Text is drawn as
// outlines of one large reference size: the same letters at every size, no jumping while it grows.
// Not there: Path2D, getImageData/putImageData, filter, patterns, isPointInPath.

#include "engine/picture/CodeScene.h"

#include <QColor>
#include <QFont>
#include <QGradient>
#include <QHash>
#include <QImage>
#include <QJSValue>
#include <QObject>
#include <QPainter>
#include <QPainterPath>
#include <QTransform>

#include <functional>
#include <vector>

class QJSEngine;

namespace Picture::CodeScene {

struct CanvasGradient {
    enum Kind { Linear, Radial, Conic };
    Kind kind = Linear;
    std::vector<double> values;
    QGradientStops stops;
    QBrush brush() const;
};

// The words and beats of the clip being drawn, for the prelude alone (it makes input.words and input.beats of them when a
// script asks). Seconds, divided like the picture's t: what starts at a frame is there in exactly that frame
class Sound : public QObject {
    Q_OBJECT
public:
    explicit Sound(QJSEngine* js) : m_js(js) {}
    void begin(const CodeTimesRef& times, double fps);
    void finish() { m_times = {}; }
    Q_INVOKABLE QString key() const; // the same = the same lists
    Q_INVOKABLE QJSValue words() const; // [{text, start, end}]
    Q_INVOKABLE QJSValue beats() const; // [{t, strong}]

private:
    QJSEngine* m_js;
    CodeTimesRef m_times;
    double m_fps = 25;
};

class Canvas : public QObject {
    Q_OBJECT
    Q_PROPERTY(QJSValue fillStyle READ fillStyle)
    Q_PROPERTY(QJSValue strokeStyle READ strokeStyle)
    Q_PROPERTY(double lineWidth READ lineWidth WRITE setLineWidth)
    Q_PROPERTY(QString lineCap READ lineCap WRITE setLineCap)
    Q_PROPERTY(QString lineJoin READ lineJoin WRITE setLineJoin)
    Q_PROPERTY(double miterLimit READ miterLimit WRITE setMiterLimit)
    Q_PROPERTY(double lineDashOffset READ lineDashOffset WRITE setLineDashOffset)
    Q_PROPERTY(double globalAlpha READ globalAlpha WRITE setGlobalAlpha)
    Q_PROPERTY(QString globalCompositeOperation READ composite WRITE setComposite)
    Q_PROPERTY(QString font READ font WRITE setFont)
    Q_PROPERTY(QString textAlign READ textAlign WRITE setTextAlign)
    Q_PROPERTY(QString textBaseline READ textBaseline WRITE setTextBaseline)
    Q_PROPERTY(QJSValue letterSpacing READ letterSpacing WRITE setLetterSpacing)
    Q_PROPERTY(double shadowBlur READ shadowBlur WRITE setShadowBlur)
    Q_PROPERTY(QString shadowColor READ shadowColor WRITE setShadowColor)
    Q_PROPERTY(double shadowOffsetX READ shadowOffsetX WRITE setShadowOffsetX)
    Q_PROPERTY(double shadowOffsetY READ shadowOffsetY WRITE setShadowOffsetY)

public:
    explicit Canvas(QJSEngine* engine) : m_js(engine) {}

    // One picture: `painter`'s transform maps project pixels to the device. finish() undoes open save()s
    void begin(QPainter* painter, const QHash<QString, QImage>* images);
    void finish();

    QJSValue fillStyle() const { return m.fill.value; }
    QJSValue strokeStyle() const { return m.stroke.value; }
    // `v` as the script gave it; gradient = its number when it is one, else -1
    Q_INVOKABLE void setFill(const QJSValue& v, int gradient) { setPaint(m.fill, v, gradient, "fillStyle"); }
    Q_INVOKABLE void setStroke(const QJSValue& v, int gradient) { setPaint(m.stroke, v, gradient, "strokeStyle"); }
    double lineWidth() const { return m.lineWidth; }
    void setLineWidth(double v) { if (v > 0) m.lineWidth = std::min(v, 1e5); }
    QString lineCap() const;
    void setLineCap(const QString& v);
    QString lineJoin() const;
    void setLineJoin(const QString& v);
    double miterLimit() const { return m.miter; }
    void setMiterLimit(double v) { if (v > 0) m.miter = std::min(v, 1e3); }
    double lineDashOffset() const { return m.dashOffset; }
    void setLineDashOffset(double v);
    double globalAlpha() const { return m.alpha; }
    void setGlobalAlpha(double v) { if (v == v) m.alpha = std::clamp(v, 0.0, 1.0); }
    QString composite() const { return m.composite; }
    void setComposite(const QString& v);
    QString font() const { return m.font; }
    void setFont(const QString& v);
    QString textAlign() const { return m.align; }
    void setTextAlign(const QString& v);
    QString textBaseline() const { return m.baseline; }
    void setTextBaseline(const QString& v);
    QJSValue letterSpacing() const { return m.spacing; }
    void setLetterSpacing(const QJSValue& v);
    double shadowBlur() const { return m.shadowBlur; }
    void setShadowBlur(double v) { if (v >= 0) m.shadowBlur = std::min(v, 400.0); }
    QString shadowColor() const { return m.shadow.name(QColor::HexArgb); }
    void setShadowColor(const QString& v);
    double shadowOffsetX() const { return m.shadowX; }
    void setShadowOffsetX(double v) { if (v == v) m.shadowX = std::clamp(v, -1e5, 1e5); }
    double shadowOffsetY() const { return m.shadowY; }
    void setShadowOffsetY(double v) { if (v == v) m.shadowY = std::clamp(v, -1e5, 1e5); }

    Q_INVOKABLE void save();
    Q_INVOKABLE void restore();
    Q_INVOKABLE void translate(double x, double y);
    Q_INVOKABLE void rotate(double radians);
    Q_INVOKABLE void scale(double x, double y);
    Q_INVOKABLE void transform(double a, double b, double c, double d, double e, double f);
    Q_INVOKABLE void setTransform(double a, double b, double c, double d, double e, double f);
    Q_INVOKABLE void resetTransform();

    Q_INVOKABLE void beginPath();
    Q_INVOKABLE void closePath();
    Q_INVOKABLE void moveTo(double x, double y);
    Q_INVOKABLE void lineTo(double x, double y);
    Q_INVOKABLE void bezierCurveTo(double x1, double y1, double x2, double y2, double x, double y);
    Q_INVOKABLE void quadraticCurveTo(double x1, double y1, double x, double y);
    Q_INVOKABLE void arc(double x, double y, double radius, double from, double to, bool counterclockwise = false);
    Q_INVOKABLE void ellipse(double x, double y, double rx, double ry, double rotation, double from, double to,
                             bool counterclockwise = false);
    Q_INVOKABLE void arcTo(double x1, double y1, double x2, double y2, double radius);
    Q_INVOKABLE void rect(double x, double y, double w, double h);
    Q_INVOKABLE void roundRect(double x, double y, double w, double h, const QJSValue& radii = QJSValue(0));

    Q_INVOKABLE void fill(const QString& rule = QStringLiteral("nonzero"));
    Q_INVOKABLE void stroke();
    Q_INVOKABLE void clip(const QString& rule = QStringLiteral("nonzero"));
    Q_INVOKABLE void fillRect(double x, double y, double w, double h);
    Q_INVOKABLE void strokeRect(double x, double y, double w, double h);
    Q_INVOKABLE void clearRect(double x, double y, double w, double h);
    Q_INVOKABLE void setLineDash(const QJSValue& lengths);
    Q_INVOKABLE QJSValue getLineDash();

    Q_INVOKABLE void fillText(const QString& text, double x, double y, double maxWidth = 0);
    Q_INVOKABLE void strokeText(const QString& text, double x, double y, double maxWidth = 0);
    Q_INVOKABLE QJSValue measureText(const QString& text);

    // Numbers of the picture's gradients
    Q_INVOKABLE int createLinearGradient(double x0, double y0, double x1, double y1);
    Q_INVOKABLE int createRadialGradient(double x0, double y0, double r0, double x1, double y1, double r1);
    Q_INVOKABLE int createConicGradient(double from, double x, double y);
    Q_INVOKABLE void addColorStop(int gradient, double at, const QString& color);

    // The pictures of the project given to the clip, by name: (name, x, y), (name, x, y, w, h) or
    // (name, sx, sy, sw, sh, x, y, w, h)
    Q_INVOKABLE void drawImage(const QString& name, double a, double b, double c = qQNaN(), double d = qQNaN(),
                               double e = qQNaN(), double f = qQNaN(), double g = qQNaN(), double h = qQNaN());
    Q_INVOKABLE QJSValue imageSize(const QString& name);

private:
    struct Paint {
        QJSValue value; // as set
        QColor color = Qt::black;
        int gradient = -1; // its number, -1 = the color
    };
    struct State {
        Paint fill, stroke;
        double lineWidth = 1, miter = 10, alpha = 1, dashOffset = 0;
        Qt::PenCapStyle cap = Qt::FlatCap;
        Qt::PenJoinStyle join = Qt::MiterJoin;
        QList<double> dash;
        QString composite = QStringLiteral("source-over");
        QPainter::CompositionMode mode = QPainter::CompositionMode_SourceOver;
        QString font = QStringLiteral("10px sans-serif"), align = QStringLiteral("start"), baseline = QStringLiteral("alphabetic");
        QJSValue spacing = QStringLiteral("0px");
        double spacingPx = 0;
        double shadowBlur = 0, shadowX = 0, shadowY = 0;
        QColor shadow{0, 0, 0, 0};
        QTransform ctm;
    };
    struct Face { // a font at the reference size
        QFont font;
        double px = 10;
    };

    void error(const QString& what);
    void setPaint(Paint& p, const QJSValue& v, int gradient, const char* name);
    int addGradient(CanvasGradient::Kind kind, std::vector<double> values);
    QBrush brush(const Paint& p) const { return p.gradient >= 0 ? m_gradients[size_t(p.gradient)].brush() : QBrush(p.color); }
    bool usable() const; // the transform can draw (not scaled to nothing)
    void place();        // the path in the coordinates of the current transform
    bool room();         // the path may grow
    void apply(QPainter& p) const;
    // Draws with `paint`, its shadow first; bounds in user coordinates
    void drawShaded(const QRectF& bounds, const std::function<void(QPainter&)>& paint);
    void fillPath(const QPainterPath& path, const Paint& paint);
    void strokePath(const QPainterPath& path);
    QPen pen(double pathLength) const;
    const Face& face(const QString& spec);
    void drawText(const QString& text, double x, double y, double maxWidth, bool stroke);
    const QImage* image(const QString& name);

    QJSEngine* m_js;
    // Between pictures a script has no business here (params are read then); should it get here, it draws on this
    QImage m_nowhere{1, 1, QImage::Format_ARGB32_Premultiplied};
    QPainter m_idle{&m_nowhere};
    QPainter* m_p = &m_idle;
    const QHash<QString, QImage>* m_images = nullptr;
    QTransform m_base;
    State m;
    std::vector<State> m_stack;
    std::vector<CanvasGradient> m_gradients; // of this picture
    QPainterPath m_path;
    QTransform m_pathCtm;
    QHash<QString, Face> m_faces;
    QHash<QPair<qint64, int>, QImage> m_smaller; // pictures halved so often (drawing one much smaller than it is)
};

} // namespace Picture::CodeScene
