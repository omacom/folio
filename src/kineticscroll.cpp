#include "kineticscroll.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QMouseEvent>
#include <QQuickWindow>
#include <QTimer>
#include <QTouchEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr double kObservationWindowMs = 150.0;
constexpr double kEstimatorTauMs = 50.0;
constexpr double kSensitivity = 2.5;
constexpr double kCoastFriction = 4.0;
constexpr double kStopThreshold = 40.0;
constexpr double kMemoryFriction = 0.5;
constexpr double kWheelStepPixels = 96.0;
constexpr double kWheelDurationMs = 110.0;
constexpr double kGestureEndTimeoutMs = 60.0;
constexpr double kFrameIntervalMs = 16.0;
constexpr double kExternalMotionTolerance = 1.5;
constexpr double kEpsilon = 1e-6;

struct Sample {
    double timeMs = 0.0;
    double delta = 0.0;
};

struct AxisState {
    double offset = 0.0;
    double minOffset = 0.0;
    double maxOffset = 0.0;

    std::vector<Sample> samples;
    bool gestureActive = false;

    bool coasting = false;
    double coastX0 = 0.0;
    double coastV0 = 0.0;
    double coastElapsedS = 0.0;

    double memoryV = 0.0;
    double memoryT = 0.0;

    bool wheelAnimating = false;
    double wheelFrom = 0.0;
    double wheelTarget = 0.0;
    double wheelElapsedMs = 0.0;
};

void setBounds(AxisState *s, double min_offset, double max_offset) {
    if (min_offset == s->minOffset && max_offset == s->maxOffset)
        return;

    const double old_offset = s->offset;
    s->minOffset = min_offset;
    s->maxOffset = max_offset;
    s->offset = std::clamp(s->offset, min_offset, max_offset);

    if (s->coasting && s->offset != old_offset)
        s->coasting = false;
    s->wheelFrom = std::clamp(s->wheelFrom, min_offset, max_offset);
    s->wheelTarget = std::clamp(s->wheelTarget, min_offset, max_offset);
}

void update(AxisState *s, double displacement, double t_ms) {
    if (displacement != 0.0)
        s->offset = std::clamp(s->offset - kSensitivity * displacement, s->minOffset, s->maxOffset);
    s->samples.push_back({t_ms, displacement});
}

double estimateVelocity(const std::vector<Sample> &history, double release_t_ms) {
    const double cutoff = release_t_ms - kObservationWindowMs;
    double weighted_disp = 0.0;
    double weighted_time = 0.0;
    bool has_prev = false;
    double prev_t = 0.0;

    const auto add_sample = [&](double t, double delta) {
        if (!has_prev) {
            prev_t = t;
            has_prev = true;
            return;
        }
        const double dt = t - prev_t;
        prev_t = t;
        if (dt <= 0.0)
            return;
        const double weight = std::exp(-(release_t_ms - t) / kEstimatorTauMs);
        weighted_disp += weight * delta;
        weighted_time += weight * dt;
    };

    for (const Sample &sample : history) {
        if (sample.timeMs >= cutoff)
            add_sample(sample.timeMs, sample.delta);
    }
    add_sample(release_t_ms, 0.0);

    if (weighted_time <= 0.0)
        return 0.0;
    return 1000.0 * weighted_disp / weighted_time;
}

void endGesture(AxisState *s, double t_ms) {
    s->gestureActive = false;
    const double u = estimateVelocity(s->samples, t_ms);
    s->samples.clear();

    const double v_new = -kSensitivity * u;
    const double age_s = (t_ms - s->memoryT) / 1000.0;
    const double remembered = s->memoryV * std::exp(-kMemoryFriction * age_s);

    double v0 = v_new;
    if (v_new != 0.0 && remembered != 0.0 && std::signbit(v_new) == std::signbit(remembered))
        v0 = v_new + remembered;

    s->coasting = false;
    if (std::abs(v0) >= kStopThreshold && v_new != 0.0) {
        s->coasting = true;
        s->coastX0 = s->offset;
        s->coastV0 = v0;
        s->coastElapsedS = 0.0;
        s->memoryV = v0;
        s->memoryT = t_ms;
    }
}

bool press(AxisState *s) {
    const bool was_active = s->coasting || s->wheelAnimating;
    s->coasting = false;
    s->wheelAnimating = false;
    return was_active;
}

