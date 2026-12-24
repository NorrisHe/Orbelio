#include "model_decode_internal.hpp"
#include <orbelio/core/fdu4d_scene.hpp>

namespace orbelio::detail {
namespace {
constexpr std::size_t fduHeaderBytes = 64;
constexpr std::size_t fduBaseFloats = 16;
constexpr double maximumSamples = 1'000'000;
constexpr float maximumParameter = 1e10f;

void readValues(const Bytes& input, std::size_t& offset, std::span<float> destination) {
    for (auto& value : destination) {
        value = input.f32(offset);
        require(std::isfinite(value) && std::abs(value) <= maximumParameter, "Invalid FDU parameter");
        offset += sizeof(float);
    }
}

void readGaussian(const Bytes& input, std::size_t& offset, Fdu4dScene& scene, std::size_t index) {
    readValues(input, offset, std::span(scene.spatial.positions).subspan(index * 3, 3));
    readValues(input, offset, std::span(scene.times).subspan(index, 1));
    readValues(input, offset, std::span(scene.spatial.logScales).subspan(index * 3, 3));
    readValues(input, offset, std::span(scene.spatial.rotations).subspan(index * 4, 4));
    readValues(input, offset, std::span(scene.velocities).subspan(index * 3, 3));
    readValues(input, offset, std::span(scene.variances).subspan(index, 1));
    require(scene.variances[index] > 0, "FDU temporal variance must be positive");
    readValues(input, offset, std::span(scene.spatial.opacityLogits).subspan(index, 1));
    readValues(input, offset, std::span(scene.spatial.sh0).subspan(index * 3, 3));
    const auto rest = scene.spatial.shRestCoefficients() * 3;
    readValues(input, offset, std::span(scene.spatial.shRest).subspan(index * rest, rest));
    const auto temporal = (rest + 3) * scene.temporalDegree;
    readValues(input, offset, std::span(scene.temporalSh).subspan(index * temporal, temporal));
}

void allocateTemporal(Fdu4dScene& scene, DecodeContext& context) {
    const auto count = scene.count();
    const auto coefficients = (scene.spatial.shDegree + 1) * (scene.spatial.shDegree + 1);
    const auto temporalFloats = 5 + coefficients * scene.temporalDegree * 3;
    const auto bytes = checkedProduct(count, temporalFloats * sizeof(float));
    context.checkWorking(bytes);
    scene.temporalMemory = context.resident.reserve(bytes);
    context.outputBytes += bytes;
    scene.resident = context.resident;
    scene.limits = context.limits;
    scene.times.resize(count);
    scene.variances.resize(count);
    scene.velocities.resize(count * 3);
    scene.temporalSh.resize(count * coefficients * scene.temporalDegree * 3);
}

struct FduLayout {
    std::size_t stride = 0;
    std::size_t count = 0;
    unsigned degree = 0;
    Fdu4dScene scene;
};

FduLayout readLayout(std::span<const std::byte> header, std::size_t fileBytes, const ModelLimits& limits) {
    const Bytes input(header);
    require(fileBytes >= fduHeaderBytes && header.size() >= fduHeaderBytes &&
                std::memcmp(header.data(), "FDU4DGS\0", 8) == 0,
            "Invalid FDU 4DGS intermediate header");
    require(input.u32(8) == 1 && input.u32(12) == fduHeaderBytes && input.u64(32) == 0,
            "Unsupported FDU 4DGS intermediate version or flags");
    const auto count = input.u64(16);
    require(count && count <= limits.maxGaussians, "Invalid FDU Gaussian count");
    const auto degree = input.u32(24);
    Fdu4dScene scene{};
    scene.temporalDegree = input.u32(28);
    scene.startTime = input.read<double>(40);
    scene.endTime = input.read<double>(48);
    scene.sampleRate = input.read<double>(56);
    require(std::isfinite(scene.startTime) && std::isfinite(scene.endTime) &&
                scene.endTime > scene.startTime && std::isfinite(scene.sampleRate) && scene.sampleRate > 0 &&
                (scene.endTime - scene.startTime) * scene.sampleRate <= maximumSamples,
            "Invalid FDU time range or sampling rate");
    require(degree <= 3 && scene.temporalDegree <= 2 && (!scene.temporalDegree || degree == 3),
            "Unsupported FDU SH layout (temporal SH requires spatial degree 3)");
    const auto coefficients = (degree + 1) * (degree + 1);
    const auto stride = (fduBaseFloats + coefficients * (scene.temporalDegree + 1) * 3) * sizeof(float);
    require(checkedProduct(count, stride) == fileBytes - fduHeaderBytes, "Invalid FDU payload length");
    return {stride, std::size_t(count), degree, std::move(scene)};
}

void allocateLayout(FduLayout& layout, DecodeContext& context, std::size_t count) {
    layout.scene.spatial = context.createScene(count, layout.degree, "FDU 4DGS");
    allocateTemporal(layout.scene, context);
}

void readRows(std::span<const std::byte> data, Fdu4dScene& scene, std::size_t start, std::size_t count) {
    const Bytes input(data);
    std::size_t offset = 0;
    for (std::size_t index = start; index < start + count; ++index) {
        readGaussian(input, offset, scene, index);
    }
}

auto readHeader(IAssetStream& stream) {
    std::array<std::byte, fduHeaderBytes> header{};
    require(stream.size() >= header.size(), "Invalid FDU 4DGS intermediate header");
    stream.read(header);
    return header;
}

void readRange(IAssetStream& stream,
               BytePool::Lease& buffer,
               FduLayout& layout,
               std::size_t start,
               std::size_t count) {
    const auto batch = buffer.bytes().size() / layout.stride;
    for (std::size_t offset = 0; offset < count;) {
        const auto points = std::min(batch, count - offset);
        const auto bytes = buffer.bytes().first(points * layout.stride);
        stream.read(bytes);
        readRows(bytes, layout.scene, start + offset, points);
        offset += points;
    }
}

BytePool::Lease inputBuffer(BytePool& pool, const ModelLimits& limits, const FduLayout& layout) {
    const auto batch =
        std::min(layout.scene.count(), std::min(limits.inputBytes, IAssetStream::blockBytes) / layout.stride);
    require(batch != 0, "FDU input pool budget cannot hold a Gaussian record");
    return pool.acquire(batch * layout.stride);
}

std::size_t pointsInPage(std::size_t count, std::size_t page) {
    return std::min(FduPageSource::pageGaussians, count - page * FduPageSource::pageGaussians);
}

std::size_t numPages(std::size_t count) {
    constexpr auto pageSize = FduPageSource::pageGaussians;
    return (count + pageSize - 1) / pageSize;
}

void readPageSamples(IAssetStream& stream, const FduLayout& layout, FduPageSource& source) {
    constexpr auto timeOffset = 3 * sizeof(float);
    constexpr auto varianceOffset = 14 * sizeof(float);
    std::array<std::byte, varianceOffset + sizeof(float)> record{};
    const auto pages = numPages(layout.count);
    for (std::size_t page = 0; page < pages; ++page) {
        const auto count = pointsInPage(layout.count, page);
        for (std::size_t sample = 0; sample < FduPageSource::samplesPerPage; ++sample) {
            const auto index =
                page * FduPageSource::pageGaussians + sample * count / FduPageSource::samplesPerPage;
            require(stream.seek(fduHeaderBytes + index * layout.stride), "Cannot seek to FDU page sample");
            stream.read(record);
            const Bytes input(record);
            const auto time = input.f32(timeOffset);
            const auto variance = input.f32(varianceOffset);
            require(std::isfinite(time) && std::abs(time) <= maximumParameter && std::isfinite(variance) &&
                        variance > 0 && variance <= maximumParameter,
                    "Invalid FDU page temporal sample");
            source.samples.push_back({time, variance});
        }
    }
}

std::shared_ptr<const FduPageSource> createPageSource(IAssetStream& stream,
                                                      DecodeContext& context,
                                                      const FduLayout& layout,
                                                      const std::array<std::byte, fduHeaderBytes>& header,
                                                      std::string asset) {
    const auto sampleCount = numPages(layout.count) * FduPageSource::samplesPerPage;
    const auto catalogBytes =
        sizeof(FduPageSource) + sampleCount * sizeof(FduPageSource::Sample) + asset.capacity() + 1;
    const auto snapshotBudget =
        std::min(context.limits.decodedBytes,
                 (context.limits.residentBytes - std::min(context.limits.residentBytes, catalogBytes)) / 3);
    const auto cpuPoints = snapshotBudget / (layout.stride + framingFloatCount * sizeof(float));
    const auto pages = cpuPoints / FduPageSource::pageGaussians;
    const auto gpuPage = (layout.stride + sizeof(float)) * FduPageSource::pageGaussians;
    require(pages && context.limits.gpuPreviewBytes >= gpuPage,
            "FDU preview budgets cannot hold a decoded page and its replacement");
    auto source = std::make_shared<FduPageSource>();
    source->memory = context.resident.reserve(catalogBytes);
    source->asset = std::move(asset);
    source->header = header;
    source->sourceCount = layout.count;
    source->fileBytes = stream.size();
    source->pageLimit = pages;
    source->gpuBytesPerPage = gpuPage;
    source->maxDecodedBytesPerPage =
        (layout.stride + framingFloatCount * sizeof(float)) * FduPageSource::pageGaussians;
    source->samples.reserve(sampleCount);
    readPageSamples(stream, layout, *source);
    return source;
}

Fdu4dScene readSelectedPages(IAssetStream& stream,
                             BytePool& pool,
                             DecodeContext& context,
                             FduLayout layout,
                             std::shared_ptr<const FduPageSource> source,
                             std::vector<std::size_t> pages) {
    require(!pages.empty() && pages.size() <= source->pageLimit && std::ranges::is_sorted(pages) &&
                pages.back() < numPages(layout.count) && std::ranges::adjacent_find(pages) == pages.end(),
            "Invalid FDU page selection");
    const auto count =
        (pages.size() - 1) * FduPageSource::pageGaussians + pointsInPage(layout.count, pages.back());
    allocateLayout(layout, context, count);
    auto buffer = inputBuffer(pool, context.limits, layout);
    std::size_t offset = 0;
    for (const auto page : pages) {
        const auto first = page * FduPageSource::pageGaussians;
        const auto count = pointsInPage(layout.count, page);
        require(stream.seek(fduHeaderBytes + first * layout.stride), "Cannot seek to FDU page");
        readRange(stream, buffer, layout, offset, count);
        offset += count;
    }
    buffer = {};
    finishDecodedScene(layout.scene.spatial);
    layout.scene.pageSource = std::move(source);
    layout.scene.sourcePages = std::move(pages);
    return std::move(layout.scene);
}
}

Fdu4dScene readFdu4d(std::span<const std::byte> data, DecodeContext& context) {
    auto layout = readLayout(data, data.size(), context.limits);
    allocateLayout(layout, context, layout.count);
    auto& scene = layout.scene;
    readRows(data.subspan(fduHeaderBytes), scene, 0, scene.count());
    finishDecodedScene(scene.spatial);
    return std::move(scene);
}

Fdu4dScene readFdu4d(IAssetStream& stream, BytePool& pool, DecodeContext& context) {
    auto layout = readLayout(readHeader(stream), stream.size(), context.limits);
    allocateLayout(layout, context, layout.count);
    auto& scene = layout.scene;
    auto buffer = inputBuffer(pool, context.limits, layout);
    readRange(stream, buffer, layout, 0, layout.count);
    buffer = {};
    finishDecodedScene(scene.spatial);
    return std::move(scene);
}

Fdu4dScene readFdu4dPreview(IAssetStream& stream, BytePool& pool, DecodeContext& context, std::string asset) {
    const auto header = readHeader(stream);
    auto layout = readLayout(header, stream.size(), context.limits);
    if (layout.count <= context.limits.gpuPreviewBytes / (layout.stride + sizeof(float)) &&
        layout.count <= std::min(context.limits.decodedBytes, context.limits.residentBytes) /
                            (layout.stride + framingFloatCount * sizeof(float))) {
        allocateLayout(layout, context, layout.count);
        auto buffer = inputBuffer(pool, context.limits, layout);
        readRange(stream, buffer, layout, 0, layout.count);
        buffer = {};
        finishDecodedScene(layout.scene.spatial);
        return std::move(layout.scene);
    }
    auto source = createPageSource(stream, context, layout, header, std::move(asset));
    auto pages = source->pagesAt(layout.scene.startTime, context.limits.gpuPreviewBytes);
    return readSelectedPages(stream, pool, context, std::move(layout), std::move(source), std::move(pages));
}

Fdu4dScene readFdu4dPages(IAssetStream& stream,
                          BytePool& pool,
                          DecodeContext& context,
                          std::shared_ptr<const FduPageSource> source,
                          std::vector<std::size_t> pages) {
    require(bool(source), "Missing FDU page source");
    const auto header = readHeader(stream);
    require(header == source->header && stream.size() == source->fileBytes,
            "FDU source changed after opening");
    return readSelectedPages(stream,
                             pool,
                             context,
                             readLayout(header, stream.size(), context.limits),
                             std::move(source),
                             std::move(pages));
}
}
