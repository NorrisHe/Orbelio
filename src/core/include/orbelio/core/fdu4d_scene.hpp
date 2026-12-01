#pragma once
#include "static_scene.hpp"
#include "gaussian_transform.hpp"
#include <memory>
#include <stop_token>

namespace orbelio {
struct FduPageSource {
    static constexpr std::size_t pageGaussians = 65'536;
    static constexpr std::size_t samplesPerPage = 256;
    static constexpr double selectionIntervalSeconds = .25;

    struct Sample {
        float time;
        float variance;
    };

    MemoryBudget::Reservation memory;
    std::string asset;
    std::array<std::byte, 64> header{};
    std::size_t sourceCount = 0;
    std::size_t fileBytes = 0;
    std::size_t pageLimit = 0;
    std::size_t gpuBytesPerPage = 0;
    std::size_t maxDecodedBytesPerPage = 0;
    std::vector<Sample> samples;

    static double selectionTime(double time);
    std::vector<std::size_t> pagesAt(double time, std::size_t gpuBudget = 0) const;
};

// A conditional representation: covariance is constant, mean and appearance vary with time.
struct Fdu4dScene {
    StaticScene spatial;
    MemoryBudget::Reservation temporalMemory;
    MemoryBudget resident{0};
    ModelLimits limits;
    std::vector<float> times;
    std::vector<float> variances;
    std::vector<float> velocities;
    std::vector<float> temporalSh;
    unsigned temporalDegree = 0;
    double startTime = 0;
    double endTime = 1;
    double sampleRate = 30;
    std::shared_ptr<const FduPageSource> pageSource;
    std::vector<std::size_t> sourcePages;

    std::size_t count() const { return spatial.count(); }

    std::size_t sourceCount() const { return pageSource ? pageSource->sourceCount : count(); }

    int sampleCount() const;
    int sampleAt(double time) const;
    double sampleTime(int index) const;
    double clampTime(double time) const;
    double advance(double time, double delta, bool loop) const;
};

StaticScene evaluateFdu4d(const Fdu4dScene& scene, double time, std::size_t maxGaussians = 0);
float evaluateFduGaussian(const Fdu4dScene& scene,
                          std::size_t point,
                          double time,
                          float sourceOpacityLogit,
                          std::span<float, 3> position,
                          std::span<float, 3> sh0,
                          std::span<float> shRest,
                          const GaussianShOverrides* harmonics = nullptr);
std::optional<std::array<float, 3>> visibleFduCenter(const Fdu4dScene& scene,
                                                     std::size_t point,
                                                     double time,
                                                     std::optional<float> opacityLogit = std::nullopt);
std::optional<CenterBounds> fduVisibleCenterBounds(const Fdu4dScene& scene,
                                                   double time,
                                                   std::stop_token stop = {});
}