bool wheel(AxisState *s, int notches) {
    const double step = -static_cast<double>(notches) * kWheelStepPixels;
    double base = s->offset;
    if (s->wheelAnimating) {
        const double dir = s->wheelTarget - s->wheelFrom;
        if (dir == 0.0 || (dir > 0.0 && step > 0.0) || (dir < 0.0 && step < 0.0))
            base = s->wheelTarget;
    }

    const double target = std::clamp(base + step, s->minOffset, s->maxOffset);
    if (std::abs(target - s->offset) < kEpsilon) {
        s->wheelAnimating = false;
        return false;
    }

    s->wheelFrom = s->offset;
    s->wheelTarget = target;
    s->wheelElapsedMs = 0.0;
    s->wheelAnimating = true;
    s->coasting = false;
    return true;
}

void tick(AxisState *s, double dt_s) {
    if (s->wheelAnimating) {
        s->wheelElapsedMs += dt_s * 1000.0;
        const double q = std::min(1.0, s->wheelElapsedMs / kWheelDurationMs);
        const double f = 1.0 - (1.0 - q) * (1.0 - q) * (1.0 - q);
        s->offset = s->wheelFrom + (s->wheelTarget - s->wheelFrom) * f;
        if (q >= 1.0)
            s->wheelAnimating = false;
        return;
    }

    if (!s->coasting)
        return;

    s->coastElapsedS += dt_s;
    const double exp_term = std::exp(-kCoastFriction * s->coastElapsedS);
    const double x = s->coastX0 + (s->coastV0 / kCoastFriction) * (1.0 - exp_term);
    const double v = s->coastV0 * exp_term;

    s->offset = std::clamp(x, s->minOffset, s->maxOffset);
    if (s->offset != x || std::abs(v) < kStopThreshold)
        s->coasting = false;
}

bool isAnimating(const AxisState *s) {
    return s->coasting || s->wheelAnimating;
}

class ScrollHost;

// One application-wide filter coordinates all hosts: a wheel gesture is claimed
// by its dominant axis and locked to that axis for its whole duration, so
// vertical and horizontal scrolling never drive each other.
class ScrollDispatcher final : public QObject {
public:
    static ScrollDispatcher *instance();
    void add(ScrollHost *host);
    void remove(ScrollHost *host);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    bool handleWheel(QObject *watched, QWheelEvent *event);
    bool handlePress(QObject *watched, QEvent *event);
    ScrollHost *findHost(QObject *watched, Qt::Orientation axis, int delta) const;

    std::vector<ScrollHost *> m_hosts;
    bool m_gestureActive = false;
    Qt::Orientation m_gestureAxis = Qt::Vertical;
    ScrollHost *m_gestureHost = nullptr;
    qint64 m_lastWheelMs = 0;
    QElapsedTimer m_clock;

    ScrollDispatcher() { m_clock.start(); }
};

class ScrollHost final : public QObject {
    friend class ScrollDispatcher;

public:
    ScrollHost(QQuickItem *area, bool horizontalOnly)
        : QObject(area), m_area(area), m_horizontalOnly(horizontalOnly) {
        updateBounds();
        m_states[0].offset = value(Qt::Vertical);
        m_states[1].offset = value(Qt::Horizontal);
        m_lastApplied[0] = m_states[0].offset;
        m_lastApplied[1] = m_states[1].offset;
        m_clock.start();

        m_timer.setInterval(static_cast<int>(std::lround(kFrameIntervalMs)));
        m_timer.setTimerType(Qt::PreciseTimer);
        connect(&m_timer, &QTimer::timeout, this, &ScrollHost::tickFrame);

        m_endTimer.setSingleShot(true);
        m_endTimer.setInterval(static_cast<int>(std::lround(kGestureEndTimeoutMs)));
        connect(&m_endTimer, &QTimer::timeout, this, [this]() { finishGesture(m_gestureEndAxis); });

        ScrollDispatcher::instance()->add(this);
    }

    ~ScrollHost() override {
        ScrollDispatcher::instance()->remove(this);
    }

    void setHorizontalOnly(bool horizontalOnly) { m_horizontalOnly = horizontalOnly; }

