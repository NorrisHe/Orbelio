#pragma once
#include "memory_budget.hpp"
#include <algorithm>
#include <optional>

namespace orbelio {
struct HostMemorySample {
    std::size_t total = 0;
    std::size_t available = 0;
    std::optional<std::size_t> commitAvailable = std::nullopt;
};

struct GpuMemorySample {
    std::size_t localCapacity = 0;
    std::optional<std::size_t> localAvailable;
    bool sharesHostMemory = false;
};

struct MemoryCeilings {
    std::optional<std::size_t> usable;
    std::optional<std::size_t> application;
};

inline std::size_t usableMemoryBytes(std::size_t free) {
    return free - free / 10 - std::size_t(free % 10 != 0);
}

inline std::size_t hostWorkingHeadroom(HostMemorySample memory) {
    return usableMemoryBytes(std::min(memory.available, memory.total));
}

inline std::size_t hostAllocationHeadroom(HostMemorySample memory) {
    const auto physical = hostWorkingHeadroom(memory);
    return memory.commitAvailable ? std::min(physical, usableMemoryBytes(*memory.commitAvailable)) : physical;
}

inline std::size_t cpuApplicationBytes(HostMemorySample host) {
    const auto usable = hostAllocationHeadroom(host);
    return usable / 2 + usable / 8;
}

inline std::optional<std::size_t> gpuUsableBytes(GpuMemorySample gpu, std::optional<HostMemorySample> host) {
    if (!gpu.localAvailable) {
        return {};
    }
    auto usable = usableMemoryBytes(*gpu.localAvailable);
    if (gpu.sharesHostMemory && host) {
        usable = std::min(usable, hostWorkingHeadroom(*host));
    }
    return usable;
}

inline ModelLimits automaticCpuLimits(std::optional<HostMemorySample> memory) {
    ModelLimits limits{};
    if (memory) {
        const auto working = hostAllocationHeadroom(*memory);
        limits.inputBytes = std::min(working / 8, 1024 * limits.mebibyte);
        limits.decodedBytes = working / 2;
        limits.residentBytes = working / 2;
        limits.sequenceCacheBytes = limits.residentBytes / 2;
    }
    limits.gpuBytes = 0;
    return limits;
}

inline int ioConcurrency(int logicalProcessors,
                         std::size_t inputBytes,
                         std::optional<HostMemorySample> memory) {
    constexpr auto parallelInputBytes = 8 * ModelLimits::mebibyte;
    constexpr auto parallelHostHeadroom = 1024 * ModelLimits::mebibyte;
    return logicalProcessors >= 4 && inputBytes >= parallelInputBytes && memory &&
                   hostAllocationHeadroom(*memory) >= parallelHostHeadroom
               ? 2
               : 1;
}

inline std::size_t automaticGpuPreviewBytes(GpuMemorySample gpu,
                                            std::optional<HostMemorySample> host,
                                            std::size_t explicitAllocationBytes,
                                            std::size_t explicitPreviewBytes = 0) {
    constexpr auto fallbackHeapSlack = 512 * ModelLimits::mebibyte;
    constexpr auto quantum = 16 * ModelLimits::mebibyte;
    const auto fallback =
        gpu.localCapacity ? std::min(gpu.localCapacity / 2, fallbackHeapSlack) : fallbackHeapSlack;
    auto usable = gpuUsableBytes(gpu, host).value_or(usableMemoryBytes(fallback));
    if (gpu.sharesHostMemory && host) {
        usable = std::min(usable, hostWorkingHeadroom(*host));
    }
    auto target = explicitPreviewBytes ? std::min(explicitPreviewBytes, usable / 8 * 7) : usable / 4;
    if (gpu.sharesHostMemory && host) {
        target = std::min(target, hostWorkingHeadroom(*host) / 4);
    }
    if (explicitAllocationBytes) {
        target = std::min(target, explicitAllocationBytes / 2);
    }
    if (!explicitPreviewBytes && target >= quantum) {
        target = target / quantum * quantum;
    }
    return target;
}

class AdaptivePreviewBudget {
public:
    std::size_t observe(std::size_t proposed) {
        if (!bytes_ || proposed < bytes_) {
            bytes_ = proposed;
            recoverySamples_ = 0;
        } else if (proposed - bytes_ >=
                   std::max({1uz, bytes_ / 4, std::min(16 * ModelLimits::mebibyte, proposed / 8)})) {
            if (++recoverySamples_ >= 3) {
                bytes_ = proposed;
                recoverySamples_ = 0;
            }
        } else {
            recoverySamples_ = 0;
        }
        return bytes_;
    }

private:
    std::size_t bytes_ = 0;
    unsigned recoverySamples_ = 0;
};
}
