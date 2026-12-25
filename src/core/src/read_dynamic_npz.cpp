#include "read_dynamic_npz.hpp"
#include "model_decode_internal.hpp"
#include "model_npy.hpp"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <numbers>

namespace orbelio::detail {
namespace {
constexpr auto positionName = "means3D.npy";
constexpr auto colorName = "rgb_colors.npy";
constexpr auto rotationName = "unnorm_rotations.npy";
constexpr auto opacityName = "logit_opacities.npy";
constexpr auto scaleName = "log_scales.npy";
constexpr auto framesPerSecond = 20.;
constexpr auto maximumFrames = 100000uz;
constexpr auto persistentMetadataBytes = 4096uz;

const ZipMember& memberOf(const ZipDirectory& directory, std::string_view name) {
    const auto* member = directory.find(name);
    if (!member) {
        throw std::runtime_error("Dynamic 3D Gaussians archive is missing " + std::string(name));
    }
    return *member;
}

bool shapeIs(const NpyArray& array, std::initializer_list<std::size_t> expected) {
    return std::ranges::equal(array.shape(), expected);
}

class DynamicGaussianSource final : public IndexedFrameSource {
public:
    DynamicGaussianSource(IAssetStream& input,
                          const ZipDirectory& directory,
                          std::string_view asset,
                          DecodeContext& context)
        : asset_(asset), fileSize_(directory.fileSize),
          positions_(input, directory, memberOf(directory, positionName), context),
          colors_(input, directory, memberOf(directory, colorName), context),
          rotations_(input, directory, memberOf(directory, rotationName), context) {
        const NpyArray scales(input, directory, memberOf(directory, scaleName), context);
        const NpyArray opacities(input, directory, memberOf(directory, opacityName), context);
        validateShapes(scales, opacities, context);
        const auto parameterBytes = checkedProduct(count_, 4 * sizeof(float));
        parameters_ = context.resident.reserve(parameterBytes);
        scales_.resize(count_ * 3);
        opacities_.resize(count_);
        scales.read(input, context, 0, scales_);
        opacities.read(input, context, 0, opacities_);
        for (const auto value : scales_) {
            require(std::isfinite(value) && std::abs(value) <= StaticScene::logScaleLimit,
                    "Nonfinite/out-of-range Gaussian parameter");
        }
        for (const auto value : opacities_) {
            require(std::isfinite(value) && std::abs(value) <= StaticScene::coordinateLimit,
                    "Nonfinite/out-of-range Gaussian parameter");
        }
        auto minScale = std::max({scales_[0], scales_[1], scales_[2]});
        auto maxScale = minScale;
        for (std::size_t i = 1; i < count_; ++i) {
            const auto axisMax = std::max({scales_[i * 3], scales_[i * 3 + 1], scales_[i * 3 + 2]});
            minScale = std::min(minScale, axisMax);
            maxScale = std::max(maxScale, axisMax);
        }
        logScaleRange_ = std::array{minScale, maxScale};
    }

    std::string_view asset() const override { return asset_; }

    std::size_t frameCount() const { return frames_; }

    std::size_t pointCount() const { return count_; }

