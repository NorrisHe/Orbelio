#pragma once
#include "gaussian_temporal_view.hpp"
#include "native_gpu_resources.hpp"
#include <orbelio/core/types.hpp>
#include <vector>

namespace orbelio {

class NativeSceneUpload {
public:
    enum class Change { None, Time, Upload, Edit };
    static constexpr std::size_t pageGaussians = 65'536;

    NativeSceneUpload(VmaAllocator allocator, NativeBufferCounts& counts);
    ~NativeSceneUpload();
    NativeSceneUpload(const NativeSceneUpload&) = delete;
    NativeSceneUpload& operator=(const NativeSceneUpload&) = delete;

    Change select(const FrameState& frame, const GaussianTemporalView& temporal);
    void reserveModel(std::size_t end);
    std::size_t uploadEnd(const FrameState& frame) const;
    bool canUploadSequenceFrame(const FrameState& frame) const;
    void releaseStaging();
    void reserveUpload(std::size_t end);
    void recordUpload(VkCommandBuffer command, std::size_t end);
    void commitUpload(std::size_t end);

    const StaticScene& scene() const { return *scene_; }

    const GaussianTemporalView& temporal() const { return temporal_; }

    std::size_t targetCount() const { return targetCount_; }

    std::size_t uploadedCount() const { return uploadedCount_; }

    std::uint64_t uploads() const { return uploads_; }

    bool limitedPreview() const { return !previewSources_.empty(); }

    const auto& cropMask() const { return cropMask_; }

    std::size_t residentPages() const;

    std::uint64_t evictions() const { return evictions_; }

    std::size_t stagingBytes() const { return staging_.capacity + editStaging_.capacity; }

    std::size_t requiredModelBytes() const { return uploadedCount_ * bytesPerGaussian(); }

    std::size_t requiredStagingBytes(std::size_t end) const;

    std::array<VkDeviceAddress, 3> addresses(DeviceContext context, std::size_t first) const;
    std::size_t bytes() const;

private:
    struct Page {
        std::array<NativeBuffer, 3> buffers{};
        bool ready = false;
    };

    std::array<std::size_t, 3> strides() const;
    std::size_t bytesPerGaussian() const;
    void updatePreview(std::vector<std::size_t> sources);
    void updateCrop(std::shared_ptr<const GaussianCrop> crop);
    std::size_t nextMissingPage(std::size_t begin, std::size_t end) const;
    std::pair<std::size_t, std::size_t> uploadRange(std::size_t end) const;
    std::size_t previewUploadEnd() const;
    std::size_t positionStride() const;
    std::size_t harmonicStride() const;
    std::size_t decodedIndex(std::size_t slot) const;
    std::size_t sourceIndex(std::size_t decoded) const;
    void prepareEdits(std::size_t end);
    void recordEdits(VkCommandBuffer command);
    void clearPreviewCache();
    void ensurePreviewCache(std::size_t bound);
    const GaussianTransform* transformFor(std::size_t source) const;
    std::optional<GaussianTransform> effectiveTransformFor(std::size_t source) const;
    std::optional<std::array<float, 3>> effectiveDcOverrideFor(std::size_t source,
                                                               const GaussianTransform* edit) const;
    void packPosition(std::byte* output, std::size_t source, const GaussianTransform* edit) const;
    void packOrientation(std::byte* output, std::size_t source, const GaussianTransform* edit) const;
    void packHarmonics(std::byte* output,
                       std::size_t source,
                       const GaussianTransform* edit,
                       const std::array<float, 3>* dcOverride = nullptr) const;
    void packUpload(std::size_t first, std::size_t end);
    void copyPage(VkCommandBuffer command, std::size_t first, std::size_t batch, std::size_t end) const;
    void destroyPage(Page& page);
    void trimPages(std::size_t count);

    VmaAllocator allocator_;
    NativeBufferCounts& counts_;
    std::vector<Page> pages_;
    std::vector<std::size_t> previewSources_;
    NativeBuffer staging_;
    NativeBuffer editStaging_;
    std::vector<std::size_t> editSlots_;

    struct ShEdit {
        std::size_t slot;
        unsigned coefficient;
    };

    std::vector<ShEdit> shEdits_;
    std::shared_ptr<const GaussianTransforms> transforms_;
    std::shared_ptr<const GaussianTransforms> uploadedTransforms_;
    std::optional<GaussianDragPreview> dragPreview_;
    std::optional<GaussianDragPreview> uploadedDragPreview_;
    std::vector<std::size_t> previewSlots_;
    std::vector<GaussianTransform> previewBaseTransforms_;
    std::vector<std::size_t> previewEditIndices_;
    std::shared_ptr<const std::vector<std::size_t>> cachedPreviewIndices_;
    std::shared_ptr<const GaussianTransforms> cachedPreviewBase_;
    std::size_t cachedPreviewBound_ = 0;
    bool activePreviewHotPath_ = false;
    std::shared_ptr<const GaussianCrop> crop_;
    std::shared_ptr<const std::vector<std::uint32_t>> cropMask_;
    std::shared_ptr<const StaticScene> scene_;
    GaussianTemporalView temporal_;
    std::size_t requestedCount_ = 0;
    std::size_t previewBudget_ = 0;
    std::size_t targetCount_ = 0;
    std::size_t uploadedCount_ = 0;
    std::uint64_t uploads_ = 0;
    std::uint64_t evictions_ = 0;
};
}