    bool allows(Qt::Orientation axis) const {
        return !m_horizontalOnly || axis == Qt::Horizontal;
    }

    bool isInArea(QObject *watched) const {
        for (auto *item = qobject_cast<QQuickItem *>(watched); item; item = item->parentItem()) {
            if (item == m_area)
                return true;
        }
        return false;
    }

    bool isPointerInArea(QObject *watched, QEvent *event) const {
        if (!m_area || !m_area->isVisible())
            return false;

        QPointF pos;
        if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick) {
            pos = static_cast<QMouseEvent *>(event)->position();
        } else if (event->type() == QEvent::TouchBegin) {
            const auto *touch = static_cast<QTouchEvent *>(event);
            if (touch->points().isEmpty())
                return false;
            pos = touch->points().at(0).position();
        } else if (event->type() == QEvent::Wheel) {
            pos = static_cast<QWheelEvent *>(event)->position();
        } else {
            return false;
        }

        QQuickWindow *eventWindow = nullptr;
        if (auto *item = qobject_cast<QQuickItem *>(watched)) {
            eventWindow = item->window();
            pos = item->mapToScene(pos);
        } else if (auto *win = qobject_cast<QQuickWindow *>(watched)) {
            eventWindow = win;
        } else {
            return false;
        }

        if (!eventWindow || eventWindow != m_area->window())
            return false;

        return m_area->contains(m_area->mapFromScene(pos));
    }

    bool canScroll(Qt::Orientation axis, int delta = 0) {
        if (!allows(axis) || !m_area || !m_area->isVisible())
            return false;
        updateBounds(axis);
        const AxisState &s = axisState(axis);
        if (s.maxOffset <= s.minOffset + 1.0)
            return false;
        const double current = value(axis);
        if (delta < 0)
            return current < s.maxOffset - 0.5;
        if (delta > 0)
            return current > s.minOffset + 0.5;
        return true;
    }

    void stopCoasting() {
        m_endTimer.stop();
        bool was_active = false;
        for (int i = 0; i < 2; ++i) {
            AxisState *s = &m_states[i];
            if (press(s)) {
                was_active = true;
                applyOffset(i == 0 ? Qt::Vertical : Qt::Horizontal);
            }
            s->gestureActive = false;
            s->samples.clear();
        }
        if (was_active) {
            cancelFlick();
            m_timer.stop();
        }
    }

    void cancelGestureAndCoast() {
        stopCoasting();
        m_states[0].memoryV = 0.0;
        m_states[1].memoryV = 0.0;
    }

    bool handlePress() {
        m_endTimer.stop();
        bool handled = false;
        for (int i = 0; i < 2; ++i) {
            AxisState *s = &m_states[i];
            const bool was_active = press(s);
            s->gestureActive = false;
            s->samples.clear();
            s->memoryV = 0.0;
            if (was_active) {
                handled = true;
                applyOffset(i == 0 ? Qt::Vertical : Qt::Horizontal);
            }
        }
        if (handled) {
            cancelFlick();
            m_timer.stop();
        }
        return handled;
    }

    bool handleWheel(QWheelEvent *event, Qt::Orientation axis) {
        updateBounds(axis);
        AxisState *s = &axisState(axis);

        if (event->phase() == Qt::ScrollMomentum) {
            cancelGestureAndCoast();
            return false;
        }

        const QPoint pixel = event->pixelDelta();
        const QPoint angle = event->angleDelta();
        const int delta_pixel = axis == Qt::Horizontal ? pixel.x() : pixel.y();
        const int delta_angle = axis == Qt::Horizontal ? angle.x() : angle.y();
        const bool end_phase = event->phase() == Qt::ScrollEnd;
        const bool has_phase = event->phase() != Qt::NoScrollPhase;
        const bool has_pixel = delta_pixel != 0;
        const bool has_angle = delta_angle != 0;
        const bool discrete = !s->gestureActive && !has_phase && !has_pixel && has_angle && (delta_angle % 120 == 0);

        if (event->phase() == Qt::ScrollBegin && !s->gestureActive)
            beginGesture(axis);

        if (discrete) {
            s->offset = value(axis);
            if (!wheel(s, delta_angle / 120))
                return false;
            cancelFlick();
            ensureTimer();
            applyOffset(axis);
        } else if (has_pixel || has_angle || (s->gestureActive && has_phase)) {
            const double delta = has_pixel ? static_cast<double>(delta_pixel) : static_cast<double>(delta_angle) / 8.0;
            if (!s->gestureActive)
                beginGesture(axis);
            update(s, delta, nowMs());
            applyOffset(axis);

            if (end_phase)
                finishGesture(axis);
            else if (!has_phase) {
                m_gestureEndAxis = axis;
                m_endTimer.start();
            } else {
                m_endTimer.stop();
            }
        } else {
            return false;
        }

        event->accept();
        return true;
    }

