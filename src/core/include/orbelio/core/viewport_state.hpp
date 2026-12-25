#pragma once

#include "types.hpp"
#include <algorithm>
#include <utility>

namespace orbelio {
// One owner thread mutates state; adapters must freeze it while copying a frame snapshot.
class ViewportState {
public:
    struct ContentSnapshot {
        std::shared_ptr<const StaticScene> scene;
        std::optional<double> sequenceTime;
        std::shared_ptr<const Fdu4dScene> fdu4d;
        std::shared_ptr<const GaussianEditDocument> edits;
        bool sequenceIsTracked = false;
    };

    ContentSnapshot content() const { return {scene_, sequenceTime_, fdu4d_, edits_, sequenceIsTracked_}; }

    void setEditDocument(std::shared_ptr<const GaussianEditDocument> document) {
        edits_ = std::move(document);
    }

    void setPreviewTransforms(std::shared_ptr<const GaussianTransforms> preview) {
        previewTransforms_ = std::move(preview);
        previewVersion_ = sceneVersion_;
    }

    void setDragPreview(std::optional<GaussianDragPreview> preview) {
        dragPreview_ = std::move(preview);
        dragPreviewVersion_ = sceneVersion_;
    }

    std::optional<double> editScope() const { return fdu4d_ ? std::nullopt : sequenceTime_; }

    std::optional<double> selectionScope() const { return sequenceIsTracked_ ? std::nullopt : editScope(); }

    GaussianEditLayer edits(std::optional<double> scope) const {
        if (!edits_) {
            return {};
        }
        const auto it = edits_->find(scope);
        return it == edits_->end() ? GaussianEditLayer{} : it->second;
    }

    std::shared_ptr<const GaussianTransforms> transforms(std::optional<double> scope) const {
        return edits(scope).transforms;
    }

    void setTransforms(std::optional<double> scope, std::shared_ptr<const GaussianTransforms> value) {
        auto layer = edits(scope);
        layer.transforms = std::move(value);
        setEdits(scope, std::move(layer));
    }

    void setEdits(std::optional<double> scope, GaussianEditLayer layer) {
        auto updated = edits_ ? std::make_shared<GaussianEditDocument>(*edits_)
                              : std::make_shared<GaussianEditDocument>();
        if (layer.transforms && layer.transforms->empty()) {
            layer.transforms.reset();
        }
        if (layer.crop || layer.transforms) {
            updated->insert_or_assign(scope, std::move(layer));
        } else {
            updated->erase(scope);
        }
        edits_ = updated->empty() ? nullptr : std::move(updated);
    }

    void setScene(std::shared_ptr<const StaticScene> scene) {
        const bool sceneChanged = scene_ != scene || bool(fdu4d_);
        if (sceneChanged || sequenceTime_) {
            scene_ = std::move(scene);
            fdu4d_.reset();
            sequenceTime_.reset();
            sequenceIsTracked_ = false;
            edits_.reset();
            ++sceneVersion_;
            if (sceneChanged) {
                resetCamera();
            }
        }
    }

    void setSequenceFrame(std::shared_ptr<const StaticScene> scene, double timestamp, bool tracked = false) {
        if (scene_ != scene || fdu4d_ || sequenceTime_ != timestamp || sequenceIsTracked_ != tracked) {
            scene_ = std::move(scene);
            fdu4d_.reset();
            sequenceTime_ = timestamp;
            sequenceIsTracked_ = tracked;
            ++sceneVersion_;
        }
    }

    void setFdu4d(std::shared_ptr<const Fdu4dScene> scene) {
        const bool changed = scene_ || fdu4d_ != scene;
        scene_.reset();
        fdu4d_ = std::move(scene);
        edits_.reset();
        sequenceTime_ = fdu4d_ ? std::optional(fdu4d_->startTime) : std::nullopt;
        sequenceIsTracked_ = false;
        ++sceneVersion_;
        if (changed) {
            resetCamera();
        }
    }

    void setFduTime(double time) {
        if (!fdu4d_) {
            return;
        }
        time = fdu4d_->clampTime(time);
        if (sequenceTime_ != time) {
            sequenceTime_ = time;
            ++sceneVersion_;
        }
    }

