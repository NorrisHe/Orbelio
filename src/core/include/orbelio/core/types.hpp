#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <map>
#include "static_scene.hpp"
#include "fdu4d_scene.hpp"
#include "camera.hpp"
#include "render_settings.hpp"
#include "gaussian_transform.hpp"
#include <vector>

namespace orbelio {
enum class RenderFailure { None, Capacity, DeviceLost, Other };

struct FrameCapture {
    std::uint64_t requestId = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    RenderOutput outputs = RenderOutput::Display;
    std::vector<std::uint8_t> rgba;
    // Premultiplied RGB in the scene's color space, and opacity, without background. Four floats/pixel.
    std::vector<float> floatColorAlpha;
    // Weighted camera Z, expected camera Z, transmittance, opacity. Four floats per pixel.
    std::vector<float> depth;
    // Weighted camera-facing world-space shortest axes (XYZ), then transmittance.
    // The signed sum retains the coverage weight. Background is (0, 0, 0, 1).
    std::vector<float> normals;
};

using GaussianTransforms = std::map<std::size_t, GaussianTransform>;
using GaussianCrop = std::vector<std::size_t>;

struct GaussianEditLayer {
    std::shared_ptr<const GaussianTransforms> transforms;
    std::shared_ptr<const GaussianCrop> crop;

    std::size_t size() const { return (transforms ? transforms->size() : 0) + (crop ? crop->size() : 0); }

    bool operator==(const GaussianEditLayer& other) const {
        const bool sameTransforms = transforms == other.transforms ||
                                    (transforms && other.transforms && *transforms == *other.transforms);
        const bool sameCrop = crop == other.crop || (crop && other.crop && *crop == *other.crop);
        return sameTransforms && sameCrop;
    }
};

using GaussianEditDocument = std::map<std::optional<double>, GaussianEditLayer>;
inline constexpr std::size_t gaussianEditPointLimit = 1'048'576;

struct GaussianDragPreview {
    std::shared_ptr<const std::vector<std::size_t>> indices;
    GaussianTransform delta{};
    std::optional<float> opacityOverride;
    std::optional<std::array<float, 3>> baseColorDcOverride;
    std::uint64_t serial = 0;

    bool operator==(const GaussianDragPreview&) const = default;
};

struct FrameState {
    std::shared_ptr<const StaticScene> scene;
    std::shared_ptr<const Fdu4dScene> fdu4d;
    std::uint64_t sceneVersion = 0;
    CameraState camera{};
    std::uint64_t captureRequestId = 0; // Zero keeps viewport pixels on the GPU.
    RenderOutput captureOutputs = RenderOutput::Display;
    std::size_t captureBudgetBytes = 64 * 1024 * 1024;
    double timestampSeconds = 0.0;
    std::uint32_t width = 1;
    std::uint32_t height = 1;
    RenderSettings renderSettings;
    std::shared_ptr<const GaussianTransforms> transforms;
    std::shared_ptr<const GaussianCrop> crop;
    std::optional<GaussianDragPreview> dragPreview;
    bool sequenceIsTracked = false;
};

struct PoolStats {
    std::size_t activeBytes = 0;
    std::size_t reservedBytes = 0;
    std::size_t peakBytes = 0;
    std::uint64_t allocations = 0;
    std::uint64_t reuses = 0;
};

// What any renderer must report about one frame. Implementation-specific counters live with the
// backend (src/gpu/vulkan/renderer_stats.hpp) so swapping it never touches core.
struct FrameStats {
    std::uint64_t sceneVersion = 0;
    std::uint64_t gaussianCount = 0;
    std::uint64_t sceneUploads = 0;
    std::uint64_t pixelReadbacks = 0;
    std::uint64_t submittedGaussians = 0;
    std::uint64_t budgetedGaussians = 0;
    bool refining = false;
    bool limitedGpuPreview = false;
    bool reducedPlyPreview = false;
    double orbitDegrees = 0;
    std::shared_ptr<const FrameCapture> capture;

    std::optional<double> projectionGpuMs;
    std::optional<double> shadingGpuMs;
    std::optional<double> sortingGpuMs;
    std::optional<double> binningGpuMs;
    std::optional<double> rasterGpuMs;
    std::optional<double> composeGpuMs;
    std::optional<double> gpuRenderMs;
    std::optional<double> temporalEvaluationCpuMs;
    std::optional<double> frameIntervalMs;
    std::optional<double> presentationIntervalMs;
    double completeFrameMs = 0;
    double cpuSubmitMs = 0.0;
    double gpuWaitMs = 0.0;
    double backendWaitMs = 0;
    double queryReadbackCpuMs = 0;

    std::uint32_t viewportWidth = 0;
    std::uint32_t viewportHeight = 0;
    std::uint64_t frameIndex = 0;
    RenderFailure failure = RenderFailure::None;
};

} // namespace orbelio
