#include "native_scene_upload.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace orbelio {
namespace {
constexpr auto coefficientBytes = 3 * sizeof(float);

const std::array<float, 3>* overrideFor(const GaussianShOverrides* harmonics, unsigned index) {
    if (!harmonics) {
        return nullptr;
    }
    const auto it = std::ranges::lower_bound(*harmonics, index, {}, &GaussianShCoefficient::index);
    return it != harmonics->end() && it->index == index ? &it->value : nullptr;
}

GaussianTransform applyPreviewToBase(GaussianTransform base, const GaussianDragPreview& preview) {
    if (preview.delta != GaussianTransform{}) {
        base = composeGaussianTransform(std::move(base), preview.delta);
    }
    if (preview.opacityOverride) {
        base.opacity = *preview.opacityOverride;
    }
    return base;
}

constexpr std::size_t positionBytes = 4 * sizeof(float);
constexpr std::size_t orientationBytes = 8 * sizeof(float);
constexpr auto previewSelectionSeconds = .25;
constexpr std::size_t previewSamplesPerPage = 256;
constexpr std::size_t maximumSequenceStagingBytes = 32uz * 1024 * 1024;
constexpr VkBufferUsageFlags physicalBufferUsage =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
constexpr VkBufferUsageFlags modelBufferUsage = physicalBufferUsage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

std::size_t harmonicBytes(const StaticScene& scene, const GaussianTemporalView& temporal) {
    const auto coefficients = (scene.shRestCoefficients() + 1) * 3;
    return (coefficients * (temporal.degree + 1) + std::size_t(temporal.active())) * sizeof(float);
}

double previewSelectionTime(double time) {
    return std::floor(time / previewSelectionSeconds) * previewSelectionSeconds;
}

double temporalPageScore(const GaussianTemporalView& temporal,
                         std::size_t sourceCount,
                         std::size_t requestedCount,
                         std::size_t first) {
    const auto count = std::min(NativeSceneUpload::pageGaussians, requestedCount - first);
    const auto samples = std::min(count, previewSamplesPerPage);
    const auto time = previewSelectionTime(temporal.time);
    double score = 0;
    for (std::size_t sample = 0; sample < samples; ++sample) {
        const auto index = first + sample * count / samples;
        const auto source = sampledGaussian(index, sourceCount, requestedCount);
        const auto variance = temporal.variances[source];
        if (!(variance > 0) || !std::isfinite(variance)) {
            continue;
        }
        const auto delta = time - temporal.times[source];
        score += std::exp(-.5 * delta * delta / variance);
    }
    return score * double(count) / double(samples);
}

std::vector<std::size_t> previewSources(const StaticScene& scene,
                                        const GaussianTemporalView& temporal,
                                        std::size_t requested,
                                        std::size_t budget) {
    const auto bytes = 2 * positionBytes + orientationBytes + harmonicBytes(scene, temporal);
    if (!budget || requested <= budget / bytes) {
        return {};
    }
    constexpr auto pageSize = NativeSceneUpload::pageGaussians;
    const auto limit = budget / (pageSize * bytes);
    if (!limit) {
        throw VulkanError(VK_ERROR_OUT_OF_DEVICE_MEMORY, "FDU preview budget cannot hold one Gaussian page");
    }
    std::vector<std::pair<double, std::size_t>> ranked;
    ranked.reserve((requested + pageSize - 1) / pageSize);
    for (std::size_t first = 0; first < requested; first += pageSize) {
        ranked.emplace_back(-temporalPageScore(temporal, scene.count(), requested, first), first / pageSize);
    }
    std::partial_sort(ranked.begin(), ranked.begin() + limit, ranked.end());
    std::vector<std::size_t> selected;
    selected.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        selected.push_back(ranked[i].second);
    }
    std::ranges::sort(selected);
    return selected;
}

void validateScene(const StaticScene& scene) {
    const auto count = scene.count();
    if (scene.shDegree > 3 || count > std::numeric_limits<std::uint32_t>::max() ||
        scene.positions.size() != count * 3 || scene.rotations.size() != count * 4 ||
        scene.logScales.size() != count * 3 || scene.sh0.size() != count * 3 ||
        scene.shRest.size() != count * scene.shRestCoefficients() * 3) {
        throw std::invalid_argument("Invalid Gaussian scene layout");
    }
}

}

NativeSceneUpload::NativeSceneUpload(VmaAllocator allocator, NativeBufferCounts& counts)
    : allocator_(allocator), counts_(counts) {}

NativeSceneUpload::~NativeSceneUpload() {
    trimPages(0);
    destroyBuffer(allocator_, staging_);
    destroyBuffer(allocator_, editStaging_);
}

std::array<std::size_t, 3> NativeSceneUpload::strides() const {
    return {positionStride(), orientationBytes, harmonicStride()};
}

