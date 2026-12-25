#include "native_gaussian_renderer.hpp"
#include "native_frame_commands.hpp"
#include "native_frame_output.hpp"
#include "native_projection.hpp"
#include "native_rasterizer.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>

namespace orbelio {
namespace {
using Clock = std::chrono::steady_clock;
using Stamp = NativeFrameCommands::Stamp;
constexpr auto counterInterval = std::chrono::milliseconds(250);
constexpr double fullTurnDegrees = 360.;

double milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void resolveRasterMode(FrameState& frame) {
    auto& settings = frame.renderSettings;
    if (settings.rasterMode != RasterMode::Automatic) {
        return;
    }
    settings.rasterMode = frame.sequenceIsTracked ? RasterMode::TiledCompute : RasterMode::OrderedQuads;
    if (frame.sequenceIsTracked) {
        settings.tileBinningWidth = 64;
    }
}

void validateSettings(const RenderSettings& settings) {
    if (std::uint32_t(settings.rasterMode) > std::uint32_t(RasterMode::Automatic) ||
        std::uint32_t(settings.attributeView) > std::uint32_t(AttributeView::Scale) ||
        !std::isfinite(settings.attributeMinimum) || !std::isfinite(settings.attributeMaximum) ||
        settings.tilePairCapacity > 8'000'000 ||
        (settings.tileBinningWidth != 16 && settings.tileBinningWidth != 32 &&
         settings.tileBinningWidth != 64) ||
        !validOutputs(settings.outputs) || std::ranges::any_of(settings.background, [](float value) {
            return !std::isfinite(value) || value < 0;
        })) {
        throw std::invalid_argument("Invalid render outputs or background");
    }
}

struct PreparedFrame {
    CameraView camera;
    NativeCapturePlan capture;
    std::size_t uploadEnd = 0;
    std::size_t capacity = 0;
    std::size_t requiredStagingBytes = 0;
    bool sample = false;
};
}

struct NativeGaussianRenderer::Impl {
    NativeBufferCounts counts;
    NativeSceneUpload model;
    NativeProjection projection;
    NativeFrameOutput output;
    NativeRasterizer rasterizer;
    NativeFrameCommands commands;
    Clock::time_point lastCounterSample;
    std::size_t lastPreviewBudget = 0;

    Impl(DeviceContext context, VmaAllocator allocator, std::string_view directory)
        : model(allocator, counts), projection(context, allocator, counts, directory),
          output(context, allocator, counts, directory),
          rasterizer(context, allocator, counts, output.targets(), directory), commands(context) {}

    void reserveMandatoryStorage(const FrameState& frame,
                                 const PreparedFrame& prepared,
                                 FrameReport& report) {
        model.reserveModel(prepared.uploadEnd);
        const auto& crop = model.cropMask();
        projection.reserve(prepared.capacity, crop ? crop->size() : 0);
        output.reserveTargets(frame, prepared.capture.count != 0, report);
        projection.reserveNormals(prepared.capacity, output.targets().hasNormals());
        rasterizer.ensureNormals();
        model.reserveUpload(prepared.uploadEnd);
        output.reserveCapture(frame, prepared.capture);
    }

    void reserveFrameStorage(const FrameState& frame, const PreparedFrame& prepared, FrameReport& report) {
        try {
            reserveMandatoryStorage(frame, prepared, report);
        } catch (const VulkanError& error) {
            if (!rasterizer.tiled() || !nativeAllocationFailed(error)) {
                throw;
            }
            // A retained optional tile pool must not starve a larger mandatory model or upload.
            rasterizer.releaseTiles();
            reserveMandatoryStorage(frame, prepared, report);
        }
    }

    void planUpload(PreparedFrame& prepared, const FrameState& frame, std::size_t end, bool capturePending) {
        prepared.uploadEnd = end;
        prepared.requiredStagingBytes = model.requiredStagingBytes(end);
        constexpr auto pageSize = NativeSceneUpload::pageGaussians;
        const auto alignedEnd = ((end + pageSize - 1) / pageSize) * pageSize;
        prepared.capacity = std::min(alignedEnd, model.targetCount());
        prepared.capture =
            capturePending && end == model.targetCount() ? nativeCapturePlan(frame) : NativeCapturePlan{};
    }

