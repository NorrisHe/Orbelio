#pragma once

#include <orbelio/core/viewport_state.hpp>
#include <renderer.hpp>
#include <renderer_stats.hpp>
#include <QObject>
#include <QString>
#include <atomic>
#include <memory>
#include <mutex>

namespace orbelio {
class ViewportBridge final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool freeCamera READ freeCamera WRITE setFreeCamera NOTIFY cameraModeChanged)
public:
    class Publisher {
    public:
        explicit Publisher(ViewportBridge* target) : target_(target) {}

        void detach() {
            std::scoped_lock lock(mutex_);
            target_ = nullptr;
        }

        void publish(FrameReport report, std::string error = {});
        std::uint64_t nextSnapshotSerial();
        std::uint64_t nextRenderSerial();

    private:
        std::mutex mutex_;
        ViewportBridge* target_ = nullptr;
    };

    ViewportBridge(ViewportState& state, std::shared_ptr<const IVulkanRendererFactory> rendererFactory);
    ~ViewportBridge() override;
    FrameState frame(double time, std::uint32_t width, std::uint32_t height) const;

    std::uint64_t nextSnapshotSerial() { return ++snapshotSerial_; }

    std::uint64_t nextRenderSerial() { return ++renderSerial_; }

    std::uint64_t renderSerial() const { return renderSerial_.load(); }

    std::shared_ptr<const IVulkanRendererFactory> rendererFactory() const { return rendererFactory_; }

    std::shared_ptr<Publisher> publisher() const { return publisher_; }

    void publish(FrameReport report, std::string error = {});
    void requestFrame();
    void refreshCamera();

    bool freeCamera() const { return state_.camera().freeFlight; }

    void setFreeCamera(bool enabled);
    void restoreCamera(const CameraState& camera);

    Q_INVOKABLE void moveCamera(float right, float up, float forward, float seconds, bool fast) {
        auto camera = state_.camera();
        camera.moveLocal(right, up, forward, seconds, fast);
        state_.setCamera(camera);
        requestFrame();
    }

    Q_INVOKABLE void orbitCamera(float yawDegrees, float pitchDegrees) {
        state_.orbitCamera(yawDegrees, pitchDegrees);
        requestFrame();
    }

    Q_INVOKABLE void panCamera(float horizontalFraction, float verticalFraction) {
        state_.panCamera(horizontalFraction, verticalFraction);
        requestFrame();
    }

    Q_INVOKABLE void zoomCamera(float steps) {
        state_.zoomCamera(steps);
        requestFrame();
    }

    Q_INVOKABLE void fitCamera() {
        state_.fitCamera();
        requestFrame();
    }

    Q_INVOKABLE void resetCamera() {
        state_.resetCamera();
        refreshCamera();
    }

    Q_INVOKABLE bool focusBounds(double minX,
                                 double minY,
                                 double minZ,
                                 double maxX,
                                 double maxY,
                                 double maxZ);

Q_SIGNALS:
    void frameCompleted(const FrameReport& report, const QString& error);
    void frameRequested();
    void cameraModeChanged();

private:
    ViewportState& state_;
    std::atomic<std::uint64_t> snapshotSerial_ = 0;
    std::atomic<std::uint64_t> renderSerial_ = 0;
    std::shared_ptr<const IVulkanRendererFactory> rendererFactory_;
    std::shared_ptr<Publisher> publisher_;
};
}