std::size_t NativeSceneUpload::bytesPerGaussian() const {
    return positionStride() + orientationBytes + harmonicStride();
}

std::size_t NativeSceneUpload::positionStride() const { return positionBytes * (temporal_.active() ? 2 : 1); }

std::size_t NativeSceneUpload::harmonicStride() const { return harmonicBytes(*scene_, temporal_); }

NativeSceneUpload::Change NativeSceneUpload::select(const FrameState& frame,
                                                    const GaussianTemporalView& nextTemporal) {
    if (!frame.scene) {
        throw std::invalid_argument("Missing Gaussian scene");
    }
    if (scene_ != frame.scene) {
        validateScene(*frame.scene);
    }
    const auto& settings = frame.renderSettings;
    transforms_ = frame.transforms;
    dragPreview_ = frame.dragPreview;
    const bool plyPreview = frame.scene->sourceGaussians != 0;
    const auto nextBudget = nextTemporal.active() || plyPreview ? settings.gpuPreviewBytes : 0;
    const auto stride = positionBytes * (nextTemporal.active() ? 2 : 1) + orientationBytes +
                        harmonicBytes(*frame.scene, nextTemporal);
    auto nextCount = settings.budgetedCount(frame.scene->count());
    const bool useSourcePages = nextTemporal.pageSource && nextCount == frame.scene->count();
    if (nextBudget && (nextTemporal.pageSource || plyPreview) && nextCount > nextBudget / stride) {
        const auto capacity = nextBudget / stride;
        nextCount = useSourcePages ? capacity / pageGaussians * pageGaussians : capacity;
        if (!nextCount) {
            throw VulkanError(VK_ERROR_OUT_OF_DEVICE_MEMORY, "GPU preview budget cannot hold a model page");
        }
    }
    const bool changed = scene_ != frame.scene || requestedCount_ != nextCount ||
                         previewBudget_ != nextBudget || temporal_.active() != nextTemporal.active() ||
                         temporal_.degree != nextTemporal.degree || temporal_.period != nextTemporal.period ||
                         temporal_.times.data() != nextTemporal.times.data() ||
                         temporal_.variances.data() != nextTemporal.variances.data() ||
                         temporal_.velocities.data() != nextTemporal.velocities.data() ||
                         temporal_.harmonics.data() != nextTemporal.harmonics.data();
    const bool timeChanged = temporal_.time != nextTemporal.time;
    const bool previewIntervalChanged =
        previewSelectionTime(temporal_.time) != previewSelectionTime(nextTemporal.time);
    if (changed) {
        std::vector<std::size_t> sources;
        if (useSourcePages) {
            const auto pageCount = (nextCount + pageGaussians - 1) / pageGaussians;
            sources.assign(nextTemporal.sourcePages.begin(), nextTemporal.sourcePages.begin() + pageCount);
        } else if (nextTemporal.active() && !nextTemporal.pageSource) {
            sources = previewSources(*frame.scene, nextTemporal, nextCount, nextBudget);
        }
        const bool samePageSource = useSourcePages && temporal_.pageSource == nextTemporal.pageSource;
        if (!samePageSource && (!previewSources_.empty() || !sources.empty())) {
            trimPages(0);
            previewSources_.clear();
            destroyBuffer(allocator_, staging_);
        }
        if (plyPreview && nextBudget &&
            (!previewBudget_ || nextBudget < previewBudget_ ||
             (scene_ && scene_->shDegree != frame.scene->shDegree))) {
            trimPages(0);
            destroyBuffer(allocator_, staging_);
        }
        scene_ = frame.scene;
        requestedCount_ = nextCount;
        previewBudget_ = nextBudget;
        temporal_ = nextTemporal;
        updatePreview(std::move(sources));
        updateCrop(frame.crop);
        uploadedDragPreview_.reset();
        clearPreviewCache();
        uploadedCount_ = 0;
        ++uploads_;
        return Change::Upload;
    }
    temporal_ = nextTemporal;
    if (limitedPreview() && !temporal_.pageSource && previewIntervalChanged) {
        auto sources = previewSources(*scene_, temporal_, requestedCount_, previewBudget_);
        if (sources != previewSources_) {
            updatePreview(std::move(sources));
            updateCrop(frame.crop);
            uploadedDragPreview_.reset();
            clearPreviewCache();
            ++uploads_;
            return Change::Upload;
        }
    }
    if (crop_ != frame.crop) {
        updateCrop(frame.crop);
        return Change::Edit;
    }
    if (transforms_ != uploadedTransforms_ || dragPreview_ != uploadedDragPreview_) {
        return Change::Edit;
    }
    return timeChanged ? Change::Time : Change::None;
}

