// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "ui/Scopes.h"

#include <QElapsedTimer>
#include <QImage>
#include <QRect>
#include <QString>
#include <QVector>
#include <QWidget>

class QComboBox;
class QScreen;
class QThread;
class QTimer;
class QToolButton;

// Scopes on the Color page (like DaVinci's scope panel): one scope at a time, chosen in the header
// (Waveform, Parade, Vectorscope, Histogram; remembered in QSettings). Fed with every preview frame (after the
// grade); the analysis runs on a worker thread. While a frame is being analysed newer frames only replace the
// pending one (the latest wins), and at most ~25 analyses per second run -> playback is not slowed down.
// Hidden panels do not analyse at all; showing the panel analyses the last frame.
class ScopesPanel : public QWidget {
    Q_OBJECT
public:
    explicit ScopesPanel(QWidget* parent = nullptr);
    ~ScopesPanel() override;

    Scopes::Type type() const { return m_type; }
    void setType(Scopes::Type type);
    // Last finished analysis (for tests)
    const Scopes::Data& data() const { return m_data; }
    // An analysis runs or a newer frame waits for the throttle (for tests)
    bool busy() const;

    // Zoom state of the active scope type (1..8, per type, not saved)
    double zoom() const;
    void setZoom(double zoom, double normCenterX = 0.5, double normCenterY = 0.5);
    void resetZoom();
    // Visible normalized [0, 1] viewport (Waveform/Parade/Overlay: full width, zoomed Y; Histogram: zoomed X; Vectorscope: 2D)
    QRectF visibleNormRect() const;
    // Scope value under a ScopeView widget coordinate: (fx, v) for Wave/Parade/Overlay, (v, fy) for Histogram, (cb, cr) for Vectorscope
    QPointF valueAt(const QPointF& viewPos) const;
    // Major 10-bit code labels currently visible on the graticule (empty for Vectorscope)
    QVector<int> graticuleLabels() const;
    // Indicator text shown when zoomed (e.g. "x2.0" / "x2,0"), empty at 1x
    QString zoomIndicatorText() const;
    QWidget* viewWidget() const;

    // Detached window state reflected by the header button (owned by the host window)
    bool isDetached() const { return m_detached; }
    void setDetached(bool detached);

public slots:
    void setFrame(const QImage& frame);

signals:
    void analysed(); // a result arrived (tests)
    void detachRequested(bool detached);

protected:
    void showEvent(QShowEvent* e) override;

private:
    void dispatch();
    void onResult(const Scopes::Data& data, const QImage& trace, Scopes::AnalysisSize size);
    Scopes::AnalysisSize targetAnalysisSize() const;

    class ScopeView* m_view;
    QComboBox* m_combo;
    QToolButton* m_detachBtn;
    QThread* m_thread;
    QObject* m_worker; // lives in m_thread, runs the analysis
    QTimer* m_throttle;
    QElapsedTimer m_sinceDispatch;
    Scopes::Type m_type = Scopes::Type::Waveform;
    Scopes::AnalysisSize m_lastSize;
    QImage m_frame;         // newest frame
    bool m_pending = false; // m_frame not analysed yet
    bool m_busy = false;
    bool m_detached = false;
    Scopes::Data m_data;
};

// Top-level host window for a detached ScopesPanel. Remembers its geometry and screen in QSettings and falls back to
// the main window's screen when the saved monitor is gone. Closing the window asks the host to reattach the panel.
class ScopesWindow : public QWidget {
    Q_OBJECT
public:
    struct ScreenInfo {
        QString name;
        QRect available;
    };

    explicit ScopesWindow(QWidget* parent = nullptr);
    ~ScopesWindow() override = default;

    void setPanel(ScopesPanel* panel);
    ScopesPanel* takePanel();
    ScopesPanel* panel() const { return m_panel; }

    static QRect placeGeometry(const QRect& savedRect, const QString& savedScreen,
                               const QVector<ScreenInfo>& screens, const QRect& fallbackAvailable);
    static QRect loadSavedRect();
    static QString loadSavedScreen();
    void restorePlacement(QScreen* fallbackScreen);
    void savePlacement() const;
    void setClosingForHost(bool on) { m_closingForHost = on; }

signals:
    void reattachRequested();

protected:
    void closeEvent(QCloseEvent* e) override;
    void moveEvent(QMoveEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;

private:
    ScopesPanel* m_panel = nullptr;
    bool m_closingForHost = false;
    bool m_placed = false;
};
