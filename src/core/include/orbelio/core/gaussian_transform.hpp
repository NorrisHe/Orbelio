#pragma once

#include <array>
#include <cmath>
#include <optional>
#include <memory>
#include <span>
#include <vector>
#include <algorithm>

namespace orbelio {
using GaussianQuaternion = std::array<float, 4>; // w, x, y, z
enum class GaussianVisibility { Visible, Hidden, Deleted };
inline constexpr float gaussianShDc = 0.2820947918f;
inline constexpr unsigned gaussianShCoefficientCount = 16;

struct GaussianShCoefficient {
    unsigned index;
    std::array<float, 3> value;
    bool operator==(const GaussianShCoefficient&) const = default;
};

using GaussianShOverrides = std::vector<GaussianShCoefficient>;

inline void applyGaussianShOverrides(const GaussianShOverrides* overrides,
                                     std::span<float, 3> dc,
                                     std::span<float> rest) {
    if (!overrides) {
        return;
    }
    for (const auto& [index, value] : *overrides) {
        if (!index) {
            std::ranges::copy(value, dc.begin());
        } else if (index <= rest.size() / 3) {
            std::ranges::copy(value, rest.begin() + (index - 1) * 3);
        }
    }
}

inline GaussianQuaternion multiplyGaussianRotations(const GaussianQuaternion& a,
                                                    const GaussianQuaternion& b) {
    return {a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3],
            a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2],
            a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1],
            a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0]};
}

struct GaussianTransform {
    std::array<float, 3> offset{};
    GaussianQuaternion rotation{1, 0, 0, 0};
    float logScale = 0;
    std::optional<float> opacity = std::nullopt;
    GaussianVisibility visibility = GaussianVisibility::Visible;
    std::shared_ptr<const GaussianShOverrides> harmonics = nullptr;

    bool operator==(const GaussianTransform& other) const {
        return sameGeometry(other) && (harmonics == other.harmonics ||
                                       (harmonics && other.harmonics && *harmonics == *other.harmonics));
    }

    bool sameGeometry(const GaussianTransform& other) const {
        return offset == other.offset && rotation == other.rotation && logScale == other.logScale &&
               opacity == other.opacity && visibility == other.visibility;
    }

    float opacityLogit(float original) const {
        if (visibility != GaussianVisibility::Visible) {
            return -100;
        }
        if (!opacity) {
            return original;
        }
        if (!std::isfinite(*opacity) || *opacity <= 0) {
            return -100;
        }
        if (*opacity >= 1) {
            return 100;
        }
        return std::log(*opacity / (1 - *opacity));
    }

    std::array<float, 3> vector(std::array<float, 3> value) const {
        if (rotation != GaussianQuaternion{1, 0, 0, 0}) {
            const auto [w, x, y, z] = rotation;
            const auto [vx, vy, vz] = value;
            const std::array cross{2 * (y * vz - z * vy), 2 * (z * vx - x * vz), 2 * (x * vy - y * vx)};
            value = {vx + w * cross[0] + y * cross[2] - z * cross[1],
                     vy + w * cross[1] + z * cross[0] - x * cross[2],
                     vz + w * cross[2] + x * cross[1] - y * cross[0]};
        }
        if (logScale != 0) {
            const auto factor = std::exp(logScale);
            for (auto& axis : value) {
                axis *= factor;
            }
        }
        return value;
    }

    std::array<float, 3> point(std::array<float, 3> value) const {
        value = vector(value);
        for (std::size_t axis = 0; axis < value.size(); ++axis) {
            value[axis] += offset[axis];
        }
        return value;
    }

    bool valid() const {
        const auto [w, x, y, z] = rotation;
        const bool geometryValid =
            std::abs(w * w + x * x + y * y + z * z - 1) < .001f && std::abs(logScale) <= 20 &&
            std::isfinite(offset[0]) && std::isfinite(offset[1]) && std::isfinite(offset[2]) &&
            (!opacity || (std::isfinite(*opacity) && *opacity >= 0 && *opacity <= 1)) &&
            (visibility == GaussianVisibility::Visible || visibility == GaussianVisibility::Hidden ||
             visibility == GaussianVisibility::Deleted);
        if (!geometryValid) {
            return false;
        }
        if (harmonics) {
            for (const auto& entry : *harmonics) {
                if (entry.index >= gaussianShCoefficientCount || !std::isfinite(entry.value[0]) ||
                    !std::isfinite(entry.value[1]) || !std::isfinite(entry.value[2])) {
                    return false;
                }
            }
        }
        return true;
    }
};

inline GaussianTransform composeGaussianTransform(GaussianTransform base, const GaussianTransform& delta) {
    base.offset = delta.point(base.offset);
    if (delta.rotation != GaussianQuaternion{1, 0, 0, 0}) {
        base.rotation = multiplyGaussianRotations(delta.rotation, base.rotation);
        const auto [w, x, y, z] = base.rotation;
        const float norm = std::sqrt(w * w + x * x + y * y + z * z);
        if (norm > 0.f && std::isfinite(norm)) {
            base.rotation = {w / norm, x / norm, y / norm, z / norm};
        }
    }
    base.logScale += delta.logScale;
    return base;
}
}