void NativeSceneUpload::updateCrop(std::shared_ptr<const GaussianCrop> crop) {
    crop_ = std::move(crop);
    cropMask_.reset();
    if (!crop_) {
        return;
    }
    auto mask = std::make_shared<std::vector<std::uint32_t>>((targetCount_ + 31) / 32);
    std::size_t lower = 0;
    for (const auto id : *crop_) {
        auto upper = targetCount_;
        while (lower < upper) {
            const auto middle = lower + (upper - lower) / 2;
            if (sourceIndex(decodedIndex(middle)) < id) {
                lower = middle + 1;
            } else {
                upper = middle;
            }
        }
        if (lower == targetCount_) {
            break;
        }
        if (sourceIndex(decodedIndex(lower)) == id) {
            (*mask)[lower / 32] |= std::uint32_t(1) << (lower % 32);
        }
    }
    cropMask_ = std::move(mask);
}

void NativeSceneUpload::updatePreview(std::vector<std::size_t> sources) {
    if (sources.empty()) {
        targetCount_ = requestedCount_;
        return;
    }
    std::vector<Page> next(sources.size());
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const auto old = std::lower_bound(previewSources_.begin(), previewSources_.end(), sources[i]);
        if (old != previewSources_.end() && *old == sources[i]) {
            std::swap(next[i], pages_[std::size_t(old - previewSources_.begin())]);
        }
    }
    auto spare = pages_.begin();
    for (auto& slot : next) {
        if (slot.ready) {
            continue;
        }
        spare = std::find_if(spare, pages_.end(), [](const Page& page) { return page.buffers[0].handle; });
        if (spare == pages_.end()) {
            break;
        }
        evictions_ += spare->ready;
        spare->ready = false;
        std::swap(slot, *spare++);
    }
    trimPages(0);
    pages_ = std::move(next);
    if (temporal_.pageSource) {
        targetCount_ = requestedCount_;
    } else {
        const auto last = std::min(pageGaussians, requestedCount_ - sources.back() * pageGaussians);
        targetCount_ = (sources.size() - 1) * pageGaussians + last;
    }
    previewSources_ = std::move(sources);
    uploadedCount_ = 0;
}

const GaussianTransform* NativeSceneUpload::transformFor(std::size_t source) const {
    if (!transforms_) {
        return nullptr;
    }
    const auto it = transforms_->find(sourceIndex(source));
    return it == transforms_->end() ? nullptr : &it->second;
}

std::optional<GaussianTransform> NativeSceneUpload::effectiveTransformFor(std::size_t source) const {
    const auto* base = transformFor(source);
    const bool inPreview = dragPreview_ && dragPreview_->indices &&
                           std::ranges::binary_search(*dragPreview_->indices, sourceIndex(source));
    if (!base && !inPreview) {
        return std::nullopt;
    }
    if (!inPreview) {
        return *base;
    }
    return applyPreviewToBase(base ? *base : GaussianTransform{}, *dragPreview_);
}

std::optional<std::array<float, 3>> NativeSceneUpload::effectiveDcOverrideFor(
    std::size_t source,
    const GaussianTransform* edit) const {
    if (dragPreview_ && dragPreview_->indices && dragPreview_->baseColorDcOverride &&
        std::ranges::binary_search(*dragPreview_->indices, sourceIndex(source))) {
        return *dragPreview_->baseColorDcOverride;
    }
    if (edit) {
        if (const auto* channel = overrideFor(edit->harmonics.get(), 0)) {
            return *channel;
        }
    }
    return std::nullopt;
}

void NativeSceneUpload::clearPreviewCache() {
    previewSlots_.clear();
    previewBaseTransforms_.clear();
    previewEditIndices_.clear();
    cachedPreviewIndices_.reset();
    cachedPreviewBase_.reset();
    cachedPreviewBound_ = 0;
    activePreviewHotPath_ = false;
}

void NativeSceneUpload::ensurePreviewCache(std::size_t bound) {
    if (!dragPreview_ || !dragPreview_->indices) {
        clearPreviewCache();
        return;
    }
    if (cachedPreviewIndices_ == dragPreview_->indices && cachedPreviewBase_ == transforms_ &&
        cachedPreviewBound_ == bound) {
        return;
    }
    previewSlots_.clear();
    previewBaseTransforms_.clear();
    const auto& ids = *dragPreview_->indices;
    previewSlots_.reserve(ids.size());
    previewBaseTransforms_.reserve(ids.size());
    std::size_t lower = 0;
    auto transformIt = transforms_ ? transforms_->begin() : GaussianTransforms::const_iterator{};
    const auto transformEnd = transforms_ ? transforms_->end() : GaussianTransforms::const_iterator{};
    for (const auto id : ids) {
        auto upper = bound;
        while (lower < upper) {
            const auto middle = lower + (upper - lower) / 2;
            if (sourceIndex(decodedIndex(middle)) < id) {
                lower = middle + 1;
            } else {
                upper = middle;
            }
        }
        if (lower == bound) {
            break;
        }
        if (sourceIndex(decodedIndex(lower)) == id &&
            (!limitedPreview() || pages_[lower / pageGaussians].ready)) {
            while (transformIt != transformEnd && transformIt->first < id) {
                ++transformIt;
            }
            previewSlots_.push_back(lower);
            previewBaseTransforms_.push_back(transformIt != transformEnd && transformIt->first == id
                                                 ? transformIt->second
                                                 : GaussianTransform{});
        }
    }
    cachedPreviewIndices_ = dragPreview_->indices;
    cachedPreviewBase_ = transforms_;
    cachedPreviewBound_ = bound;
}

