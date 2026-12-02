#include <orbelio/core/scene_loader.hpp>
#include <orbelio/core/model_decoder.hpp>
#include "model_decode_internal.hpp"
#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

namespace orbelio {
namespace {
double milliseconds(SceneLoader::Clock::time_point begin, SceneLoader::Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

void checkCancelled(std::stop_token stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("Model read cancelled");
    }
}

class StageTimer {
public:
    StageTimer(std::optional<double>& target, const SceneLoader::Now& now)
        : target_(target), now_(now), started_(now_()) {}

    ~StageTimer() { target_ = target_.value_or(0.) + milliseconds(started_, now_()); }

private:
    std::optional<double>& target_;
    const SceneLoader::Now& now_;
    SceneLoader::Clock::time_point started_;
};

BytePool::Lease readAsset(IAssetReader& reader,
                          BytePool& pool,
                          std::string_view asset,
                          const ModelLimits& limits,
                          SceneLoadTimings& timings,
                          const SceneLoader::Now& now) {
    StageTimer timer(timings.readMs, now);
    auto bytes = reader.read(asset, pool, limits.inputBytes);
    if (bytes.bytes().size() > limits.inputBytes) {
        throw std::runtime_error("Asset reader exceeded the model byte budget");
    }
    return bytes;
}

void assignScene(SceneLoadResult& result, DecodedScene decoded) {
    if (auto* scene = std::get_if<StaticScene>(&decoded)) {
        result.scene = std::make_shared<StaticScene>(std::move(*scene));
    } else {
        if (result.sequence) {
            throw std::runtime_error("PLY Sequence requires static frames");
        }
        result.fdu4d = std::make_shared<Fdu4dScene>(std::move(std::get<Fdu4dScene>(decoded)));
    }
}

std::string firstFrame(SceneLoadResult& result,
                       std::span<const std::byte> bytes,
                       std::string_view asset,
                       const MemoryBudget& resident,
                       const SceneLoader::Now& now) {
    if (!isPlySequence(bytes, asset)) {
        return std::string(asset);
    }
    StageTimer timer(result.timings.decodeMs, now);
    result.sequence = std::make_shared<PlySequence>(decodePlySequence(bytes, asset, resident));
    return result.sequence->frames.front().asset;
}

class TimedAssetStream final : public IAssetStream {
public:
    TimedAssetStream(IAssetStream& stream,
                     std::optional<double>& readMs,
                     const SceneLoader::Now& now,
                     std::stop_token stop)
        : stream_(stream), readMs_(readMs), now_(now), stop_(stop) {}

    std::size_t size() const override { return stream_.size(); }

    bool seek(std::size_t offset) override {
        checkCancelled(stop_);
        StageTimer timer(readMs_, now_);
        return stream_.seek(offset);
    }

