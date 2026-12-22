#include "intensitywindowwidget.h"

#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

using namespace intensitywindow;

namespace {
const QColor background{30, 30, 30};
const QColor histogramFill{85, 85, 85};
const QColor cumulativeLine{225, 225, 225};
const QColor accent{255, 190, 40};// the transfer ramp and the handles
const QColor clipped{0, 0, 0, 120};// shade over values outside the window
constexpr int margin = 7;// room for the handles' grips
constexpr double grabDistance = 6;// px
}

IntensityWindowPlot::IntensityWindowPlot(QWidget * parent) : QWidget(parent) {
    setMouseTracking(true);// cursor feedback over the handles
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setToolTip(tr("Cumulative histogram of this layer's values on screen. "
                  "Drag to move the black or white point, whichever is nearer; "
                  "drag one past the other to invert."));
}

QSize IntensityWindowPlot::sizeHint() const {
    return {360, 110};
}

QSize IntensityWindowPlot::minimumSizeHint() const {
    return {160, 110};
}

void IntensityWindowPlot::setHistogram(const Histogram & newHistogram) {
    if (newHistogram == histogram) {
        return;
    }
    histogram = newHistogram;
    cumulative = cumulativeFractions(histogram);
    voxels = total(histogram);
    update();
}

void IntensityWindowPlot::setWindow(const Window & newWindow) {
    if (newWindow == window) {
        return;
    }
    window = newWindow;
    update();
}

QRectF IntensityWindowPlot::plotRect() const {
    return QRectF(rect()).adjusted(margin, margin, -margin, -margin);
}

double IntensityWindowPlot::xOf(const double value) const {
    const auto plot = plotRect();
    return plot.left() + value / MAX_VALUE * plot.width();
}

int IntensityWindowPlot::valueAt(const double x) const {
    const auto plot = plotRect();
    const auto value = std::lround((x - plot.left()) / plot.width() * MAX_VALUE);
    return static_cast<int>(std::clamp<long>(value, 0, MAX_VALUE));
}

IntensityWindowPlot::Handle IntensityWindowPlot::handleAt(const double x, const bool nearestAnyway) const {
    const auto toBlack = std::abs(x - xOf(window.black));
    const auto toWhite = std::abs(x - xOf(window.white));
    if (!nearestAnyway && std::min(toBlack, toWhite) > grabDistance) {
        return Handle::None;
    }
    if (toBlack == toWhite) {// on top of each other: take the one on the side the pointer is
        return (x < xOf(window.black)) == (window.black <= window.white) ? Handle::Black : Handle::White;
    }
    return toBlack < toWhite ? Handle::Black : Handle::White;
}

void IntensityWindowPlot::dragTo(const double x) {
    auto moved = window;
    (dragging == Handle::Black ? moved.black : moved.white) = valueAt(x);
    if (!(moved == window)) {
        window = moved;
        update();
        emit dragged(window.black, window.white);
    }
}

void IntensityWindowPlot::mousePressEvent(QMouseEvent * event) {
    if (event->button() == Qt::LeftButton) {
        dragging = handleAt(event->localPos().x(), true);// a click anywhere moves the nearer point there
        dragTo(event->localPos().x());
    }
}

void IntensityWindowPlot::mouseMoveEvent(QMouseEvent * event) {
    if (dragging != Handle::None && (event->buttons() & Qt::LeftButton)) {
        dragTo(event->localPos().x());
    } else {
        setCursor(handleAt(event->localPos().x(), false) != Handle::None ? Qt::SizeHorCursor : Qt::ArrowCursor);
    }
}

void IntensityWindowPlot::mouseReleaseEvent(QMouseEvent * event) {
    if (event->button() == Qt::LeftButton) {
        dragging = Handle::None;
    }
}