void NativeSceneUpload::packPosition(std::byte* output,
                                     std::size_t source,
                                     const GaussianTransform* edit) const {
    std::array<float, 4> position{scene_->positions[source * 3],
                                  scene_->positions[source * 3 + 1],
                                  scene_->positions[source * 3 + 2],
                                  scene_->opacityLogits[source]};
    if (edit) {
        const auto moved = edit->point({position[0], position[1], position[2]});
        std::ranges::copy(moved, position.begin());
        position[3] = edit->opacityLogit(position[3]);
    }
    std::memcpy(output, position.data(), positionBytes);
    if (temporal_.active()) {
        std::array<float, 4> motion{temporal_.velocities[source * 3],
                                    temporal_.velocities[source * 3 + 1],
                                    temporal_.velocities[source * 3 + 2],
                                    temporal_.times[source]};
        if (edit) {
            const auto velocity = edit->vector({motion[0], motion[1], motion[2]});
            std::ranges::copy(velocity, motion.begin());
        }
        std::memcpy(output + positionBytes, motion.data(), positionBytes);
    }
}

void NativeSceneUpload::packOrientation(std::byte* output,
                                        std::size_t source,
                                        const GaussianTransform* edit) const {
    std::memcpy(output, scene_->rotations.data() + source * 4, 4 * sizeof(float));
    std::array<float, 4> scale{scene_->logScales[source * 3],
                               scene_->logScales[source * 3 + 1],
                               scene_->logScales[source * 3 + 2],
                               temporal_.active() ? temporal_.variances[source] : 0};
    if (edit) {
        GaussianQuaternion rotation;
        std::memcpy(rotation.data(), output, 4 * sizeof(float));
        rotation = multiplyGaussianRotations(edit->rotation, rotation);
        std::memcpy(output, rotation.data(), 4 * sizeof(float));
        for (std::size_t axis = 0; axis < 3; ++axis) {
            scale[axis] += edit->logScale;
        }
    }
    std::memcpy(output + 4 * sizeof(float), scale.data(), 4 * sizeof(float));
}

void NativeSceneUpload::packHarmonics(std::byte* output,
                                      std::size_t source,
                                      const GaussianTransform* edit,
                                      const std::array<float, 3>* dcOverride) const {
    const auto baseBytes = (scene_->shRestCoefficients() + 1) * 3 * sizeof(float);
    std::memcpy(output, scene_->sh0.data() + source * 3, 3 * sizeof(float));
    if (scene_->shRestCoefficients()) {
        std::memcpy(output + 3 * sizeof(float),
                    scene_->shRest.data() + source * scene_->shRestCoefficients() * 3,
                    baseBytes - 3 * sizeof(float));
    }
    if (edit && edit->harmonics) {
        for (const auto& [index, value] : *edit->harmonics) {
            if (index <= scene_->shRestCoefficients()) {
                std::memcpy(output + index * coefficientBytes, value.data(), coefficientBytes);
            }
        }
    }
    if (dcOverride) {
        std::memcpy(output, dcOverride->data(), coefficientBytes);
    }
    if (temporal_.active()) {
        const auto temporalBytes = baseBytes * temporal_.degree;
        if (temporalBytes) {
            std::memcpy(output + baseBytes,
                        temporal_.harmonics.data() + source * temporalBytes / sizeof(float),
                        temporalBytes);
        }
        const auto phase =
            float(std::remainder(double(temporal_.times[source]), temporal_.period) / temporal_.period);
        std::memcpy(output + baseBytes + temporalBytes, &phase, sizeof(phase));
    }
}

std::size_t NativeSceneUpload::decodedIndex(std::size_t slot) const {
    const auto index = limitedPreview() && !temporal_.pageSource
                           ? previewSources_[slot / pageGaussians] * pageGaussians + slot % pageGaussians
                           : slot;
    return limitedPreview() && temporal_.pageSource
               ? index
               : sampledGaussian(index, scene_->count(), requestedCount_);
}

std::size_t NativeSceneUpload::sourceIndex(std::size_t decoded) const {
    if (temporal_.pageSource) {
        return temporal_.sourcePages[decoded / pageGaussians] * pageGaussians + decoded % pageGaussians;
    }
    return sampledGaussian(decoded, scene_->sourceCount(), scene_->count());
}

