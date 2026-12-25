#pragma once

#include "types.hpp"
#include <span>
#include <stop_token>

namespace orbelio {
struct SelectionRectangle {
    std::array<float, 2> first;
    std::array<float, 2> last;
};

enum class SelectionStatus { Complete, Cancelled, LimitExceeded };

struct GaussianSelection {
    SelectionStatus status = SelectionStatus::Complete;
    std::vector<std::size_t> sourceIndices;
};

// Positions are in physical viewport pixels. Source indices are scoped to the supplied asset or PLY frame.
GaussianSelection selectGaussianCenters(const FrameState& frame,
                                        SelectionRectangle rectangle,
                                        std::size_t maxHits,
                                        std::stop_token stop = {});

GaussianSelection selectGaussianCentersInPolygon(const FrameState& frame,
                                                 std::span<const std::array<float, 2>> polygon,
                                                 std::size_t maxHits,
                                                 std::stop_token stop = {});

GaussianSelection pickGaussianCenter(const FrameState& frame,
                                     std::array<float, 2> pixel,
                                     float radius,
                                     std::stop_token stop = {});

std::vector<std::array<float, 2>> gaussianSelectionMarkers(const FrameState& frame,
                                                           std::span<const std::size_t> sortedSourceIndices,
                                                           std::size_t maxMarkers);
std::optional<std::array<float, 3>> gaussianSelectionCentroid(
    const FrameState& frame,
    std::span<const std::size_t> sortedSourceIndices);
std::optional<std::array<float, 2>> gaussianViewportPosition(const FrameState& frame,
                                                             std::array<float, 3> point);

struct GaussianSelectionGeometry {
    CenterBounds bounds;
    std::array<float, 3> centroid;
};

struct ProjectedLineSegment {
    std::array<float, 2> first;
    std::array<float, 2> second;
};

std::optional<GaussianSelectionGeometry> gaussianSelectionGeometry(const FrameState& frame,
                                                                   std::span<const std::size_t> sourceIds);
std::vector<ProjectedLineSegment> gaussianSelectionBoxEdges(const FrameState& frame,
                                                            const CenterBounds& bounds);
std::optional<CenterBounds> gaussianVisibleCenterBounds(const FrameState& frame, std::stop_token stop = {});
}
