#pragma once

#include "widgets/intensitywindow.h"

#include <QSpinBox>
#include <QTimer>
#include <QToolButton>
#include <QWidget>

#include <array>
#include <cstdint>
#include <functional>

/* The cumulative histogram of the image on screen, with the window's black and white points
 * drawn over it as handles. Dragging moves whichever handle is nearer; dragging one past the
 * other inverts the image. */
class IntensityWindowPlot : public QWidget {
    Q_OBJECT
public:
    explicit IntensityWindowPlot(QWidget * parent = nullptr);
    void setHistogram(const intensitywindow::Histogram & histogram);
    void setWindow(const intensitywindow::Window & window);
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void dragged(double black, double white);

protected:
    void paintEvent(QPaintEvent * event) override;
    void mousePressEvent(QMouseEvent * event) override;
    void mouseMoveEvent(QMouseEvent * event) override;
    void mouseReleaseEvent(QMouseEvent * event) override;

private:
    enum class Handle { None, Black, White };
    QRectF plotRect() const;
    double xOf(double value) const;
    int valueAt(double x) const;
    Handle handleAt(double x, bool nearestAnyway) const;
    void dragTo(double x);

    intensitywindow::Histogram histogram{};
    std::array<double, intensitywindow::MAX_VALUE + 1> cumulative{};
    std::uint64_t voxels{0};
    intensitywindow::Window window;
    Handle dragging{Handle::None};
};

/* Replaces the bias and range delta sliders of the Layers panel. Besides the plot: the black
 * and white points as numbers, and buttons that set them from the image on screen (its
 * smallest to largest value, or the 1st to 99th or 5th to 95th percentile), reset them to the
 * full range, or swap them. The histogram is refreshed while the widget is shown. */
class IntensityWindowWidget : public QWidget {
    Q_OBJECT
public:
    explicit IntensityWindowWidget(QWidget * parent = nullptr);
    void setHistogramSource(std::function<intensitywindow::Histogram()> source);
    // shows `window` without emitting windowChanged
    void setWindow(const intensitywindow::Window & window);
    intensitywindow::Window window() const { return current; }
    void refreshHistogram();
    /* A "default" button, for a layer's window: shown at all if `shown`, enabled if the layer
     * has a window of its own to forget. Hidden unless asked for. */
    void showDefaultButton(bool shown, bool enabled);

signals:
    void windowChanged(double black, double white);
    void defaultRequested();

protected:
    void showEvent(QShowEvent * event) override;
    void hideEvent(QHideEvent * event) override;

private:
    void apply(const intensitywindow::Window & window);
    void fitTo(double lowFraction, double highFraction);

    IntensityWindowPlot plot;
    QSpinBox blackSpin;
    QSpinBox whiteSpin;
    QToolButton minMaxButton;
    QToolButton percentile1Button;
    QToolButton percentile5Button;
    QToolButton fullButton;
    QToolButton invertButton;
    QToolButton defaultButton;
    QTimer refreshTimer;
    std::function<intensitywindow::Histogram()> source;
    intensitywindow::Histogram histogram{};
    intensitywindow::Window current;
};
