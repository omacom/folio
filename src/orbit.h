#pragma once

#include <array>
#include <cmath>

#include <QtMath>

// Where the camera sits around a model, as on a turntable: it circles the
// model's upright axis and tips over it, but never rolls. Angles are in
// degrees; distances are in units of the one that fits the model in the
// window, so they hold for a model of any size.
struct Orbit {
    using Vector = std::array<double, 3>;

    double turn = -45;
    double tilt = 20;
    double distance = 1;
    // How far the point looked at has been moved from the model's middle.
    Vector pan{0, 0, 0};

    // F3D's own field of view, top to bottom.
    static constexpr double kViewAngle = 30;

    bool operator==(const Orbit &o) const {
        return turn == o.turn && tilt == o.tilt && distance == o.distance && pan == o.pan;
    }

    // From the point looked at towards the camera, with z up.
    Vector towardsCamera() const {
        const double a = qDegreesToRadians(turn), e = qDegreesToRadians(tilt);
        return {std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::sin(e)};
    }

    // A drag over the whole height of the view is half a turn. The model
    // follows the pointer. Straight up or down there's no telling which way
    // is up, so the tilt stops just short of it.
    void rotate(double dx, double dy, double height) {
        if (height <= 0)
            return;
        turn = std::remainder(turn - dx / height * 180, 360);
        tilt = qBound(-89.0, tilt + dy / height * 180, 89.0);
    }

    // Moves the model by as much as the pointer moved, at its middle.
    void drag(double dx, double dy, double height) {
        if (height <= 0)
            return;
        const double a = qDegreesToRadians(turn), e = qDegreesToRadians(tilt);
        const double unit = 2 * distance * std::tan(qDegreesToRadians(kViewAngle / 2)) / height;
        const Vector right{-std::sin(a), std::cos(a), 0};
        const Vector up{-std::sin(e) * std::cos(a), -std::sin(e) * std::sin(a), std::cos(e)};
        for (int i = 0; i < 3; ++i)
            pan[i] += (dy * up[i] - dx * right[i]) * unit;
    }

    void zoomBy(double factor) {
        if (factor > 0)
            distance = qBound(0.02, distance / factor, 20.0);
    }

    // CAD and printing formats have z up, as the angles here do; the others
    // have y up.
    static Vector toWorld(const Vector &v, bool yUp) {
        return yUp ? Vector{v[0], v[2], -v[1]} : v;
    }
};
