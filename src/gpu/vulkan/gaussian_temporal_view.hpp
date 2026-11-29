#pragma once
#include <span>

namespace orbelio {
struct FduPageSource;

// Borrowed spans stay alive through the immutable owner in FrameState::scene.
struct GaussianTemporalView {
    std::span<const float> times;
    std::span<const float> variances;
    std::span<const float> velocities;
    std::span<const float> harmonics;
    unsigned degree = 0;
    double time = 0;
    double period = 1;
    const FduPageSource* pageSource = nullptr;
    std::span<const std::size_t> sourcePages;

    bool active() const { return !times.empty(); }
};
}