    void read(std::span<std::byte> destination) override {
        checkCancelled(stop_);
        StageTimer timer(readMs_, now_);
        stream_.read(destination);
    }

private:
    IAssetStream& stream_;
    std::optional<double>& readMs_;
    const SceneLoader::Now& now_;
    std::stop_token stop_;
};

bool readStreamedScene(IAssetReader& reader,
                       BytePool& pool,
                       std::string_view asset,
                       detail::DecodeContext& context,
                       SceneLoadResult& result,
                       const SceneLoader::Now& now,
                       std::stop_token stop) {
    const auto extension = detail::extensionOf(asset);
    if (extension != ".fdu4d" && extension != ".ply") {
        return false;
    }
    const auto started = now();
    auto stream = reader.openStream(asset);
    if (!stream) {
        return false;
    }
    result.timings.readMs = result.timings.readMs.value_or(0.) + milliseconds(started, now());
    const auto previousReadMs = *result.timings.readMs;
    TimedAssetStream timed(*stream, result.timings.readMs, now, stop);
    const auto decodeStarted = now();
    if (extension == ".fdu4d") {
        if (context.limits.gpuPreviewBytes && timed.seek(0)) {
            assignScene(result, detail::readFdu4dPreview(timed, pool, context, std::string(asset)));
        } else {
            assignScene(result, detail::readFdu4d(timed, pool, context));
        }
    } else if (auto scene = detail::readPly(timed, pool, context)) {
        detail::finishDecodedScene(*scene);
        assignScene(result, std::move(*scene));
    } else {
        return false;
    }
    const auto readMs = *result.timings.readMs - previousReadMs;
    result.timings.decodeMs =
        result.timings.decodeMs.value_or(0.) + std::max(0., milliseconds(decodeStarted, now()) - readMs);
    return true;
}

void readModel(IAssetReader& reader,
               BytePool& pool,
               std::string_view asset,
               detail::DecodeContext& context,
               SceneLoadResult& result,
               const SceneLoader::Now& now,
               std::stop_token stop) {
    if (readStreamedScene(reader, pool, asset, context, result, now, stop)) {
        return;
    }
    auto bytes = readAsset(reader, pool, asset, context.limits, result.timings, now);
    checkCancelled(stop);
    const auto frameAsset = firstFrame(result, bytes.bytes(), asset, context.resident, now);
    if (result.sequence) {
        bytes = {};
        context.plyPreview = context.limits.plySequencePreview;
        if (readStreamedScene(reader, pool, frameAsset, context, result, now, stop)) {
            return;
        }
        bytes = readAsset(reader, pool, frameAsset, context.limits, result.timings, now);
        checkCancelled(stop);
    }
    auto resolver = [&](std::string_view name) {
        return reader.readRelated(asset, name, pool, context.limits.inputBytes);
    };
    // Associated SOG reads are part of decoding until that decoder exposes separate phases.
    StageTimer timer(result.timings.decodeMs, now);
    assignScene(result, decodeScene(bytes.bytes(), frameAsset, context.limits, context.resident, resolver));
}

void readFduPages(IAssetReader& reader,
                  BytePool& pool,
                  detail::DecodeContext& context,
                  SceneLoadResult& result,
                  const SceneLoader::Now& now,
                  std::stop_token stop,
                  std::shared_ptr<const FduPageSource> source,
                  std::vector<std::size_t> pages) {
    auto stream = reader.openStream(source->asset);
    if (!stream) {
        throw std::runtime_error("FDU page source no longer supports block reads");
    }
    TimedAssetStream timed(*stream, result.timings.readMs, now, stop);
    const auto started = now();
    assignScene(result, detail::readFdu4dPages(timed, pool, context, std::move(source), std::move(pages)));
    result.timings.decodeMs = std::max(0., milliseconds(started, now()) - result.timings.readMs.value_or(0.));
}

template <class Read>
SceneLoadResult readScene(const ModelLimits& limits,
                          const MemoryBudget& resident,
                          const SceneLoader::Now& now,
                          std::stop_token stop,
                          Read read) {
    const auto start = now();
    SceneLoadResult result{};
    try {
        checkCancelled(stop);
        detail::DecodeContext context{limits, resident, {}};
        read(context, result);
        checkCancelled(stop);
        if (result.sequence) {
            if (!result.scene) {
                throw std::runtime_error("PLY Sequence requires static frames");
            }
            if (result.sequence->trackedGaussians &&
                result.scene->sourceCount() != result.sequence->trackedGaussians) {
                throw std::runtime_error(
                    "Tracked PLY frame does not match the declared source Gaussian count");
            }
            if (result.scene->memory.bytes() > limits.sequenceCacheBytes) {
                throw std::runtime_error("Sequence frame exceeds the configured cache budget");
            }
        }
    } catch (const std::exception& error) {
        result.scene.reset();
        result.sequence.reset();
        result.fdu4d.reset();
        result.error = error.what();
    }
    result.ioMilliseconds = milliseconds(start, now());
    return result;
}

void postResult(IExecutor& completions,
                SceneLoader::Completion completion,
                SceneLoadResult result,
                SceneLoader::Now now,
                SceneLoader::Clock::time_point acceptedAt) {
    const auto postedAt = now();
    const bool posted = completions.tryPost([completion = std::move(completion),
                                             result = std::move(result),
                                             now = std::move(now),
                                             acceptedAt,
                                             postedAt]() mutable {
        const auto completedAt = now();
        result.timings.completionQueueMs = milliseconds(postedAt, completedAt);
        result.timings.totalMs = milliseconds(acceptedAt, completedAt);
        completion(std::move(result));
    });
    if (!posted) {
        throw std::runtime_error("Scene completion executor rejected the result");
    }
}
}

struct SceneLoader::Request {
    std::string asset;
    std::shared_ptr<const FduPageSource> source;
    std::vector<std::size_t> pages;
    bool plyFrame = false;
};

SceneLoader::SceneLoader(IExecutor& worker,
                         IExecutor& completions,
                         IAssetReader& reader,
                         BytePool& pool,
                         ModelLimits limits,
                         Now now,
                         MemoryBudget::AvailableBytes available)
    : limits_(limits), resident_(limits.residentBytes, available), worker_(worker), completions_(completions),
      reader_(reader), pool_(pool), now_(std::move(now)) {}

bool SceneLoader::load(std::string asset, Completion completion, std::stop_token stop) {
    return enqueue({std::move(asset), {}, {}}, std::move(completion), stop);
}

bool SceneLoader::loadPlyFrame(std::string asset, Completion completion, std::stop_token stop) {
    return enqueue({std::move(asset), {}, {}, true}, std::move(completion), stop);
}

bool SceneLoader::loadFduPages(std::shared_ptr<const FduPageSource> source,
                               std::vector<std::size_t> pages,
                               Completion completion,
                               std::stop_token stop) {
    return source && enqueue({{}, std::move(source), std::move(pages)}, std::move(completion), stop);
}

bool SceneLoader::enqueue(Request request, Completion completion, std::stop_token stop) {
    if (!completion) {
        return false;
    }
    auto* reader = &reader_;
    auto* pool = &pool_;
    auto* completions = &completions_;
    const auto limits = limits_;
    const auto resident = resident_;
    const auto now = now_;
    const auto acceptedAt = now();
    // Admission estimates owned metadata; input leases and decoded results have separate budgets.
    const auto retainedMetadataBytes =
        sizeof(request) + request.asset.capacity() + 1 + request.pages.capacity() * sizeof(std::size_t) +
        sizeof(completion) + sizeof(limits) + sizeof(resident) + 3 * sizeof(void*) + sizeof(IExecutor::Task) +
        sizeof(now) + sizeof(acceptedAt) + sizeof(stop);
    // No loader capture: accepted work stays valid if this facade is destroyed first.
    return worker_.tryPost(
        [reader,
         pool,
         completions,
         limits,
         resident,
         now,
         acceptedAt,
         stop,
         request = std::move(request),
         completion = std::move(completion)]() mutable {
            const auto startedAt = now();
            auto result = readScene(limits, resident, now, stop, [&](auto& context, auto& result) {
                if (request.source) {
                    readFduPages(*reader,
                                 *pool,
                                 context,
                                 result,
                                 now,
                                 stop,
                                 std::move(request.source),
                                 std::move(request.pages));
                } else {
                    context.plyPreview = request.plyFrame && limits.plySequencePreview;
                    readModel(*reader, *pool, request.asset, context, result, now, stop);
                    if (result.fdu4d) {
                        StageTimer timer(result.timings.decodeMs, now);
                        result.openingBounds =
                            fduVisibleCenterBounds(*result.fdu4d, result.fdu4d->startTime, stop);
                    }
                }
            });
            result.timings.workerQueueMs = milliseconds(acceptedAt, startedAt);
            postResult(*completions, std::move(completion), std::move(result), now, acceptedAt);
        },
        retainedMetadataBytes);
}

SceneLoader::ExportReader SceneLoader::exportReader() const {
    auto limits = limits_;
    limits.plySequencePreview = false;
    limits.gpuPreviewBytes = 0;
    return [reader = &reader_, pool = &pool_, limits, resident = resident_, now = now_](
               std::string_view asset,
               std::shared_ptr<const FduPageSource> source,
               std::size_t page,
               std::stop_token stop) {
        return readScene(limits, resident, now, stop, [&](auto& context, auto& result) {
            if (source) {
                readFduPages(*reader, *pool, context, result, now, stop, std::move(source), {page});
            } else {
                readModel(*reader, *pool, asset, context, result, now, stop);
            }
        });
    };
}
}
