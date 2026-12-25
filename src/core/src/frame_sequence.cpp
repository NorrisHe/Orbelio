#include <orbelio/core/frame_sequence.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace orbelio {
double FrameSequence::clampTime(double time) const {
    if (!std::isfinite(time) || frames.empty() || !std::isfinite(frames.front().timestampSeconds) ||
        !std::isfinite(endTimeSeconds) || endTimeSeconds < frames.front().timestampSeconds) {
        throw std::invalid_argument("Sequence time must be finite and the sequence non-empty");
    }
    return std::clamp(time, frames.front().timestampSeconds, endTimeSeconds);
}

std::size_t FrameSequence::frameAt(double time) const {
    time = clampTime(time);
    const auto next =
        std::upper_bound(frames.begin(), frames.end(), time, [](double value, const auto& frame) {
            return value < frame.timestampSeconds;
        });
    return next == frames.begin() ? 0 : std::size_t(next - frames.begin() - 1);
}

double FrameSequence::advance(double time, double seconds, bool loop) const {
    if (!std::isfinite(seconds) || seconds < 0) {
        throw std::invalid_argument("Playback delta must be finite and non-negative");
    }
    time = clampTime(time);
    const auto start = frames.front().timestampSeconds;
    if (!loop) {
        return seconds >= endTimeSeconds - time ? endTimeSeconds : time + seconds;
    }
    const auto duration = endTimeSeconds - start;
    if (!(duration > 0)) {
        return start;
    }
    const auto delta = std::fmod(seconds, duration);
    const auto remaining = endTimeSeconds - time;
    const auto next = delta >= remaining ? start + (delta - remaining) : time + delta;
    return next >= endTimeSeconds ? start : next;
}
}
