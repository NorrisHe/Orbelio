#pragma once

#include <orbelio/core/viewport_state.hpp>
#include <renderer.hpp>
#include <renderer_stats.hpp>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector3D>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

namespace orbelio {
class ViewportBridge final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool freeCamera READ freeCamera WRITE setFreeCamera NOTIFY cameraModeChanged)
    Q_PROPERTY(bool orthographic READ orthographic WRITE setOrthographic NOTIFY cameraModeChanged)
    Q_PROPERTY(double fovDegrees READ fovDegrees WRITE setFovDegrees NOTIFY cameraModeChanged)
    Q_PROPERTY(double flySpeedMultiplier READ flySpeedMultiplier WRITE setFlySpeedMultiplier NOTIFY
                   flySpeedMultiplierChanged)
    Q_PROPERTY(bool cameraTransitioning READ cameraTransitioning NOTIFY cameraTransitioningChanged)
    Q_PROPERTY(QVector3D cameraRight READ cameraRight NOTIFY cameraBasisChanged)
    Q_PROPERTY(QVector3D cameraDown READ cameraDown NOTIFY cameraBasisChanged)
    Q_PROPERTY(QVector3D cameraForward READ cameraForward NOTIFY cameraBasisChanged)
public:
    enum StandardView { Front = 0, Back = 1, Left = 2, Right = 3, Top = 4, Bottom = 5 };
    Q_ENUM(StandardView)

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

    bool cameraTransitionsEnabled() const { return cameraTransitionsEnabled_; }

    void setCameraTransitionsEnabled(bool enabled);
    void setTransitionDurationMs(int durationMs);

    bool cameraTransitioning() const { return transition_.has_value(); }

    bool freeCamera() const { return state_.camera().freeFlight; }

    void setFreeCamera(bool enabled);

    bool orthographic() const { return state_.camera().projection == CameraProjection::Orthographic; }

    void setOrthographic(bool enabled);

    double fovDegrees() const { return state_.camera().verticalFieldOfViewDegrees; }

    void setFovDegrees(double degrees);

    double flySpeedMultiplier() const { return flySpeedMultiplier_; }

    void setFlySpeedMultiplier(double multiplier);

    QVector3D cameraRight() const { return cachedRight_; }

    QVector3D cameraDown() const { return cachedDown_; }

    QVector3D cameraForward() const { return cachedForward_; }

    void restoreCamera(const CameraState& camera, bool animated = false);

    Q_INVOKABLE void adjustFlySpeed(double wheelSteps);
    Q_INVOKABLE void resetFlySpeed();
    Q_INVOKABLE void setStandardView(int view, bool animated = true);
    Q_INVOKABLE bool focusPoint(double x, double y, double z, bool animated = true);

    Q_INVOKABLE void moveCamera(float right, float up, float forward, float seconds, bool fast);
    Q_INVOKABLE void orbitCamera(float yawDegrees, float pitchDegrees);
    Q_INVOKABLE void panCamera(float horizontalFraction, float verticalFraction);
    Q_INVOKABLE void zoomCamera(float steps);
    Q_INVOKABLE void fitCamera(bool animated = true);
    Q_INVOKABLE void resetCamera(bool animated = true);

    Q_INVOKABLE bool focusBounds(double minX,
                                 double minY,
                                 double minZ,
                                 double maxX,
                                 double maxY,
                                 double maxZ,
                                 bool animated = true);

Q_SIGNALS:
    void frameCompleted(const FrameReport& report, const QString& error);
    void frameRequested();
    void cameraModeChanged();
    void cameraBasisChanged();
    void flySpeedMultiplierChanged();
    void cameraTransitioningChanged();

private:
    struct CameraTransition {
        CameraState from;
        CameraState to;
        std::chrono::steady_clock::time_point started;
        int durationMs = 240;
    };

    void transitionToCamera(const CameraState& target, bool animated);
    void cancelTransition();
    void advanceTransition();
    void syncCameraBasis();

    ViewportState& state_;
    std::atomic<std::uint64_t> snapshotSerial_ = 0;
    std::atomic<std::uint64_t> renderSerial_ = 0;
    std::shared_ptr<const IVulkanRendererFactory> rendererFactory_;
    std::shared_ptr<Publisher> publisher_;
    bool cameraTransitionsEnabled_ = false;
    int transitionDurationMs_ = 240;
    std::optional<CameraTransition> transition_;
    QTimer transitionTimer_;
    float flySpeedMultiplier_ = 1.f;
    QVector3D cachedRight_{-1.f, 0.f, 0.f};
    QVector3D cachedDown_{0.f, 1.f, 0.f};
    QVector3D cachedForward_{0.f, 0.f, -1.f};
};
}