private:
    AxisState &axisState(Qt::Orientation axis) { return axis == Qt::Horizontal ? m_states[1] : m_states[0]; }
    const AxisState &axisState(Qt::Orientation axis) const { return axis == Qt::Horizontal ? m_states[1] : m_states[0]; }

    double value(Qt::Orientation axis) const {
        return m_area->property(axis == Qt::Horizontal ? "contentX" : "contentY").toDouble();
    }

    void cancelFlick() {
        QMetaObject::invokeMethod(m_area, "cancelFlick");
    }

    void updateBounds(Qt::Orientation axis) {
        const bool horizontal = axis == Qt::Horizontal;
        const double origin = m_area->property(horizontal ? "originX" : "originY").toDouble();
        const double min_offset = origin - m_area->property(horizontal ? "leftMargin" : "topMargin").toDouble();
        const double max_offset = origin + m_area->property(horizontal ? "contentWidth" : "contentHeight").toDouble()
            - (horizontal ? m_area->width() : m_area->height())
            + m_area->property(horizontal ? "rightMargin" : "bottomMargin").toDouble();
        setBounds(&axisState(axis), min_offset, std::max(min_offset, max_offset));
    }

    void updateBounds() {
        updateBounds(Qt::Vertical);
        updateBounds(Qt::Horizontal);
    }

    double nowMs() {
        return static_cast<double>(m_clock.nsecsElapsed()) / 1000000.0;
    }

    void beginGesture(Qt::Orientation axis) {
        m_endTimer.stop();
        AxisState *s = &axisState(axis);
        s->offset = value(axis);
        cancelFlick();
        s->wheelAnimating = false;
        s->coasting = false;
        s->samples.clear();
        s->gestureActive = true;
    }

    void finishGesture(Qt::Orientation axis) {
        AxisState *s = &axisState(axis);
        if (!s->gestureActive)
            return;
        m_endTimer.stop();
        endGesture(s, nowMs());
        applyOffset(axis);
        if (isAnimating(s))
            ensureTimer();
        else
            m_timer.stop();
    }

    void tickFrame() {
        const double now = nowMs();
        const double dt_s = std::min(now - m_lastTickMs, 4.0 * kFrameIntervalMs) / 1000.0;
        m_lastTickMs = now;

        updateBounds();
        for (int i = 0; i < 2; ++i) {
            const Qt::Orientation axis = i == 0 ? Qt::Vertical : Qt::Horizontal;
            AxisState *s = &m_states[i];
            const double current = value(axis);
            if (!isAnimating(s) || std::abs(current - m_lastApplied[i]) > kExternalMotionTolerance) {
                press(s);
                s->offset = current;
                m_lastApplied[i] = current;
            } else {
                tick(s, dt_s);
                applyOffset(axis);
            }
        }
        if (!isAnimating(&m_states[0]) && !isAnimating(&m_states[1]))
            m_timer.stop();
    }

    void applyOffset(Qt::Orientation axis) {
        const int i = axis == Qt::Horizontal ? 1 : 0;
        m_area->setProperty(axis == Qt::Horizontal ? "contentX" : "contentY", m_states[i].offset);
        m_states[i].offset = m_lastApplied[i] = value(axis);
    }

    void ensureTimer() {
        if (m_timer.isActive())
            return;
        m_lastTickMs = nowMs();
        m_timer.start();
    }

    QQuickItem *m_area;
    bool m_horizontalOnly;
    AxisState m_states[2];
    QTimer m_timer;
    QTimer m_endTimer;
    QElapsedTimer m_clock;
    double m_lastApplied[2] = {0.0, 0.0};
    double m_lastTickMs = 0.0;
    Qt::Orientation m_gestureEndAxis = Qt::Vertical;
};