    StaticScene read(IAssetStream& input,
                     const ModelLimits& limits,
                     const MemoryBudget& resident,
                     std::size_t index) const override {
        require(index < frames_ && input.size() == fileSize_,
                "Dynamic Gaussian archive or frame has changed");
        DecodeContext context{limits, resident, {}};
        auto scene = context.createScene(count_, 0, "Dynamic 3D Gaussians");
        scene.usesPrecomputedRgb = true;
        positions_.read(input, context, index * scene.positions.size(), scene.positions);
        rotations_.read(input, context, index * scene.rotations.size(), scene.rotations);
        colors_.read(input, context, index * scene.sh0.size(), scene.sh0);
        std::ranges::copy(scales_, scene.logScales.begin());
        std::ranges::copy(opacities_, scene.opacityLogits.begin());
        for (auto& color : scene.sh0) {
            color = (color - .5f) / shDc;
            require(std::isfinite(color) && std::abs(color) <= StaticScene::coordinateLimit,
                    "Nonfinite/out-of-range Gaussian parameter");
        }
        if (index == 0) {
            finishDecodedScene(scene);
            std::scoped_lock lock(framingMutex_);
            cachedFraming_ = std::pair{scene.center, scene.radius};
            return scene;
        }
        // Subsequent playback frames skip redundant validation/scale-range scans of static scales/opacities
        // and O(N) nth_element robust framing, computing exact CenterBounds in one linear pass.
        CenterBounds exact{{scene.positions[0], scene.positions[1], scene.positions[2]},
                           {scene.positions[0], scene.positions[1], scene.positions[2]}};
        for (std::size_t i = 0; i < count_; ++i) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const auto coord = scene.positions[i * 3 + axis];
                require(std::isfinite(coord) && std::abs(coord) <= StaticScene::coordinateLimit,
                        "Nonfinite/out-of-range Gaussian parameter");
                exact.minimum[axis] = std::min(exact.minimum[axis], coord);
                exact.maximum[axis] = std::max(exact.maximum[axis], coord);
            }
            normalizeRotation(scene, i);
        }
        scene.centerBounds = exact;
        scene.logScaleRange = logScaleRange_;
        std::optional<std::pair<std::array<float, 3>, float>> framing;
        {
            std::scoped_lock lock(framingMutex_);
            framing = cachedFraming_;
        }
        if (framing) {
            scene.center = framing->first;
            scene.radius = framing->second;
        } else {
            std::array<float, 3> halfExtent{};
            for (std::size_t axis = 0; axis < 3; ++axis) {
                scene.center[axis] = (exact.minimum[axis] + exact.maximum[axis]) * .5f;
                halfExtent[axis] = (exact.maximum[axis] - exact.minimum[axis]) * .5f;
            }
            scene.radius = std::max(.01f, std::hypot(halfExtent[0], halfExtent[1], halfExtent[2]));
        }
        const auto bytes = count_ * baseFloatCount * sizeof(float);
        scene.memory.shrinkTo(bytes);
        return scene;
    }

private:
    void validateShapes(const NpyArray& scales, const NpyArray& opacities, const DecodeContext& context) {
        const auto shape = positions_.shape();
        require(shape.size() == 3 && shape[2] == 3 && shape[0] <= maximumFrames,
                "Invalid Dynamic Gaussian positions or frame count");
        frames_ = shape[0];
        count_ = shape[1];
        require(shapeIs(colors_, {frames_, count_, 3}) && shapeIs(rotations_, {frames_, count_, 4}) &&
                    shapeIs(scales, {count_, 3}) &&
                    (shapeIs(opacities, {count_}) || shapeIs(opacities, {count_, 1})),
                "Dynamic Gaussian array shapes disagree");
        const auto parameterBytes = checkedProduct(count_, 4 * sizeof(float));
        context.checkWorking(checkedSum(context.sceneBytes(count_, 0), parameterBytes));
    }

    std::string asset_;
    std::size_t fileSize_;
    NpyArray positions_;
    NpyArray colors_;
    NpyArray rotations_;
    MemoryBudget::Reservation parameters_;
    std::vector<float> scales_;
    std::vector<float> opacities_;
    std::array<float, 2> logScaleRange_{0.f, 0.f};
    mutable std::mutex framingMutex_;
    mutable std::optional<std::pair<std::array<float, 3>, float>> cachedFraming_;
    std::size_t frames_ = 0;
    std::size_t count_ = 0;
};
}

bool isDynamicGaussianArchive(const ZipDirectory& directory) {
    return directory.find(positionName) && directory.find(rotationName) &&
           (directory.find(colorName) || directory.find(scaleName) || directory.find(opacityName));
}

FrameSequence readDynamicGaussianArchive(IAssetStream& input,
                                         const ZipDirectory& directory,
                                         std::string_view asset,
                                         DecodeContext& context) {
    auto source = std::make_shared<DynamicGaussianSource>(input, directory, asset, context);
    FrameSequence sequence{};
    const auto count = source->frameCount();
    sequence.memory =
        context.resident.reserve(persistentMetadataBytes + asset.size() + count * sizeof(SequenceFrame));
    sequence.endTimeSeconds = double(count) / framesPerSecond;
    sequence.trackedGaussians = source->pointCount();
    sequence.source = std::move(source);
    sequence.frames.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        sequence.frames.push_back({double(index) / framesPerSecond, {}});
    }
    return sequence;
}

CameraState dynamicGaussianOpeningCamera() {
    // The author starts inside the capture rig with a calibrated OpenCV camera.
    constexpr auto width = 640u;
    constexpr auto height = 360u;
    constexpr auto focal = .82f * width;
    CameraState camera;
    camera.target = {0, -1.3f, 0};
    camera.distance = 2.4f;
    camera.yawDegrees = 180;
    camera.pitchDegrees = 0;
    camera.verticalFieldOfViewDegrees =
        2 * std::atan(float(height) / (2 * focal)) * 180 / std::numbers::pi_v<float>;
    camera.intrinsics = CameraIntrinsics{focal, focal, .5f * width, .5f * height, width, height};
    camera.farClip = 100;
    return camera;
}
}