void NativeSceneUpload::packUpload(std::size_t first, std::size_t end) {
    const auto points = end - first;
    auto* bytes = static_cast<std::byte*>(staging_.mapped);
    const bool hasPreview = dragPreview_ && dragPreview_->indices;
    for (std::size_t i = 0; i < points; ++i) {
        const auto source = decodedIndex(first + i);
        if (!hasPreview) {
            const auto* edit = transformFor(source);
            packPosition(bytes + i * positionStride(), source, edit);
            packOrientation(bytes + points * positionStride() + i * orientationBytes, source, edit);
            packHarmonics(
                bytes + points * (positionStride() + orientationBytes) + i * harmonicStride(), source, edit);
        } else {
            const auto edit = effectiveTransformFor(source);
            const auto* editPtr = edit ? &*edit : nullptr;
            const auto dcOverride = effectiveDcOverrideFor(source, editPtr);
            packPosition(bytes + i * positionStride(), source, editPtr);
            packOrientation(bytes + points * positionStride() + i * orientationBytes, source, editPtr);
            packHarmonics(bytes + points * (positionStride() + orientationBytes) + i * harmonicStride(),
                          source,
                          editPtr,
                          dcOverride ? &*dcOverride : nullptr);
        }
    }
}

std::size_t NativeSceneUpload::uploadEnd(const FrameState& frame) const {
    if (limitedPreview()) {
        return previewUploadEnd();
    }
    const auto batch = frame.renderSettings.uploadGaussiansPerFrame;
    return batch ? std::min(targetCount_, uploadedCount_ + batch) : targetCount_;
}

bool NativeSceneUpload::canUploadSequenceFrame(const FrameState& frame) const {
    return frame.sequenceIsTracked && !frame.renderSettings.sequencePreview && !limitedPreview() &&
           frame.renderSettings.uploadGaussiansPerFrame == RenderSettings::defaultUploadGaussiansPerFrame &&
           targetCount_ - uploadedCount_ > frame.renderSettings.uploadGaussiansPerFrame &&
           requiredStagingBytes(targetCount_) <= maximumSequenceStagingBytes;
}

void NativeSceneUpload::releaseStaging() { destroyBuffer(allocator_, staging_); }

std::size_t NativeSceneUpload::nextMissingPage(std::size_t begin, std::size_t end) const {
    for (auto offset = begin; offset < end; offset += pageGaussians) {
        if (!pages_[offset / pageGaussians].ready) {
            return offset;
        }
    }
    return end;
}

std::size_t NativeSceneUpload::previewUploadEnd() const {
    const auto first = nextMissingPage(uploadedCount_, targetCount_);
    // One page of staging is enough to advance through all already resident pages.
    return nextMissingPage(std::min(first + pageGaussians, targetCount_), targetCount_);
}

std::pair<std::size_t, std::size_t> NativeSceneUpload::uploadRange(std::size_t end) const {
    if (limitedPreview()) {
        const auto first = nextMissingPage(uploadedCount_, end);
        return {first, std::min(first + pageGaussians, end)};
    }
    return {uploadedCount_, end};
}

void NativeSceneUpload::reserveUpload(std::size_t end) {
    prepareEdits(end);
    const auto [first, last] = uploadRange(end);
    const auto points = last - first;
    if (!points) {
        return;
    }
    const auto bytes = points * bytesPerGaussian();
    reserveBuffer(
        allocator_, staging_, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, NativeHostAccess::Upload, counts_);
}

std::size_t NativeSceneUpload::requiredStagingBytes(std::size_t end) const {
    const auto [first, last] = uploadRange(end);
    return (last - first) * bytesPerGaussian();
}

void NativeSceneUpload::recordUpload(VkCommandBuffer command, std::size_t end) {
    recordEdits(command);
    const auto [first, last] = uploadRange(end);
    if (first == last) {
        return;
    }
    const auto bytes = (last - first) * bytesPerGaussian();
    packUpload(first, last);
    vkCheck(vmaFlushAllocation(allocator_, staging_.allocation, 0, bytes),
            "vmaFlushAllocation native upload");
    for (auto offset = first; offset < last;) {
        copyPage(command, offset, first, last);
        offset += pageGaussians - offset % pageGaussians;
    }
}