ScrollDispatcher *ScrollDispatcher::instance() {
    static ScrollDispatcher dispatcher;
    return &dispatcher;
}

void ScrollDispatcher::add(ScrollHost *host) {
    const bool first = m_hosts.empty();
    m_hosts.push_back(host);
    if (first)
        QCoreApplication::instance()->installEventFilter(this);
}

void ScrollDispatcher::remove(ScrollHost *host) {
    if (m_gestureHost == host)
        m_gestureHost = nullptr;
    m_hosts.erase(std::remove(m_hosts.begin(), m_hosts.end(), host), m_hosts.end());
    if (m_hosts.empty())
        QCoreApplication::instance()->removeEventFilter(this);
}

bool ScrollDispatcher::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::Wheel)
        return handleWheel(watched, static_cast<QWheelEvent *>(event));

    const bool is_press = event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick
        || event->type() == QEvent::TouchBegin;
    if (is_press)
        return handlePress(watched, event);

    return false;
}

int axisDelta(const QPoint &pixel, const QPoint &angle, Qt::Orientation axis) {
    const int p = axis == Qt::Horizontal ? pixel.x() : pixel.y();
    if (p != 0)
        return p;
    return (axis == Qt::Horizontal ? angle.x() : angle.y()) / 8;
}

QQuickWindow *watchedWindow(QObject *watched) {
    if (auto *item = qobject_cast<QQuickItem *>(watched))
        return item->window();
    return qobject_cast<QQuickWindow *>(watched);
}

int axisDirection(const QPoint &pixel, const QPoint &angle, Qt::Orientation axis) {
    const int p = axis == Qt::Horizontal ? pixel.x() : pixel.y();
    if (p != 0)
        return p;
    return axis == Qt::Horizontal ? angle.x() : angle.y();
}

bool ScrollDispatcher::handleWheel(QObject *watched, QWheelEvent *event) {
    // Ctrl+wheel is reserved for zoom handlers inside the view.
    if (event->modifiers() & Qt::ControlModifier)
        return false;

    const Qt::ScrollPhase phase = event->phase();
    const QPoint pixel = event->pixelDelta();
    const QPoint angle = event->angleDelta();
    const int dx = std::abs(axisDelta(pixel, angle, Qt::Horizontal));
    const int dy = std::abs(axisDelta(pixel, angle, Qt::Vertical));
    const qint64 now = static_cast<qint64>(m_clock.nsecsElapsed() / 1000000);
    QQuickWindow *eventWin = watchedWindow(watched);

    if (m_gestureHost) {
        const bool alive = std::find(m_hosts.begin(), m_hosts.end(), m_gestureHost) != m_hosts.end();
        if (!alive || !m_gestureHost->m_area || !m_gestureHost->m_area->isVisible()
            || (eventWin && m_gestureHost->m_area->window() != eventWin)) {
            m_gestureHost = nullptr;
            m_gestureActive = false;
        }
    }

    // Platform already supplies OS momentum (e.g. macOS): clear any pending
    // gesture or custom coast and leave the event for Qt to handle natively.
    if (phase == Qt::ScrollMomentum) {
        if (m_gestureHost)
            m_gestureHost->cancelGestureAndCoast();
        for (auto *host : m_hosts) {
            if (host->isInArea(watched) || host->isPointerInArea(watched, event))
                host->cancelGestureAndCoast();
        }
        m_gestureActive = false;
        m_gestureHost = nullptr;
        return false;
    }

    const bool is_discrete = phase == Qt::NoScrollPhase && pixel.isNull()
        && !angle.isNull() && (angle.x() % 120 == 0) && (angle.y() % 120 == 0);
    if (is_discrete) {
        m_gestureActive = false;
        m_gestureHost = nullptr;
        const Qt::Orientation axis = dx > dy ? Qt::Horizontal : Qt::Vertical;
        const int dir = axisDirection(pixel, angle, axis);
        if (ScrollHost *host = findHost(watched, axis, dir))
            return host->handleWheel(event, axis);
        return false;
    }

    const bool end = phase == Qt::ScrollEnd;
    const bool had_gesture = m_gestureActive;

    // A zero-delta ScrollBegin arrives as fingers first touch the pad: stop any
    // running coast right away, even before there is a delta to pick an axis.
    if (phase == Qt::ScrollBegin && dx == 0 && dy == 0) {
        for (auto *host : m_hosts) {
            if (host->isInArea(watched) || host->isPointerInArea(watched, event))
                host->stopCoasting();
        }
        m_gestureActive = false;
        m_gestureHost = nullptr;
        return false;
    }

    Qt::Orientation axis;
    if (dx == 0 && dy == 0) {
        if (!m_gestureActive || !end)
            return false;
        axis = m_gestureAxis;
    } else {
        const bool lost_pointer = phase == Qt::NoScrollPhase && m_gestureHost
            && !m_gestureHost->isInArea(watched) && !m_gestureHost->isPointerInArea(watched, event);
        const bool new_gesture = !m_gestureActive || phase == Qt::ScrollBegin || lost_pointer
            || (phase == Qt::NoScrollPhase && now - m_lastWheelMs > 120);
        if (new_gesture) {
            m_gestureAxis = dx > dy ? Qt::Horizontal : Qt::Vertical;
            m_gestureHost = nullptr;
        }
        m_gestureActive = true;
        axis = m_gestureAxis;
        m_lastWheelMs = now;
    }
    if (end)
        m_gestureActive = false;

    // Qt Quick's delivery agent may send a zero-delta ScrollEnd straight to
    // the window instead of the item that received the gesture.
    if (dx == 0 && dy == 0) {
        if (end && had_gesture && m_gestureHost) {
            const bool handled = m_gestureHost->handleWheel(event, axis);
            m_gestureHost = nullptr;
            return handled;
        }
        return false;
    }

    if (!m_gestureHost || !m_gestureHost->allows(axis))
        m_gestureHost = findHost(watched, axis, axisDirection(pixel, angle, axis));
    if (m_gestureHost)
        return m_gestureHost->handleWheel(event, axis);
    return false;
}