    void prepareUpload(PreparedFrame& prepared,
                       const FrameState& frame,
                       FrameReport& report,
                       bool capturePending) {
        if (model.canUploadSequenceFrame(frame)) {
            planUpload(prepared, frame, model.targetCount(), capturePending);
            try {
                reserveFrameStorage(frame, prepared, report);
                return;
            } catch (const VulkanError& error) {
                if (!nativeAllocationFailed(error)) {
                    throw;
                }
                model.releaseStaging();
                projection.releaseStorage();
            }
        }
        planUpload(prepared, frame, model.uploadEnd(frame), capturePending);
        reserveFrameStorage(frame, prepared, report);
    }

    PreparedFrame prepareFrame(const FrameState& frame,
                               const GaussianTemporalView& temporal,
                               FrameReport& report) {
        if (!frame.width || !frame.height) {
            throw std::invalid_argument("Viewport dimensions must be positive");
        }
        validateSettings(frame.renderSettings);
        PreparedFrame prepared{};
        prepared.camera = cameraView(frame.camera, frame.width, frame.height);
        const auto change = model.select(frame, temporal);
        const auto previewBudget =
            temporal.active() || frame.scene->sourceGaussians ? frame.renderSettings.gpuPreviewBytes : 0;
        if (previewBudget && (!lastPreviewBudget || previewBudget < lastPreviewBudget)) {
            projection.releaseStorage();
            rasterizer.releaseTiles();
        }
        lastPreviewBudget = previewBudget;
        if (change == NativeSceneUpload::Change::Upload) {
            rasterizer.clearRejection();
        }
        const bool changed = change != NativeSceneUpload::Change::None;
        if (changed) {
            output.invalidateCapture();
        }
        const bool pending = output.capturePending(frame);
        prepareUpload(prepared, frame, report, pending);
        const bool complete = prepared.uploadEnd == model.targetCount();
        prepared.sample = changed || pending || (model.uploadedCount() < model.targetCount() && complete) ||
                          Clock::now() - lastCounterSample >= counterInterval;
        if (rasterizer.prepare(frame, prepared.capacity, projection.normalStorageBytes())) {
            prepared.sample = true;
        }
        return prepared;
    }

    void recordReadbacks(VkCommandBuffer command, bool sampled, bool captured) {
        if (sampled) {
            nativeMemoryBarrier(command,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_ACCESS_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_READ_BIT);
            projection.recordTelemetry(command, captured);
            rasterizer.recordTelemetry(command);
        }
        if (sampled || captured) {
            nativeMemoryBarrier(command,
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_HOST_BIT,
                                VK_ACCESS_HOST_READ_BIT);
        }
    }

    void recordFrame(const FrameState& frame, const PreparedFrame& prepared, NativeDisplayTarget display) {
        const bool captured = prepared.capture.count != 0;
        const auto count = static_cast<std::uint32_t>(prepared.uploadEnd);
        const auto command = commands.begin();
        model.recordUpload(command, prepared.uploadEnd);
        commands.stamp(Stamp::ProjectionBegin);
        projection.project(command, frame, prepared.camera, model, count, captured);
        commands.stamp(Stamp::ProjectionEnd);
        projection.shade(command, frame, prepared.camera, model, count, captured);
        commands.stamp(Stamp::ShadingEnd);
        projection.sort(command, count);
        commands.stamp(Stamp::SortEnd);
        const auto input = projection.rasterInput(count);
        rasterizer.recordBinning(command, frame, input, commands.tileQueries(captured));
        commands.stamp(Stamp::BinningEnd);
        rasterizer.record(command, frame, input, commands.fragmentQuery(captured), captured);
        commands.stamp(Stamp::RasterEnd);
        output.composeImage(command, frame, display);
        commands.stamp(Stamp::CompositionEnd);
        output.recordCapture(command, frame, display.image, prepared.capture);
        recordReadbacks(command, prepared.sample, captured);
        output.publishLayouts(command, display.image, captured ? frame.captureOutputs : RenderOutput(0));
    }

    void readResults(const FrameState& frame, FrameReport& report, const PreparedFrame& prepared) {
        const auto start = Clock::now();
        const bool captured = prepared.capture.count != 0;
        commands.readTimestamps(frame, report, rasterizer.tiled(), captured);
        commands.readStatistics(report.backend, captured);
        report.backend.independentlyProjectedGaussians.reset();
        report.backend.projectionDiagnostics.reset();
        if (prepared.sample) {
            projection.readTelemetry(report.backend, captured);
            rasterizer.readTelemetry(captured);
            report.backend.telemetryFrameIndex = report.frame.frameIndex + 1;
            lastCounterSample = Clock::now();
        } else if (!captured) {
            rasterizer.clearTileDiagnostics();
        }
        report.backend.telemetryAgeMs = milliseconds(lastCounterSample);
        report.frame.queryReadbackCpuMs = milliseconds(start);
        output.readCapture(frame, prepared.capture);
    }