void IntensityWindowPlot::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const auto plot = plotRect();
    painter.fillRect(plot, isEnabled() ? background : background.lighter(150));
    const auto yOf = [&plot](const double fraction){ return plot.bottom() - fraction * plot.height(); };

    if (voxels == 0) {
        painter.setPen(palette().color(QPalette::Disabled, QPalette::WindowText));
        painter.drawText(plot, Qt::AlignCenter, isEnabled() ? tr("no image data on screen") : QString{});
    } else {
        // the histogram itself, faint and square-root scaled so that sparse tails still show
        const auto peak = static_cast<double>(*std::max_element(std::begin(histogram), std::end(histogram)));
        QPainterPath bars;
        bars.moveTo(xOf(0), plot.bottom());
        for (int value{0}; value <= MAX_VALUE; ++value) {
            const auto height = std::sqrt(static_cast<double>(histogram[value]) / peak);
            const auto halfStep = 0.5 * plot.width() / MAX_VALUE;
            bars.lineTo(std::max(plot.left(), xOf(value) - halfStep), yOf(height));
            bars.lineTo(std::min(plot.right(), xOf(value) + halfStep), yOf(height));
        }
        bars.lineTo(xOf(MAX_VALUE), plot.bottom());
        bars.closeSubpath();
        painter.fillPath(bars, histogramFill);
        // the cumulative histogram
        QPolygonF line;
        for (int value{0}; value <= MAX_VALUE; ++value) {
            line << QPointF(xOf(value), yOf(cumulative[value]));
        }
        painter.setPen(QPen(cumulativeLine, 1.5));
        painter.drawPolyline(line);
    }

    // values the window clips
    const auto lowX = xOf(window.low()), highX = xOf(window.high());
    painter.fillRect(QRectF(QPointF(plot.left(), plot.top()), QPointF(lowX, plot.bottom())), clipped);
    painter.fillRect(QRectF(QPointF(highX, plot.top()), QPointF(plot.right(), plot.bottom())), clipped);

    // the transfer function: black up to the black point, a ramp, white from the white point
    const auto atLow = window.inverted() ? 1.0 : 0.0;
    painter.setPen(QPen(isEnabled() ? accent : accent.darker(160), 1.5));
    painter.drawPolyline(QPolygonF(QVector<QPointF>{QPointF(plot.left(), yOf(atLow)), QPointF(lowX, yOf(atLow)), QPointF(highX, yOf(1 - atLow)), QPointF(plot.right(), yOf(1 - atLow))}));

    // handles: a line each, with a grip filled the colour the point shows
    for (const auto & [value, fill] : {std::pair{window.black, QColor(Qt::black)}, std::pair{window.white, QColor(Qt::white)}}) {
        const auto x = xOf(value);
        painter.setPen(QPen(isEnabled() ? accent : accent.darker(160), 1.5));
        painter.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        painter.setBrush(fill);
        painter.drawPolygon(QPolygonF(QVector<QPointF>{QPointF(x - margin + 1, rect().top() + 1), QPointF(x + margin - 1, rect().top() + 1), QPointF(x, plot.top() + 3)}));
        painter.drawPolygon(QPolygonF(QVector<QPointF>{QPointF(x - margin + 1, rect().bottom() - 1), QPointF(x + margin - 1, rect().bottom() - 1), QPointF(x, plot.bottom() - 3)}));
    }
}

