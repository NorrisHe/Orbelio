#include <orbelio/core/byte_pool.hpp>
#include <orbelio/core/resource_budget.hpp>
#include <iostream>
#include <stdexcept>
#include <vector>

static void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

static void activeStorageSurvivesPoolGrowth() {
    constexpr std::size_t slotBytes = 4096;
    constexpr std::size_t additionalLeases = 64;
    orbelio::BytePool pool(slotBytes * (additionalLeases + 1));
    auto first = pool.acquire(16);
    auto* address = first.bytes().data();
    first.bytes()[0] = std::byte{42};
    std::vector<orbelio::BytePool::Lease> leases;
    for (std::size_t index = 0; index < additionalLeases; ++index) {
        leases.push_back(pool.acquire(16));
    }
    require(first.bytes().data() == address && first.bytes()[0] == std::byte{42},
            "Growing the pool moved active byte storage");
    leases.clear();
    pool.trim();
    require(pool.stats().activeBytes == slotBytes && first.bytes().data() == address,
            "Trimming other slots invalidated an active lease");
}

static void resourceBudgetHandlesPressureAndFallback() {
    using namespace orbelio;
    constexpr auto mib = ModelLimits::mebibyte;
    const HostMemorySample host{8192 * mib, 3072 * mib};
    const auto cpu = automaticCpuLimits(host);
    require(usableMemoryBytes(100) == 90 && usableMemoryBytes(101) == 90 &&
                cpu.residentBytes == usableMemoryBytes(host.available) / 2 &&
                cpu.inputBytes == usableMemoryBytes(host.available) / 8 &&
                cpuApplicationBytes(host) < hostWorkingHeadroom(host) &&
                ioConcurrency(8, cpu.inputBytes, host) == 2 && ioConcurrency(8, 4 * mib, host) == 1,
            "CPU model and worker budget did not reserve host headroom");
    const auto fallback = automaticCpuLimits(std::nullopt);
    require(fallback.residentBytes == ModelLimits{}.residentBytes &&
                automaticGpuPreviewBytes({}, std::nullopt, 0) == 112 * mib &&
                !gpuUsableBytes({}, std::nullopt),
            "Missing resource queries did not select bounded defaults");
    const GpuMemorySample discrete{8192 * mib, 4096 * mib, false};
    const GpuMemorySample uma{8192 * mib, 4096 * mib, true};
    require(automaticGpuPreviewBytes(discrete, host, 0) == 912 * mib &&
                automaticGpuPreviewBytes(uma, host, 0) == 688 * mib &&
                automaticGpuPreviewBytes(uma, host, 384 * mib) == 192 * mib &&
                automaticGpuPreviewBytes(uma, host, 384 * mib, 96 * mib) == 96 * mib &&
                gpuUsableBytes(uma, host) == usableMemoryBytes(host.available),
            "Shared GPU memory or explicit allocation limit was double-counted");
    const HostMemorySample pressure{8192 * mib, 256 * mib};
    require(automaticGpuPreviewBytes(uma, pressure, 0) == 48 * mib &&
                automaticGpuPreviewBytes({8192 * mib, 0uz, false}, host, 0) == 0,
            "Resource pressure was treated as missing data");
    const HostMemorySample commitPressure{8192 * mib, 3072 * mib, 256 * mib};
    require(hostWorkingHeadroom(commitPressure) == hostWorkingHeadroom(host) &&
                cpuApplicationBytes(commitPressure) < cpuApplicationBytes(host) &&
                gpuUsableBytes(uma, commitPressure) == gpuUsableBytes(uma, host) &&
                automaticGpuPreviewBytes(uma, commitPressure, 0) == 48 * mib &&
                automaticGpuPreviewBytes(discrete, commitPressure, 0) == 912 * mib,
            "Commit pressure changed the physical-memory reading or left allocations uncapped");
    AdaptivePreviewBudget budget;
    require(budget.observe(512 * mib) == 512 * mib && budget.observe(128 * mib) == 128 * mib &&
                budget.observe(256 * mib) == 128 * mib && budget.observe(256 * mib) == 128 * mib &&
                budget.observe(128 * mib) == 128 * mib && budget.observe(256 * mib) == 128 * mib &&
                budget.observe(256 * mib) == 128 * mib && budget.observe(256 * mib) == 256 * mib,
            "Adaptive budget did not react to pressure or oscillation");
    require(budget.observe(240 * mib) == 240 * mib && budget.observe(272 * mib) == 240 * mib &&
                budget.observe(256 * mib) == 240 * mib && budget.observe(272 * mib) == 240 * mib &&
                budget.observe(256 * mib) == 256 * mib,
            "A small recovery did not restore the budget after sustained headroom");
    require(budget.observe(1) == 1 && budget.observe(mib) == 1 && budget.observe(mib) == 1 &&
                budget.observe(mib) == mib,
            "A small manually capped preview could not recover after pressure");
}

int main() {
    try {
        activeStorageSurvivesPoolGrowth();
        resourceBudgetHandlesPressureAndFallback();
        orbelio::BytePool pool(8192);
        auto first = pool.acquire(4000);
        auto* address = first.bytes().data();
        first.bytes()[0] = std::byte{42};
        auto moved = std::move(first);
        require(!first && moved.bytes()[0] == std::byte{42}, "Move lost ownership or data");
        pool.trim();
        require(pool.stats().reservedBytes == 4096, "Trim reclaimed an active lease");
        moved = {};
        auto second = pool.acquire(128);
        require(second.bytes().data() == address, "Expected reuse of released storage");
        require(pool.stats().allocations == 1 && pool.stats().reuses == 1, "Incorrect pool counters");
        bool rejected = false;
        try {
            auto oversized = pool.acquire(8192);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "Budget must account for active leases");
        second = {};
        auto grown = pool.acquire(8192);
        require(pool.stats().reservedBytes == 8192, "Idle storage was not evicted for growth");
        grown = {};
        pool.trim();
        require(pool.stats().activeBytes == 0 && pool.stats().reservedBytes == 0,
                "Pool did not release idle storage");
        orbelio::BytePool::Lease surviving;
        {
            orbelio::BytePool temporary(4096);
            surviving = temporary.acquire(16);
        }
        surviving.bytes()[0] = std::byte{7};
        require(surviving.bytes()[0] == std::byte{7}, "Lease did not outlive public pool owner");
        std::cout << "CPU pool lifecycle, reuse, budget, trim and lease lifetime: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
