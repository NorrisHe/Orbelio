#pragma once

#include "asset_reader.hpp"
#include "executor.hpp"
#include "static_scene.hpp"
#include "frame_sequence.hpp"
#include "fdu4d_scene.hpp"
#include "camera.hpp"
#include <functional>
#include <memory>
#include <string>
#include <chrono>
#include <optional>
#include <stop_token>

namespace orbelio {
struct SceneLoadTimings {
    std::optional<double> workerQueueMs;
    std::optional<double> readMs;
    std::optional<double> decodeMs;
    std::optional<double> completionQueueMs;
    std::optional<double> totalMs;
};

struct SceneLoadResult {
    std::shared_ptr<const StaticScene> scene;
    std::string error;
    double ioMilliseconds = 0;
    SceneLoadTimings timings;
    std::shared_ptr<const FrameSequence> sequence;
    std::shared_ptr<const Fdu4dScene> fdu4d;
    std::optional<CenterBounds> openingBounds;
    std::optional<CameraState> openingCamera;
};

class SceneLoader {
public:
    static constexpr std::size_t modelByteBudget = ModelLimits{}.inputBytes;
    using Completion = std::function<void(SceneLoadResult)>;
    using ExportReader = std::function<SceneLoadResult(std::string_view,
                                                       std::shared_ptr<const FduPageSource>,
                                                       std::size_t,
                                                       std::stop_token)>;
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;

    // Reader, pool and completion executor must outlive queued worker tasks.
    SceneLoader(IExecutor& worker,
                IExecutor& completions,
                IAssetReader& reader,
                BytePool& pool,
                ModelLimits limits = {},
                Now now = Clock::now,
                MemoryBudget::AvailableBytes available = nullptr);

    const ModelLimits& limits() const { return limits_; }

    std::size_t residentBytes() const { return resident_.usedBytes(); }

    std::size_t residentAvailableBytes() const { return resident_.availableBytes(); }

    std::size_t residentPeakBytes() const { return resident_.peakBytes(); }

    void setGpuPreviewBytes(std::size_t bytes) { limits_.gpuPreviewBytes = bytes; }

    bool load(std::string asset, Completion completion, std::stop_token stop = {}, bool allowRelated = true);
    bool loadFrame(std::shared_ptr<const FrameSequence> sequence,
                   std::size_t index,
                   Completion completion,
                   std::stop_token stop = {});
    bool loadFduPages(std::shared_ptr<const FduPageSource> source,
                      std::vector<std::size_t> pages,
                      Completion completion,
                      std::stop_token stop = {});
    ExportReader exportReader() const;

private:
    struct Request;
    bool enqueue(Request request, Completion completion, std::stop_token stop);
    ModelLimits limits_;
    MemoryBudget resident_;
    IExecutor& worker_;
    IExecutor& completions_;
    IAssetReader& reader_;
    BytePool& pool_;
    Now now_;
};
}