bool ScrollDispatcher::handlePress(QObject *watched, QEvent *event) {
    bool handled = false;
    for (auto *host : m_hosts) {
        if (host->isInArea(watched) || host->isPointerInArea(watched, event)) {
            if (host == m_gestureHost) {
                m_gestureHost = nullptr;
                m_gestureActive = false;
            }
            if (host->handlePress())
                handled = true;
        }
    }
    if (handled)
        event->accept();
    return handled;
}

int itemDepth(QQuickItem *item) {
    int depth = 0;
    for (; item; item = item->parentItem())
        ++depth;
    return depth;
}

ScrollHost *ScrollDispatcher::findHost(QObject *watched, Qt::Orientation axis, int delta) const {
    ScrollHost *best = nullptr;
    bool bestCanScroll = false;
    for (auto *host : m_hosts) {
        if (!host->allows(axis) || !host->m_area || !host->m_area->isVisible() || !host->isInArea(watched))
            continue;
        const bool canScroll = host->canScroll(axis, delta);
        // Prefer the innermost host that can actually scroll on this axis and
        // direction, so horizontal gestures over a vertical list reach the
        // columns and vertical gestures at a list edge reach an outer dialog.
        if (!best || (canScroll && !bestCanScroll)
            || (canScroll == bestCanScroll && itemDepth(host->m_area) > itemDepth(best->m_area))) {
            best = host;
            bestCanScroll = canScroll;
        }
    }
    return best;
}

} // namespace

KineticScroll::KineticScroll(QObject *parent) : QObject(parent) {}

KineticScroll::~KineticScroll() {
    delete m_host;
}

void KineticScroll::setTarget(QQuickItem *target) {
    if (m_target == target)
        return;
    delete m_host;
    m_host = nullptr;
    m_target = target;
    if (m_target) {
        if (!m_target->inherits("QQuickFlickable")) {
            qWarning("KineticScroll.target expects a Flickable, ListView or GridView");
            m_target = nullptr;
        } else {
            m_host = new ScrollHost(m_target, m_horizontal);
        }
    }
    emit targetChanged();
}

void KineticScroll::setHorizontal(bool horizontal) {
    if (m_horizontal == horizontal)
        return;
    m_horizontal = horizontal;
    if (m_host)
        static_cast<ScrollHost *>(m_host)->setHorizontalOnly(horizontal);
    emit horizontalChanged();
}
