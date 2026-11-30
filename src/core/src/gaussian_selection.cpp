#include <orbelio/core/gaussian_selection.hpp>
#include <algorithm>
#include <cmath>

namespace orbelio {
namespace {
constexpr double alphaCutoff = .5 / 255.;
constexpr std::size_t cancelCheckInterval = 4096;

std::optional<std::array<float, 3>> centerAt(const FrameState& frame,
                                             const StaticScene& scene,
                                             std::size_t index) {
    if (frame.fdu4d) {
        return visibleFduCenter(*frame.fdu4d, index, frame.timestampSeconds);
    }
    if (1 / (1 + std::exp(-double(scene.opacityLogits[index]))) < alphaCutoff) {
        return {};
    }
    const auto x = index * 3;
    return std::array{scene.positions[x], scene.positions[x + 1], scene.positions[x + 2]};
}

double dot(const std::array<double, 3>& point, const std::array<float, 3>& axis) {
    return point[0] * axis[0] + point[1] * axis[1] + point[2] * axis[2];
}

std::optional<std::array<double, 2>> projectCenter(const std::array<float, 3>& center,
                                                   const CameraView& camera) {
    const std::array relative{double(center[0]) - camera.eye[0],
                              double(center[1]) - camera.eye[1],
                              double(center[2]) - camera.eye[2]};
    const auto depth = dot(relative, camera.forward);
    if (!(depth > camera.depthRange[0] && depth < camera.depthRange[1])) {
        return {};
    }
    const auto divisor = camera.projection == CameraProjection::Orthographic ? 1. : depth;
    return std::array{camera.intrinsics[0] * dot(relative, camera.right) / divisor + camera.intrinsics[2],
                      camera.intrinsics[1] * dot(relative, camera.down) / divisor + camera.intrinsics[3]};
}

std::size_t sourceIndex(const FrameState& frame, const StaticScene& scene, std::size_t index) {
    if (frame.fdu4d && frame.fdu4d->pageSource) {
        constexpr auto capacity = FduPageSource::pageGaussians;
        return frame.fdu4d->sourcePages[index / capacity] * capacity + index % capacity;
    }
    return sampledGaussian(index, scene.sourceCount(), scene.count());
}
}

GaussianSelection selectGaussianCenters(const FrameState& frame,
                                        SelectionRectangle rectangle,
                                        std::size_t maxHits,
                                        std::stop_token stop) {
    const auto* scene = frame.fdu4d ? &frame.fdu4d->spatial : frame.scene.get();
    if (!scene || !frame.width || !frame.height) {
        return {};
    }
    const auto camera = cameraView(frame.camera, frame.width, frame.height);
    const auto [left, right] = std::minmax(rectangle.first[0], rectangle.last[0]);
    const auto [top, bottom] = std::minmax(rectangle.first[1], rectangle.last[1]);
    GaussianSelection result;
    result.sourceIndices.reserve(std::min(maxHits, scene->count()));
    for (std::size_t index = 0; index < scene->count(); ++index) {
        if (index % cancelCheckInterval == 0 && stop.stop_requested()) {
            return {SelectionStatus::Cancelled, {}};
        }
        const auto center = centerAt(frame, *scene, index);
        const auto pixel = center ? projectCenter(*center, camera) : std::nullopt;
        if (!pixel || !((*pixel)[0] >= left && (*pixel)[0] <= right && (*pixel)[1] >= top &&
                        (*pixel)[1] <= bottom && (*pixel)[0] >= 0 && (*pixel)[0] < frame.width &&
                        (*pixel)[1] >= 0 && (*pixel)[1] < frame.height)) {
            continue;
        }
        if (result.sourceIndices.size() == maxHits) {
            return {SelectionStatus::LimitExceeded, {}};
        }
        result.sourceIndices.push_back(sourceIndex(frame, *scene, index));
    }
    return result;
}
}