void NativeSceneUpload::prepareEdits(std::size_t end) {
    editSlots_.clear();
    shEdits_.clear();
    previewEditIndices_.clear();
    activePreviewHotPath_ = false;
    if (uploadedTransforms_ == transforms_ && uploadedDragPreview_ == dragPreview_) {
        return;
    }
    const auto [first, last] = uploadRange(end);
    const auto bound = limitedPreview() ? targetCount_ : uploadedCount_;
    const auto reserveEditStaging = [&] {
        const auto bytes =
            editSlots_.size() * (positionStride() + orientationBytes) + shEdits_.size() * coefficientBytes;
        if (bytes) {
            reserveBuffer(allocator_,
                          editStaging_,
                          bytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          NativeHostAccess::Upload,
                          counts_);
        }
    };
    const auto sameIndices =
        uploadedDragPreview_ && dragPreview_ && uploadedDragPreview_->indices == dragPreview_->indices;
    // Fast hot path: live drag/slider preview on unchanged committed transforms.
    if (uploadedTransforms_ == transforms_ && dragPreview_ && dragPreview_->indices &&
        (!uploadedDragPreview_ || sameIndices)) {
        ensurePreviewCache(bound);
        const bool geomChanged = !uploadedDragPreview_ ||
                                 uploadedDragPreview_->delta != dragPreview_->delta ||
                                 uploadedDragPreview_->opacityOverride != dragPreview_->opacityOverride;
        const bool dcChanged = !uploadedDragPreview_ ? dragPreview_->baseColorDcOverride.has_value()
                                                     : uploadedDragPreview_->baseColorDcOverride !=
                                                           dragPreview_->baseColorDcOverride;
        if (geomChanged) {
            editSlots_.reserve(previewSlots_.size());
            previewEditIndices_.reserve(previewSlots_.size());
            for (std::size_t i = 0; i < previewSlots_.size(); ++i) {
                const auto slot = previewSlots_[i];
                if (slot < first || slot >= last) {
                    editSlots_.push_back(slot);
                    previewEditIndices_.push_back(i);
                }
            }
        }
        if (dcChanged) {
            shEdits_.reserve(previewSlots_.size());
            for (const auto slot : previewSlots_) {
                if (slot < first || slot >= last) {
                    shEdits_.push_back({slot, 0});
                }
            }
        }
        activePreviewHotPath_ = true;
        reserveEditStaging();
        return;
    }
    // Fast cancel path: drag/slider preview cleared with unchanged committed transforms.
    if (uploadedTransforms_ == transforms_ && !dragPreview_ && uploadedDragPreview_ &&
        uploadedDragPreview_->indices && cachedPreviewIndices_ == uploadedDragPreview_->indices &&
        cachedPreviewBase_ == transforms_ && cachedPreviewBound_ == bound) {
        const bool hadGeom = uploadedDragPreview_->delta != GaussianTransform{} ||
                             uploadedDragPreview_->opacityOverride.has_value();
        const bool hadDc = uploadedDragPreview_->baseColorDcOverride.has_value();
        if (hadGeom) {
            editSlots_.reserve(previewSlots_.size());
            for (const auto slot : previewSlots_) {
                if (slot < first || slot >= last) {
                    editSlots_.push_back(slot);
                }
            }
        }
        if (hadDc) {
            shEdits_.reserve(previewSlots_.size());
            for (const auto slot : previewSlots_) {
                if (slot < first || slot >= last) {
                    shEdits_.push_back({slot, 0});
                }
            }
        }
        reserveEditStaging();
        return;
    }

    static const GaussianTransforms empty;
    static const GaussianTransform unedited;
    const auto& before = uploadedTransforms_ ? *uploadedTransforms_ : empty;
    const auto& after = transforms_ ? *transforms_ : empty;
    auto old = before.begin();
    auto next = after.begin();
    std::size_t lower = 0;
    while (old != before.end() || next != after.end()) {
        const auto id = next == after.end() || (old != before.end() && old->first < next->first)
                            ? old->first
                            : next->first;
        const bool hadEdit = old != before.end() && old->first == id;
        const bool hasEdit = next != after.end() && next->first == id;
        const auto& prior = hadEdit ? old->second : unedited;
        const auto& current = hasEdit ? next->second : unedited;
        if (hadEdit) {
            ++old;
        }
        if (hasEdit) {
            ++next;
        }
        if (prior == current) {
            continue;
        }
        auto upper = bound;
        while (lower < upper) {
            const auto middle = lower + (upper - lower) / 2;
            if (sourceIndex(decodedIndex(middle)) < id) {
                lower = middle + 1;
            } else {
                upper = middle;
            }
        }
        if (lower < bound && sourceIndex(decodedIndex(lower)) == id && (lower < first || lower >= last) &&
            (!limitedPreview() || pages_[lower / pageGaussians].ready)) {
            if (!prior.sameGeometry(current)) {
                editSlots_.push_back(lower);
            }
            if (prior.harmonics != current.harmonics) {
                for (unsigned index = 0; index <= scene_->shRestCoefficients(); ++index) {
                    const auto* a = overrideFor(prior.harmonics.get(), index);
                    const auto* b = overrideFor(current.harmonics.get(), index);
                    if ((a || b) && (!a || !b || *a != *b)) {
                        shEdits_.push_back({lower, index});
                    }
                }
            }
        }
    }
    const auto addPreviewSlots = [&](const std::optional<GaussianDragPreview>& preview) {
        if (!preview || !preview->indices) {
            return;
        }
        std::size_t searchLow = 0;
        for (const auto id : *preview->indices) {
            auto upper = bound;
            while (searchLow < upper) {
                const auto middle = searchLow + (upper - searchLow) / 2;
                if (sourceIndex(decodedIndex(middle)) < id) {
                    searchLow = middle + 1;
                } else {
                    upper = middle;
                }
            }
            if (searchLow == bound) {
                break;
            }
            if (sourceIndex(decodedIndex(searchLow)) == id && (searchLow < first || searchLow >= last) &&
                (!limitedPreview() || pages_[searchLow / pageGaussians].ready)) {
                editSlots_.push_back(searchLow);
                if (preview->baseColorDcOverride) {
                    shEdits_.push_back({searchLow, 0});
                }
            }
        }
    };
    if (uploadedDragPreview_ != dragPreview_) {
        addPreviewSlots(uploadedDragPreview_);
        addPreviewSlots(dragPreview_);
        std::ranges::sort(editSlots_);
        editSlots_.erase(std::ranges::unique(editSlots_).begin(), editSlots_.end());
        std::ranges::sort(shEdits_, [](const ShEdit& a, const ShEdit& b) {
            return std::tie(a.slot, a.coefficient) < std::tie(b.slot, b.coefficient);
        });
        shEdits_.erase(std::ranges::unique(shEdits_,
                                           [](const ShEdit& a, const ShEdit& b) {
                                               return a.slot == b.slot && a.coefficient == b.coefficient;
                                           })
                           .begin(),
                       shEdits_.end());
    }
    if (dragPreview_ && dragPreview_->indices) {
        ensurePreviewCache(bound);
    }
    reserveEditStaging();
}

