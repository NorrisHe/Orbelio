#include <orbelio/core/fdu4d_scene.hpp>
#include <orbelio/core/render_settings.hpp>
#include "model_decode_internal.hpp"
#include <numbers>

namespace orbelio {
namespace {
constexpr double temporalCullWeight = .05;
constexpr float culledOpacityLogit = -100.f;
constexpr double sampleRoundingTolerance = 1e-9;
}

float evaluateFduGaussian(const Fdu4dScene& source,
                          std::size_t input,
                          double time,
                          float sourceOpacityLogit,
                          std::span<float, 3> position,
                          std::span<float, 3> sh0,
                          std::span<float> shRest,
                          const GaussianShOverrides* harmonics) {
    const auto coefficientFloats = shRest.size() + 3;
    detail::require(input < source.times.size() && input < source.variances.size() &&
                        (input + 1) * 3 <= source.spatial.positions.size() &&
                        (input + 1) * 3 <= source.spatial.sh0.size() &&
                        (input + 1) * 3 <= source.velocities.size() &&
                        (shRest.empty() || (input + 1) * shRest.size() <= source.spatial.shRest.size()) &&
                        (!source.temporalDegree ||
                         (input + 1) * source.temporalDegree * coefficientFloats <= source.temporalSh.size()),
                    "FDU Gaussian evaluation buffer mismatch");
    const auto dt = time - source.times[input];
    const auto weight = std::exp(-.5 * dt * dt / source.variances[input]);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        position[axis] =
            float(source.spatial.positions[input * 3 + axis] + source.velocities[input * 3 + axis] * dt);
    }
    if (weight <= temporalCullWeight) {
        std::ranges::fill(sh0, 0.f);
        std::ranges::fill(shRest, 0.f);
        return culledOpacityLogit;
    }
    const auto alpha = weight / (1. + std::exp(-double(sourceOpacityLogit)));
    std::copy_n(source.spatial.sh0.begin() + input * 3, 3, sh0.begin());
    if (!shRest.empty()) {
        std::copy_n(source.spatial.shRest.begin() + input * shRest.size(), shRest.size(), shRest.begin());
    }
    applyGaussianShOverrides(harmonics, sh0, shRest);
    for (unsigned band = 0; band < source.temporalDegree; ++band) {
        const auto factor =
            float(std::cos(2 * std::numbers::pi * (band + 1) * dt / (source.endTime - source.startTime)));
        const auto offset = (input * source.temporalDegree + band) * coefficientFloats;
        for (std::size_t component = 0; component < coefficientFloats; ++component) {
            auto& value = component < 3 ? sh0[component] : shRest[component - 3];
            value += source.temporalSh[offset + component] * factor;
        }
    }
    return detail::logit(float(alpha));
}

double FduPageSource::selectionTime(double time) {
    return std::floor(time / selectionIntervalSeconds) * selectionIntervalSeconds;
}

std::vector<std::size_t> FduPageSource::pagesAt(double time, std::size_t gpuBudget) const {
    if (!std::isfinite(time)) {
        throw std::invalid_argument("FDU page selection time must be finite");
    }
    const auto selectedTime = selectionTime(time);
    const auto count = samples.size() / samplesPerPage;
    const auto budgetLimit = gpuBudget && gpuBytesPerPage ? gpuBudget / gpuBytesPerPage : pageLimit;
    const auto limit = std::min({count, pageLimit, budgetLimit});
    if (!limit) {
        return {};
    }
    std::vector<std::pair<double, std::size_t>> ranked;
    ranked.reserve(count);
    for (std::size_t page = 0; page < count; ++page) {
        double score = 0;
        for (const auto sample : std::span(samples).subspan(page * samplesPerPage, samplesPerPage)) {
            if (!(sample.variance > 0) || !std::isfinite(sample.time) || !std::isfinite(sample.variance)) {
                continue;
            }
            const auto delta = selectedTime - sample.time;
            score += std::exp(-.5 * delta * delta / sample.variance);
        }
        const auto points = std::min(pageGaussians, sourceCount - page * pageGaussians);
        ranked.emplace_back(-score * double(points), page);
    }
    std::partial_sort(ranked.begin(), ranked.begin() + limit, ranked.end());
    std::vector<std::size_t> selected;
    selected.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        selected.push_back(ranked[i].second);
    }
    std::ranges::sort(selected);
    return selected;
}

int Fdu4dScene::sampleCount() const { return int(std::ceil((endTime - startTime) * sampleRate)) + 1; }

int Fdu4dScene::sampleAt(double time) const {
    time = clampTime(time);
    if (time == endTime) {
        return sampleCount() - 1;
    }
    return std::clamp(
        int(std::floor((time - startTime) * sampleRate + sampleRoundingTolerance)), 0, sampleCount() - 1);
}