    void fillReport(const FrameState& state, FrameReport& report, const PreparedFrame& prepared) const {
        auto& frame = report.frame;
        frame.gaussianCount = model.scene().sourceCount();
        frame.reducedPlyPreview =
            model.scene().sourceGaussians && model.scene().sourceCount() != model.targetCount();
        frame.submittedGaussians = model.uploadedCount();
        frame.budgetedGaussians = model.targetCount();
        frame.refining = frame.submittedGaussians < frame.budgetedGaussians;
        frame.limitedGpuPreview = model.limitedPreview();
        frame.sceneUploads = model.uploads();
        frame.orbitDegrees = std::fmod(state.camera.yawDegrees + fullTurnDegrees, fullTurnDegrees);
        frame.temporalEvaluationCpuMs.reset();
        auto& stats = report.backend;
        stats.gsBufferAllocations = counts.allocations;
        stats.gsBufferReuses = counts.reuses;
        stats.gsGrowths = counts.growths;
        stats.modelBytes = model.bytes();
        stats.modelStagingBytes = model.stagingBytes();
        stats.modelResidentBytes = stats.modelBytes - stats.modelStagingBytes;
        stats.modelRequiredBytes = model.requiredModelBytes();
        stats.modelRequiredStagingBytes = prepared.requiredStagingBytes;
        stats.modelResidentPages = model.residentPages();
        stats.modelPageEvictions = model.evictions();
        stats.gpuPreviewBudgetBytes =
            (frame.limitedGpuPreview || frame.reducedPlyPreview) ? state.renderSettings.gpuPreviewBytes : 0;
        stats.preprocessingBytes = projection.preprocessingBytes();
        stats.sortingBytes = projection.sortingBytes() + rasterizer.sortingBytes();
        stats.pixelBytes = output.targets().bytes();
        stats.telemetryBytes =
            projection.telemetryBytes() + rasterizer.telemetryBytes() + output.telemetryBytes();
        rasterizer.fillStats(state, stats);
        output.fillCaptureStats(frame);
        stats.gsReservedBytes = stats.modelBytes + stats.preprocessingBytes + stats.sortingBytes +
                                stats.pixelBytes + stats.telemetryBytes;
    }

    void render(FrameState frame,
                const GaussianTemporalView& temporal,
                NativeDisplayTarget display,
                FrameReport& report) {
        resolveRasterMode(frame);
        const auto prepared = prepareFrame(frame, temporal, report);
        recordFrame(frame, prepared, display);
        report.frame.backendWaitMs = commands.submitAndWait();
        model.commitUpload(prepared.uploadEnd);
        projection.commitCropMask(model.cropMask());
        output.completeSubmission();
        readResults(frame, report, prepared);
        fillReport(frame, report, prepared);
    }
};

NativeGaussianRenderer::NativeGaussianRenderer(DeviceContext context,
                                               VmaAllocator allocator,
                                               std::string directory)
    : impl_(std::make_unique<Impl>(context, allocator, directory)) {}

NativeGaussianRenderer::~NativeGaussianRenderer() = default;

VulkanRenderImages NativeGaussianRenderer::outputImages() const {
    return impl_->output.targets().outputImages();
}

void NativeGaussianRenderer::render(const FrameState& frame,
                                    VkImage image,
                                    VkImageView view,
                                    bool initialized,
                                    FrameReport& report) {
    impl_->render(frame, {}, {image, view, initialized}, report);
}

void NativeGaussianRenderer::renderTemporal(const FrameState& frame,
                                            const GaussianTemporalView& temporal,
                                            VkImage image,
                                            VkImageView view,
                                            bool initialized,
                                            FrameReport& report) {
    const auto count = frame.scene ? frame.scene->count() : 0;
    const auto coefficients = frame.scene ? (frame.scene->shRestCoefficients() + 1) * 3 : 0;
    if (!count || temporal.times.size() != count || temporal.variances.size() != count ||
        temporal.velocities.size() != count * 3 ||
        temporal.harmonics.size() != count * coefficients * temporal.degree || temporal.degree > 2 ||
        !std::isfinite(temporal.time) || !std::isfinite(temporal.period) || temporal.period <= 0) {
        throw std::invalid_argument("Invalid Gaussian temporal frame");
    }
    impl_->render(frame, temporal, {image, view, initialized}, report);
}
}
