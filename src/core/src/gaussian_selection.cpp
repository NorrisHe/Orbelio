#include <orbelio/core/gaussian_selection.hpp>
#include <algorithm>
#include <cmath>

namespace orbelio {
namespace {
constexpr double alphaCutoff = .5 / 255.;
constexpr std::size_t cancelCheckInterval = 4096;

std::size_t sourceIndex(const FrameState& frame, const StaticScene& scene, std::size_t index) {
    if (frame.fdu4d && frame.fdu4d->pageSource) {
        constexpr auto capacity = FduPageSource::pageGaussians;
        return frame.fdu4d->sourcePages[index / capacity] * capacity + index % capacity;
    }
    return sampledGaussian(index, scene.sourceCount(), scene.count());
}

std::optional<std::array<float, 3>> centerAtWithEdit(const FrameState& frame,
                                                     const StaticScene& scene,
                                                     std::size_t index,
                                                     const GaussianTransform* edit) {
    const auto x = index * 3;
    const auto opacity = edit ? edit->opacityLogit(scene.opacityLogits[index]) : scene.opacityLogits[index];
    std::optional<std::array<float, 3>> center;
    if (frame.fdu4d) {
        center = visibleFduCenter(*frame.fdu4d, index, frame.timestampSeconds, opacity);
    } else if (1 / (1 + std::exp(-double(opacity))) >= alphaCutoff) {
        center = std::array{scene.positions[x], scene.positions[x + 1], scene.positions[x + 2]};
    }
    if (center && edit) {
        center = edit->point(*center);
    }
    if (center && !std::ranges::all_of(*center, [](float value) { return std::isfinite(value); })) {
        return {};
    }
    return center;
}

std::optional<GaussianTransform> effectiveTransform(const FrameState& frame,
                                                    std::size_t id,
                                                    const GaussianTransform* base) {
    const bool inPreview = frame.dragPreview && frame.dragPreview->indices &&
                           std::ranges::binary_search(*frame.dragPreview->indices, id);
    if (!base && !inPreview) {
        return std::nullopt;
    }
    auto transform = base ? *base : GaussianTransform{};
    if (inPreview) {
        if (frame.dragPreview->delta != GaussianTransform{}) {
            transform = composeGaussianTransform(std::move(transform), frame.dragPreview->delta);
        }
        if (frame.dragPreview->opacityOverride) {
            transform.opacity = *frame.dragPreview->opacityOverride;
        }
    }
    return transform;
}

std::optional<std::array<float, 3>> centerAt(const FrameState& frame,
                                             const StaticScene& scene,
                                             std::size_t index) {
    const bool hasEdits = frame.crop || frame.transforms || (frame.dragPreview && frame.dragPreview->indices);
    const auto id = hasEdits ? sourceIndex(frame, scene, index) : 0;
    if (frame.crop && !std::ranges::binary_search(*frame.crop, id)) {
        return {};
    }
    const GaussianTransform* edit = nullptr;
    if (frame.transforms) {
        const auto it = frame.transforms->find(id);
        if (it != frame.transforms->end()) {
            edit = &it->second;
        }
    }
    const auto effective = effectiveTransform(frame, id, edit);
    return centerAtWithEdit(frame, scene, index, effective ? &*effective : nullptr);
}

const GaussianTransform* advanceTransform(GaussianTransforms::const_iterator& it,
                                          GaussianTransforms::const_iterator end,
                                          std::size_t id) {
    while (it != end && it->first < id) {
        ++it;
    }
    return it != end && it->first == id ? &it->second : nullptr;
}

void extendBounds(std::optional<CenterBounds>& bounds, const std::array<float, 3>& point) {
    if (!bounds) {
        bounds = CenterBounds{point, point};
        return;
    }
    for (std::size_t axis = 0; axis < point.size(); ++axis) {
        bounds->minimum[axis] = std::min(bounds->minimum[axis], point[axis]);
        bounds->maximum[axis] = std::max(bounds->maximum[axis], point[axis]);
    }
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

const StaticScene* spatialScene(const FrameState& frame) {
    return frame.fdu4d ? &frame.fdu4d->spatial : frame.scene.get();
}

bool inViewport(const std::array<double, 2>& point, const FrameState& frame) {
    return point[0] >= 0 && point[0] < frame.width && point[1] >= 0 && point[1] < frame.height;
}

SelectionStatus visitProjectedCenters(const FrameState& frame,
                                      SelectionRectangle rectangle,
                                      std::stop_token stop,
                                      auto&& hit) {
    const auto* scene = spatialScene(frame);
    if (!scene || !frame.width || !frame.height) {
        return SelectionStatus::Complete;
    }
    const auto camera = cameraView(frame.camera, frame.width, frame.height);
    const auto [left, right] = std::minmax(rectangle.first[0], rectangle.last[0]);
    const auto [top, bottom] = std::minmax(rectangle.first[1], rectangle.last[1]);
    auto cropIt = frame.crop ? frame.crop->begin() : GaussianCrop::const_iterator{};
    const auto cropEnd = frame.crop ? frame.crop->end() : GaussianCrop::const_iterator{};
    auto transformIt = frame.transforms ? frame.transforms->begin() : GaussianTransforms::const_iterator{};
    const auto transformEnd =
        frame.transforms ? frame.transforms->end() : GaussianTransforms::const_iterator{};
    const auto* previewIds =
        frame.dragPreview && frame.dragPreview->indices ? frame.dragPreview->indices.get() : nullptr;
    std::size_t previewPos = 0;
    for (std::size_t index = 0; index < scene->count(); ++index) {
        if (index % cancelCheckInterval == 0 && stop.stop_requested()) {
            return SelectionStatus::Cancelled;
        }
        const auto id = sourceIndex(frame, *scene, index);
        if (frame.crop) {
            while (cropIt != cropEnd && *cropIt < id) {
                ++cropIt;
            }
            if (cropIt == cropEnd) {
                break;
            }
            if (*cropIt != id) {
                continue;
            }
        }
        const auto* edit = frame.transforms ? advanceTransform(transformIt, transformEnd, id) : nullptr;
        GaussianTransform previewed;
        if (previewIds) {
            while (previewPos < previewIds->size() && (*previewIds)[previewPos] < id) {
                ++previewPos;
            }
            if (previewPos < previewIds->size() && (*previewIds)[previewPos] == id) {
                previewed = edit ? *edit : GaussianTransform{};
                if (frame.dragPreview->delta != GaussianTransform{}) {
                    previewed = composeGaussianTransform(std::move(previewed), frame.dragPreview->delta);
                }
                if (frame.dragPreview->opacityOverride) {
                    previewed.opacity = *frame.dragPreview->opacityOverride;
                }
                edit = &previewed;
            }
        }
        const auto center = centerAtWithEdit(frame, *scene, index, edit);
        const auto pixel = center ? projectCenter(*center, camera) : std::nullopt;
        if (!pixel || !inViewport(*pixel, frame) ||
            !((*pixel)[0] >= left && (*pixel)[0] <= right && (*pixel)[1] >= top && (*pixel)[1] <= bottom)) {
            continue;
        }
        if (!hit(id, *pixel)) {
            return SelectionStatus::LimitExceeded;
        }
    }
    return SelectionStatus::Complete;
}

std::optional<std::size_t> residentIndex(const FrameState& frame, const StaticScene& scene, std::size_t id) {
    std::size_t lower = 0;
    std::size_t upper = scene.count();
    while (lower < upper) {
        const auto middle = lower + (upper - lower) / 2;
        if (sourceIndex(frame, scene, middle) < id) {
            lower = middle + 1;
        } else {
            upper = middle;
        }
    }
    return lower < scene.count() && sourceIndex(frame, scene, lower) == id ? std::optional(lower)
                                                                           : std::nullopt;
}
}

GaussianSelection selectGaussianCenters(const FrameState& frame,
                                        SelectionRectangle rectangle,
                                        std::size_t maxHits,
                                        std::stop_token stop) {
    GaussianSelection result;
    result.status = visitProjectedCenters(frame, rectangle, stop, [&](std::size_t id, const auto&) {
        if (result.sourceIndices.size() == maxHits) {
            return false;
        }
        result.sourceIndices.push_back(id);
        return true;
    });
    if (result.status != SelectionStatus::Complete) {
        result.sourceIndices.clear();
    }
    return result;
}

namespace {
bool pointInPolygon(const std::array<double, 2>& point, std::span<const std::array<float, 2>> polygon) {
    bool inside = false;
    const std::size_t n = polygon.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = polygon[i][0];
        const double yi = polygon[i][1];
        const double xj = polygon[j][0];
        const double yj = polygon[j][1];
        if ((yi > point[1]) != (yj > point[1])) {
            const double intersectX = (xj - xi) * (point[1] - yi) / (yj - yi) + xi;
            if (point[0] < intersectX) {
                inside = !inside;
            }
        }
    }
    return inside;
}
} // namespace

GaussianSelection selectGaussianCentersInPolygon(const FrameState& frame,
                                                 std::span<const std::array<float, 2>> polygon,
                                                 std::size_t maxHits,
                                                 std::stop_token stop) {
    GaussianSelection result;
    if (polygon.size() < 3) {
        return result;
    }
    float minX = polygon.front()[0];
    float maxX = minX;
    float minY = polygon.front()[1];
    float maxY = minY;
    for (const auto& pt : polygon) {
        if (!std::isfinite(pt[0]) || !std::isfinite(pt[1])) {
            return result;
        }
        minX = std::min(minX, pt[0]);
        maxX = std::max(maxX, pt[0]);
        minY = std::min(minY, pt[1]);
        maxY = std::max(maxY, pt[1]);
    }
    const SelectionRectangle bounds{{minX, minY}, {maxX, maxY}};
    result.status = visitProjectedCenters(frame, bounds, stop, [&](std::size_t id, const auto& hit) {
        if (!pointInPolygon(hit, polygon)) {
            return true;
        }
        if (result.sourceIndices.size() == maxHits) {
            return false;
        }
        result.sourceIndices.push_back(id);
        return true;
    });
    if (result.status != SelectionStatus::Complete) {
        result.sourceIndices.clear();
    }
    return result;
}

GaussianSelection pickGaussianCenter(const FrameState& frame,
                                     std::array<float, 2> pixel,
                                     float radius,
                                     std::stop_token stop) {
    const SelectionRectangle rectangle{{pixel[0] - radius, pixel[1] - radius},
                                       {pixel[0] + radius, pixel[1] + radius}};
    std::optional<std::size_t> picked;
    double bestDistance = radius;
    const auto status = visitProjectedCenters(frame, rectangle, stop, [&](std::size_t id, const auto& hit) {
        const auto distance = std::hypot(hit[0] - pixel[0], hit[1] - pixel[1]);
        if (distance < bestDistance) {
            picked = id;
            bestDistance = distance;
        }
        return true;
    });
    if (status == SelectionStatus::Complete && picked) {
        return {status, {*picked}};
    }
    return {status, {}};
}

std::vector<std::array<float, 2>> gaussianSelectionMarkers(const FrameState& frame,
                                                           std::span<const std::size_t> indices,
                                                           std::size_t maxMarkers) {
    const auto* scene = spatialScene(frame);
    if (!scene || !frame.width || !frame.height || indices.empty()) {
        return {};
    }
    const auto camera = cameraView(frame.camera, frame.width, frame.height);
    const auto count = std::min(maxMarkers, indices.size());
    std::vector<std::array<float, 2>> markers;
    markers.reserve(count);
    for (std::size_t sample = 0; sample < count; ++sample) {
        const auto index =
            residentIndex(frame, *scene, indices[sampledGaussian(sample, indices.size(), count)]);
        const auto center = index ? centerAt(frame, *scene, *index) : std::nullopt;
        const auto pixel = center ? projectCenter(*center, camera) : std::nullopt;
        if (pixel && inViewport(*pixel, frame)) {
            markers.push_back({float((*pixel)[0] / frame.width), float((*pixel)[1] / frame.height)});
        }
    }
    return markers;
}

std::optional<std::array<float, 3>> gaussianSelectionCentroid(const FrameState& frame,
                                                              std::span<const std::size_t> indices) {
    const auto geometry = gaussianSelectionGeometry(frame, indices);
    return geometry ? std::optional(geometry->centroid) : std::nullopt;
}

std::optional<GaussianSelectionGeometry> gaussianSelectionGeometry(const FrameState& frame,
                                                                   std::span<const std::size_t> indices) {
    const auto* scene = spatialScene(frame);
    if (!scene) {
        return {};
    }
    std::array<double, 3> sum{};
    std::optional<CenterBounds> bounds;
    std::size_t count = 0;
    for (const auto id : indices) {
        const auto index = residentIndex(frame, *scene, id);
        const auto point = index ? centerAt(frame, *scene, *index) : std::nullopt;
        if (point) {
            extendBounds(bounds, *point);
            for (std::size_t axis = 0; axis < sum.size(); ++axis) {
                sum[axis] += (*point)[axis];
            }
            ++count;
        }
    }
    if (!bounds) {
        return {};
    }
    return GaussianSelectionGeometry{*bounds,
                                     {float(sum[0] / count), float(sum[1] / count), float(sum[2] / count)}};
}

std::optional<CenterBounds> gaussianVisibleCenterBounds(const FrameState& frame, std::stop_token stop) {
    const auto* scene = spatialScene(frame);
    if (!scene) {
        return {};
    }
    std::optional<CenterBounds> bounds;
    auto transformIt = frame.transforms ? frame.transforms->begin() : GaussianTransforms::const_iterator{};
    const auto transformEnd =
        frame.transforms ? frame.transforms->end() : GaussianTransforms::const_iterator{};
    if (frame.crop) {
        for (std::size_t i = 0; i < frame.crop->size(); ++i) {
            if (i % cancelCheckInterval == 0 && stop.stop_requested()) {
                return {};
            }
            const auto id = (*frame.crop)[i];
            const auto index = residentIndex(frame, *scene, id);
            if (!index) {
                continue;
            }
            const auto* edit = frame.transforms ? advanceTransform(transformIt, transformEnd, id) : nullptr;
            if (const auto center = centerAtWithEdit(frame, *scene, *index, edit)) {
                extendBounds(bounds, *center);
            }
        }
        return bounds;
    }
    for (std::size_t i = 0; i < scene->count(); ++i) {
        if (i % cancelCheckInterval == 0 && stop.stop_requested()) {
            return {};
        }
        const auto* edit = frame.transforms
                               ? advanceTransform(transformIt, transformEnd, sourceIndex(frame, *scene, i))
                               : nullptr;
        if (const auto center = centerAtWithEdit(frame, *scene, i, edit)) {
            extendBounds(bounds, *center);
        }
    }
    return bounds;
}

std::vector<ProjectedLineSegment> gaussianSelectionBoxEdges(const FrameState& frame,
                                                            const CenterBounds& bounds) {
    if (!frame.width || !frame.height) {
        return {};
    }
    const auto camera = cameraView(frame.camera, frame.width, frame.height);
    const auto& lo = bounds.minimum;
    const auto& hi = bounds.maximum;
    std::array<std::optional<std::array<float, 2>>, 8> projected{};
    for (std::size_t i = 0; i < 8; ++i) {
        const std::array<float, 3> corner{
            (i & 1u) ? hi[0] : lo[0], (i & 2u) ? hi[1] : lo[1], (i & 4u) ? hi[2] : lo[2]};
        if (const auto pixel = projectCenter(corner, camera)) {
            projected[i] = std::array{float((*pixel)[0] / frame.width), float((*pixel)[1] / frame.height)};
        }
    }
    static constexpr std::array<std::array<std::size_t, 2>, 12> edges{{
        {0, 1},
        {2, 3},
        {4, 5},
        {6, 7},
        {0, 2},
        {1, 3},
        {4, 6},
        {5, 7},
        {0, 4},
        {1, 5},
        {2, 6},
        {3, 7},
    }};
    std::vector<ProjectedLineSegment> result;
    result.reserve(edges.size());
    for (const auto [a, b] : edges) {
        if (projected[a] && projected[b]) {
            result.push_back({*projected[a], *projected[b]});
        }
    }
    return result;
}

std::optional<std::array<float, 2>> gaussianViewportPosition(const FrameState& frame,
                                                             std::array<float, 3> point) {
    if (const auto pixel = projectCenter(point, cameraView(frame.camera, frame.width, frame.height));
        pixel && inViewport(*pixel, frame)) {
        return std::array{float((*pixel)[0] / frame.width), float((*pixel)[1] / frame.height)};
    }
    return {};
}
}