    void restoreContent(const ContentSnapshot& previous, bool keepEdits = false) {
        scene_ = previous.scene;
        sequenceTime_ = previous.sequenceTime;
        sequenceIsTracked_ = previous.sequenceIsTracked;
        fdu4d_ = previous.fdu4d;
        if (!keepEdits) {
            edits_ = previous.edits;
        }
        ++sceneVersion_;
    }

    void setFduPages(std::shared_ptr<const Fdu4dScene> scene, double time) {
        if (scene == fdu4d_) {
            setFduTime(time);
            return;
        }
        fdu4d_ = std::move(scene);
        sequenceTime_ = fdu4d_ ? std::optional<double>(fdu4d_->clampTime(time)) : std::nullopt;
        ++sceneVersion_;
    }

    unsigned shDegree() const { return spatial() ? spatial()->shDegree : 0; }

    bool hasScene() const { return scene_ || fdu4d_; }

    std::uint64_t sceneVersion() const { return sceneVersion_; }

    std::size_t gaussianCount() const {
        return fdu4d_ ? fdu4d_->sourceCount() : scene_ ? scene_->sourceCount() : 0;
    }

    void orbitCamera(float yawDegrees, float pitchDegrees) { camera_.orbit(yawDegrees, pitchDegrees); }

    void panCamera(float horizontalFraction, float verticalFraction) {
        camera_.pan(horizontalFraction, verticalFraction);
    }

    void zoomCamera(float steps) { camera_.zoom(steps); }

    const CameraState& camera() const { return camera_; }

    void setCamera(const CameraState& camera) { camera_ = camera; }

    std::uint64_t nextCaptureRequest() {
        captureSerial_ = std::max(captureSerial_, captureRequestId_) + 1;
        captureRequestId_ = captureSerial_;
        return captureRequestId_;
    }

    CameraState fittedCamera() const {
        auto next = camera_;
        if (spatial()) {
            next.fit(spatial()->center, spatial()->radius);
        }
        return next;
    }

    CameraState resetCameraState() const {
        CameraState next;
        next.reset(spatial() ? spatial()->center : std::array<float, 3>{},
                   spatial() ? spatial()->radius : 1.f);
        return next;
    }

    void fitCamera() {
        if (spatial()) {
            camera_.fit(spatial()->center, spatial()->radius);
        }
    }

    void resetCamera() {
        camera_.reset(spatial() ? spatial()->center : std::array<float, 3>{},
                      spatial() ? spatial()->radius : 1.f);
    }

    void requestCapture(std::uint64_t requestId) { captureRequestId_ = requestId; }

    std::uint64_t captureRequestId() const { return captureRequestId_; }

    const RenderSettings& renderSettings() const { return renderSettings_; }

    void setRenderSettings(RenderSettings settings) { renderSettings_ = settings; }

    FrameState frame(double time, std::uint32_t width, std::uint32_t height) const {
        const auto layer = edits(editScope());
        return {.scene = scene_,
                .fdu4d = fdu4d_,
                .sceneVersion = sceneVersion_,
                .camera = camera_,
                .captureRequestId = captureRequestId_,
                .timestampSeconds = sequenceTime_.value_or(time),
                .width = std::max(1u, width),
                .height = std::max(1u, height),
                .renderSettings = renderSettings_,
                .transforms = previewTransforms_ && previewVersion_ == sceneVersion_ ? previewTransforms_
                                                                                     : layer.transforms,
                .crop = layer.crop,
                .dragPreview =
                    dragPreview_ && dragPreviewVersion_ == sceneVersion_ ? dragPreview_ : std::nullopt,
                .sequenceIsTracked = sequenceIsTracked_};
    }

private:
    const StaticScene* spatial() const { return fdu4d_ ? &fdu4d_->spatial : scene_.get(); }

    std::shared_ptr<const StaticScene> scene_;
    std::shared_ptr<const Fdu4dScene> fdu4d_;
    std::uint64_t sceneVersion_ = 0;
    CameraState camera_{};
    std::uint64_t captureRequestId_ = 0;
    std::uint64_t captureSerial_ = 0;
    std::optional<double> sequenceTime_;
    bool sequenceIsTracked_ = false;
    RenderSettings renderSettings_;
    std::shared_ptr<const GaussianEditDocument> edits_;
    std::shared_ptr<const GaussianTransforms> previewTransforms_;
    std::uint64_t previewVersion_ = 0;
    std::optional<GaussianDragPreview> dragPreview_;
    std::uint64_t dragPreviewVersion_ = 0;
};
}
