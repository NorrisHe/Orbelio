#pragma once

#include "types.hpp"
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
}