void NativeSceneUpload::recordEdits(VkCommandBuffer command) {
    if (editSlots_.empty() && shEdits_.empty()) {
        return;
    }
    const auto positions = editSlots_.size() * positionStride();
    const auto harmonics = positions + editSlots_.size() * orientationBytes;
    auto* bytes = static_cast<std::byte*>(editStaging_.mapped);
    if (activePreviewHotPath_ && dragPreview_) {
        for (std::size_t i = 0; i < editSlots_.size(); ++i) {
            const auto source = decodedIndex(editSlots_[i]);
            const auto effective =
                applyPreviewToBase(previewBaseTransforms_[previewEditIndices_[i]], *dragPreview_);
            packPosition(bytes + i * positionStride(), source, &effective);
            packOrientation(bytes + positions + i * orientationBytes, source, &effective);
        }
    } else {
        const bool hasPreview = dragPreview_ && dragPreview_->indices;
        for (std::size_t i = 0; i < editSlots_.size(); ++i) {
            const auto source = decodedIndex(editSlots_[i]);
            if (!hasPreview) {
                const auto* edit = transformFor(source);
                packPosition(bytes + i * positionStride(), source, edit);
                packOrientation(bytes + positions + i * orientationBytes, source, edit);
            } else {
                const auto edit = effectiveTransformFor(source);
                const auto* editPtr = edit ? &*edit : nullptr;
                packPosition(bytes + i * positionStride(), source, editPtr);
                packOrientation(bytes + positions + i * orientationBytes, source, editPtr);
            }
        }
    }
    const auto rest = scene_->shRestCoefficients();
    for (std::size_t i = 0; i < shEdits_.size(); ++i) {
        const auto [slot, index] = shEdits_[i];
        const auto source = decodedIndex(slot);
        const auto* edit = transformFor(source);
        std::optional<std::array<float, 3>> dcOverride;
        if (index == 0) {
            dcOverride = effectiveDcOverrideFor(source, edit);
        }
        const auto* channel = index == 0 ? (dcOverride ? &*dcOverride : nullptr)
                                         : (edit ? overrideFor(edit->harmonics.get(), index) : nullptr);
        const auto* base =
            index ? scene_->shRest.data() + (source * rest + index - 1) * 3 : scene_->sh0.data() + source * 3;
        std::memcpy(
            bytes + harmonics + i * coefficientBytes, channel ? channel->data() : base, coefficientBytes);
    }
    vkCheck(vmaFlushAllocation(
                allocator_, editStaging_.allocation, 0, harmonics + shEdits_.size() * coefficientBytes),
            "vmaFlushAllocation Gaussian edits");
    std::vector<VkBufferCopy> copies;
    const std::array editStrides{positionStride(), orientationBytes};
    for (std::size_t component = 0; component < editStrides.size(); ++component) {
        const auto stride = editStrides[component];
        const auto base = component == 0 ? 0 : positions;
        for (std::size_t i = 0; i < editSlots_.size();) {
            const auto page = editSlots_[i] / pageGaussians;
            copies.clear();
            do {
                const auto slot = editSlots_[i];
                if (!copies.empty() &&
                    copies.back().dstOffset + copies.back().size == slot % pageGaussians * stride) {
                    copies.back().size += stride;
                } else {
                    copies.push_back({base + i * stride, slot % pageGaussians * stride, stride});
                }
                ++i;
            } while (i < editSlots_.size() && editSlots_[i] / pageGaussians == page);
            vkCmdCopyBuffer(command,
                            editStaging_.handle,
                            pages_[page].buffers[component].handle,
                            static_cast<std::uint32_t>(copies.size()),
                            copies.data());
        }
    }
    for (std::size_t i = 0; i < shEdits_.size();) {
        const auto page = shEdits_[i].slot / pageGaussians;
        copies.clear();
        do {
            const auto [slot, index] = shEdits_[i];
            const auto destination = slot % pageGaussians * harmonicStride() + index * coefficientBytes;
            if (!copies.empty() && copies.back().dstOffset + copies.back().size == destination) {
                copies.back().size += coefficientBytes;
            } else {
                copies.push_back({harmonics + i * coefficientBytes, destination, coefficientBytes});
            }
            ++i;
        } while (i < shEdits_.size() && shEdits_[i].slot / pageGaussians == page);
        vkCmdCopyBuffer(command,
                        editStaging_.handle,
                        pages_[page].buffers[2].handle,
                        static_cast<std::uint32_t>(copies.size()),
                        copies.data());
    }
}