double Fdu4dScene::sampleTime(int index) const {
    return std::min(endTime, startTime + std::clamp(index, 0, sampleCount() - 1) / sampleRate);
}

double Fdu4dScene::clampTime(double time) const {
    detail::require(std::isfinite(time), "FDU time must be finite");
    return std::clamp(time, startTime, endTime);
}

double Fdu4dScene::advance(double time, double delta, bool loop) const {
    detail::require(std::isfinite(delta) && delta >= 0, "FDU playback delta must be finite and non-negative");
    time = clampTime(time);
    if (!loop) {
        return delta >= endTime - time ? endTime : time + delta;
    }
    const auto duration = endTime - startTime;
    if (!(duration > 0)) {
        return startTime;
    }
    const auto remainder = std::fmod(delta, duration);
    const auto remaining = endTime - time;
    const auto next = remainder >= remaining ? startTime + (remainder - remaining) : time + remainder;
    return next >= endTime ? startTime : next;
}

std::optional<std::array<float, 3>> visibleFduCenter(const Fdu4dScene& scene,
                                                     std::size_t point,
                                                     double time,
                                                     std::optional<float> opacityLogit) {
    constexpr double alphaCutoff = .5 / 255.;
    const auto dt = time - scene.times[point];
    const auto weight = std::exp(-.5 * dt * dt / scene.variances[point]);
    if (weight <= temporalCullWeight ||
        weight / (1. + std::exp(-double(opacityLogit.value_or(scene.spatial.opacityLogits[point])))) <
            alphaCutoff) {
        return {};
    }
    std::array<float, 3> center{};
    for (std::size_t axis = 0; axis < center.size(); ++axis) {
        const auto index = point * center.size() + axis;
        center[axis] = float(scene.spatial.positions[index] + scene.velocities[index] * dt);
    }
    return std::ranges::all_of(center, [](float v) { return std::isfinite(v); }) ? std::optional(center)
                                                                                 : std::nullopt;
}

std::optional<CenterBounds> fduVisibleCenterBounds(const Fdu4dScene& scene,
                                                   double time,
                                                   std::stop_token stop) {
    constexpr auto checkStopEvery = 4096uz;
    std::optional<CenterBounds> bounds;
    time = scene.clampTime(time);
    for (std::size_t point = 0; point < scene.count(); ++point) {
        if (point % checkStopEvery == 0 && stop.stop_requested()) {
            return {};
        }
        const auto center = visibleFduCenter(scene, point, time);
        if (!center) {
            continue;
        }
        if (!bounds) {
            bounds = CenterBounds{*center, *center};
        }
        for (std::size_t axis = 0; axis < center->size(); ++axis) {
            bounds->minimum[axis] = std::min(bounds->minimum[axis], (*center)[axis]);
            bounds->maximum[axis] = std::max(bounds->maximum[axis], (*center)[axis]);
        }
    }
    return bounds;
}

StaticScene evaluateFdu4d(const Fdu4dScene& source, double time, std::size_t maxGaussians) {
    time = source.clampTime(time);
    detail::DecodeContext context{source.limits, source.resident, {}};
    const auto count = maxGaussians ? std::min(source.count(), maxGaussians) : source.count();
    auto target = context.createScene(count, source.spatial.shDegree, "FDU 4DGS");
    auto copy = [&](const auto& from, auto& to, std::size_t components) {
        if (count == source.count()) {
            to = from;
            return;
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto input = sampledGaussian(index, source.count(), count);
            std::copy_n(from.begin() + input * components, components, to.begin() + index * components);
        }
    };
    copy(source.spatial.rotations, target.rotations, 4);
    copy(source.spatial.logScales, target.logScales, 3);
    const auto rest = target.shRestCoefficients() * 3;
    for (std::size_t index = 0; index < count; ++index) {
        const auto input = sampledGaussian(index, source.count(), count);
        target.opacityLogits[index] =
            evaluateFduGaussian(source,
                                input,
                                time,
                                source.spatial.opacityLogits[input],
                                std::span(target.positions).subspan(index * 3).first<3>(),
                                std::span(target.sh0).subspan(index * 3).first<3>(),
                                std::span(target.shRest).subspan(index * rest, rest));
    }
    detail::validateDecodedScene(target);
    target.center = source.spatial.center;
    target.radius = source.spatial.radius;
    target.antialiased = source.spatial.antialiased;
    target.memory.shrinkTo(count * (detail::baseFloatCount + target.shRestCoefficients() * 3) *
                           sizeof(float));
    return target;
}
}