IntensityWindowWidget::IntensityWindowWidget(QWidget * parent) : QWidget(parent) {
    for (auto * spin : {&blackSpin, &whiteSpin}) {
        spin->setRange(0, MAX_VALUE);
        spin->setKeyboardTracking(false);// typing 123 is one change, not three
        spin->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);// the buttons give way first
    }
    minMaxButton.setText(tr("min–max"));
    percentile1Button.setText(tr("1–99%"));
    percentile5Button.setText(tr("5–95%"));
    fullButton.setText(tr("full"));
    invertButton.setText(tr("invert"));
    defaultButton.setText(tr("default"));
    defaultButton.hide();
    blackSpin.setPrefix(tr("black "));
    whiteSpin.setPrefix(tr("white "));
    blackSpin.setToolTip(tr("Values at or below this show black"));
    whiteSpin.setToolTip(tr("Values at or above this show white"));
    minMaxButton.setToolTip(tr("From the darkest to the brightest value on screen"));
    percentile1Button.setToolTip(tr("From the 1st to the 99th percentile of the values on screen"));
    percentile5Button.setToolTip(tr("From the 5th to the 95th percentile of the values on screen"));
    fullButton.setToolTip(tr("Reset: 0 shows black and 255 white, as with no adjustment"));
    invertButton.setToolTip(tr("Swap the black and white points"));
    defaultButton.setToolTip(tr("Forget this layer's own window and use the default one from Preferences ▸ Dataset & Segmentation"));

    auto * buttons = new QHBoxLayout;
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->addWidget(&blackSpin);
    buttons->addStretch();
    for (auto * button : {&minMaxButton, &percentile1Button, &percentile5Button, &fullButton, &invertButton, &defaultButton}) {
        buttons->addWidget(button);
    }
    buttons->addStretch();
    buttons->addWidget(&whiteSpin);
    auto * layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(&plot);
    layout->addLayout(buttons);
    setWindow(current);

    QObject::connect(&plot, &IntensityWindowPlot::dragged, this, [this](const double black, const double white){
        apply({black, white});
    });
    QObject::connect(&blackSpin, qOverload<int>(&QSpinBox::valueChanged), this, [this](const int value){
        apply({static_cast<double>(value), current.white});
    });
    QObject::connect(&whiteSpin, qOverload<int>(&QSpinBox::valueChanged), this, [this](const int value){
        apply({current.black, static_cast<double>(value)});
    });
    QObject::connect(&minMaxButton, &QToolButton::clicked, this, [this]{ fitTo(0, 1); });
    QObject::connect(&percentile1Button, &QToolButton::clicked, this, [this]{ fitTo(0.01, 0.99); });
    QObject::connect(&percentile5Button, &QToolButton::clicked, this, [this]{ fitTo(0.05, 0.95); });
    QObject::connect(&fullButton, &QToolButton::clicked, this, [this]{ apply(Window{}); });
    QObject::connect(&invertButton, &QToolButton::clicked, this, [this]{ apply({current.white, current.black}); });
    QObject::connect(&defaultButton, &QToolButton::clicked, this, &IntensityWindowWidget::defaultRequested);

    refreshTimer.setInterval(300);
    QObject::connect(&refreshTimer, &QTimer::timeout, this, &IntensityWindowWidget::refreshHistogram);
}

void IntensityWindowWidget::showDefaultButton(const bool shown, const bool enabled) {
    defaultButton.setVisible(shown);
    defaultButton.setEnabled(enabled);
}

void IntensityWindowWidget::setHistogramSource(std::function<Histogram()> newSource) {
    source = std::move(newSource);
    refreshHistogram();
}

void IntensityWindowWidget::setWindow(const Window & window) {
    current = window;
    const QSignalBlocker blockBlack{blackSpin}, blockWhite{whiteSpin};
    blackSpin.setValue(static_cast<int>(std::lround(window.black)));
    whiteSpin.setValue(static_cast<int>(std::lround(window.white)));
    plot.setWindow(window);
}

void IntensityWindowWidget::apply(const Window & window) {
    if (window == current) {
        return;
    }
    setWindow(window);
    emit windowChanged(window.black, window.white);
}

void IntensityWindowWidget::fitTo(const double lowFraction, const double highFraction) {
    refreshHistogram();// what is on screen now, not up to a refresh ago
    if (const auto range = quantileRange(histogram, lowFraction, highFraction)) {
        apply(windowOver(*range, current));
    }
}

void IntensityWindowWidget::refreshHistogram() {
    if (!source || visibleRegion().isEmpty()) {// a collapsed Layers options section is still "visible"
        return;
    }
    histogram = source();
    plot.setHistogram(histogram);
    const bool any = total(histogram) != 0;
    for (auto * button : {&minMaxButton, &percentile1Button, &percentile5Button}) {
        button->setEnabled(any);
    }
}

void IntensityWindowWidget::showEvent(QShowEvent * event) {
    QWidget::showEvent(event);
    refreshTimer.start();
    refreshHistogram();
}

void IntensityWindowWidget::hideEvent(QHideEvent * event) {
    refreshTimer.stop();
    QWidget::hideEvent(event);
}