void NativeSceneUpload::copyPage(VkCommandBuffer command,
                                 std::size_t first,
                                 std::size_t batch,
                                 std::size_t end) const {
    const auto& page = pages_[first / pageGaussians].buffers;
    const auto pageOffset = first % pageGaussians;
    const auto count = std::min(end - first, pageGaussians - pageOffset);
    const auto batchCount = end - batch;
    const auto components = strides();
    std::size_t offset = 0;
    for (std::size_t i = 0; i < page.size(); ++i) {
        const auto stride = components[i];
        const VkBufferCopy copy{offset + (first - batch) * stride, pageOffset * stride, count * stride};
        vkCmdCopyBuffer(command, staging_.handle, page[i].handle, 1, &copy);
        offset += batchCount * stride;
    }
}

void NativeSceneUpload::destroyPage(Page& page) {
    evictions_ += page.ready;
    for (auto& buffer : page.buffers) {
        destroyBuffer(allocator_, buffer);
    }
}

void NativeSceneUpload::trimPages(std::size_t count) {
    while (pages_.size() > count) {
        destroyPage(pages_.back());
        pages_.pop_back();
    }
}

void NativeSceneUpload::reserveModel(std::size_t end) {
    const auto pageCount = (end + pageGaussians - 1) / pageGaussians;
    if (!limitedPreview()) {
        trimPages(pageCount);
        pages_.resize(pageCount);
    }
    const auto components = strides();
    for (std::size_t i = uploadedCount_ / pageGaussians; i < pageCount; ++i) {
        const auto count = std::min(pageGaussians, targetCount_ - i * pageGaussians);
        auto& page = pages_[i].buffers;
        for (std::size_t j = 0; j < page.size(); ++j) {
            const auto bytes = count * components[j];
            reserveBuffer(allocator_, page[j], bytes, modelBufferUsage, NativeHostAccess::None, counts_);
        }
    }
}

void NativeSceneUpload::commitUpload(std::size_t end) {
    constexpr std::size_t retainedEditStagingLimit = 4 * 1024 * 1024;
    uploadedTransforms_ = transforms_;
    uploadedDragPreview_ = dragPreview_;
    if (!dragPreview_) {
        clearPreviewCache();
    }
    if (editStaging_.capacity > retainedEditStagingLimit) {
        destroyBuffer(allocator_, editStaging_);
    }
    if (limitedPreview()) {
        const auto first = nextMissingPage(uploadedCount_, end);
        if (first < end) {
            pages_[first / pageGaussians].ready = true;
        }
    } else if (temporal_.active() && uploadedCount_ != end && end == targetCount_) {
        destroyBuffer(allocator_, staging_);
    }
    uploadedCount_ = end;
}

std::array<VkDeviceAddress, 3> NativeSceneUpload::addresses(DeviceContext context, std::size_t first) const {
    const auto& page = pages_[first / pageGaussians].buffers;
    return {
        bufferAddress(context, page[0]), bufferAddress(context, page[1]), bufferAddress(context, page[2])};
}

std::size_t NativeSceneUpload::residentPages() const {
    return limitedPreview() ? std::ranges::count_if(pages_, &Page::ready)
                            : (uploadedCount_ + pageGaussians - 1) / pageGaussians;
}

std::size_t NativeSceneUpload::bytes() const {
    auto bytes = stagingBytes();
    for (const auto& page : pages_) {
        for (const auto& buffer : page.buffers) {
            bytes += buffer.capacity;
        }
    }
    return bytes;
}
}
