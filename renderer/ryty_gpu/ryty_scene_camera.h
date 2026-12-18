// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace Ryty::Camera {
// FIX-GT7-273: capture the live GT7 driving view and detect cuts for temporal history resets.
struct SceneCamera {
    std::array<float, 3> eye{}, right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    float vertical{1.f};
    int mount{-1};

    static SceneCamera FromDrivingView(const double* xyz, const double* q, double focal, int view) {
        SceneCamera pose;
        const double n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        if (!(n > .99 && n < 1.01 && focal >= 2.0 && focal <= 1000.0))
            return {};
        for (int i = 0; i < 3; ++i) {
            if (!(std::abs(xyz[i]) < 1.e6))
                return {};
            pose.eye[i] = static_cast<float>(xyz[i]);
        }
        // Columns of the camera-to-world rotation. GT7 looks down local -Z.
        const double x = q[0], y = q[1], z = q[2], w = q[3], k = 2.0 / n;
        pose.right = {static_cast<float>(1 - k * (y * y + z * z)),
                      static_cast<float>(k * (x * y + w * z)),
                      static_cast<float>(k * (x * z - w * y))};
        pose.up = {static_cast<float>(k * (x * y - w * z)),
                   static_cast<float>(1 - k * (x * x + z * z)),
                   static_cast<float>(k * (y * z + w * x))};
        pose.forward = {static_cast<float>(-k * (x * z + w * y)),
                        static_cast<float>(-k * (y * z - w * x)),
                        static_cast<float>(k * (x * x + y * y) - 1)};
        // 24 mm sensor height assumed for GT7's focal length in mm.
        pose.vertical = static_cast<float>(2.0 * std::atan(12.0 / focal));
        pose.mount = view;
        return pose;
    }

    bool CutFrom(const SceneCamera& before) const {
        if (mount != before.mount)
            return true;
        if (mount < 0)
            return false;
        float distance2 = 0, dot = 0;
        for (int i = 0; i < 3; ++i) {
            const float delta = eye[i] - before.eye[i];
            distance2 += delta * delta;
            dot += forward[i] * before.forward[i];
        }
        // Keep ordinary steering, chase springs and speed-dependent FOV changes continuous.
        return dot < .7071f || distance2 > 225.f || std::abs(vertical - before.vertical) > .2f;
    }
};
SceneCamera ReadDrivingView();
} // namespace Ryty::Camera
