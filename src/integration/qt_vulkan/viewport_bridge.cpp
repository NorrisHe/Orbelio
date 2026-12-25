#include "viewport_bridge.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <utility>

namespace orbelio {
namespace {
constexpr float radiansPerDegree = std::numbers::pi_v<float> / 180.f;
constexpr float minimumFlySpeed = .1f;
constexpr float maximumFlySpeed = 16.f;
constexpr double minimumFovDegrees = 15.;
constexpr double maximumFovDegrees = 120.;
constexpr float minimumSpanFactor = .01f;
constexpr float maximumSpanFactor = 1000.f;
constexpr float basisEpsilon = 1e-4f;
constexpr int transitionTickMs = 16;

bool vectorNear(const QVector3D& a, const QVector3D& b) {
    return std::abs(a.x() - b.x()) <= basisEpsilon && std::abs(a.y() - b.y()) <= basisEpsilon &&
           std::abs(a.z() - b.z()) <= basisEpsilon;
}

float lerpLog(float a, float b, float u) {
    if (a > 0.f && b > 0.f && std::isfinite(a) && std::isfinite(b)) {
        return a * std::pow(b / a, u);
    }
    return std::lerp(a, b, u);
}

float lerpAngleDegrees(float from, float to, float u) {
    const float delta = std::remainder(to - from, 360.f);
    return std::remainder(from + delta * u, 360.f);
}
} // namespace

ViewportBridge::ViewportBridge(ViewportState& state,
                               std::shared_ptr<const IVulkanRendererFactory> rendererFactory)
    : state_(state), rendererFactory_(std::move(rendererFactory)),
      publisher_(std::make_shared<Publisher>(this)) {
    if (!rendererFactory_) {
        throw std::invalid_argument("Viewport requires a renderer factory");
    }
    transitionTimer_.setInterval(transitionTickMs);
    transitionTimer_.setTimerType(Qt::PreciseTimer);
    connect(&transitionTimer_, &QTimer::timeout, this, &ViewportBridge::advanceTransition);
    const auto view = cameraView(state_.camera(), 1, 1);
    cachedRight_ = QVector3D(view.right[0], view.right[1], view.right[2]);
    cachedDown_ = QVector3D(view.down[0], view.down[1], view.down[2]);
    cachedForward_ = QVector3D(view.forward[0], view.forward[1], view.forward[2]);
}

ViewportBridge::~ViewportBridge() {
    transitionTimer_.stop();
    if (publisher_) {
        publisher_->detach();
    }
}

void ViewportBridge::Publisher::publish(FrameReport report, std::string error) {
    std::scoped_lock lock(mutex_);
    if (!target_) {
        return;
    }
    target_->publish(std::move(report), std::move(error));
}

std::uint64_t ViewportBridge::Publisher::nextSnapshotSerial() {
    std::scoped_lock lock(mutex_);
    return target_ ? target_->nextSnapshotSerial() : 0;
}

std::uint64_t ViewportBridge::Publisher::nextRenderSerial() {
    std::scoped_lock lock(mutex_);
    return target_ ? target_->nextRenderSerial() : 0;
}

FrameState ViewportBridge::frame(double time, std::uint32_t width, std::uint32_t height) const {
    // Read only at Qt's blocked-GUI sync boundary.
    auto snapshot = state_.frame(time, width, height);
    if (snapshot.scene && !state_.content().sequenceTime) {
        snapshot.timestampSeconds = 0;
    }
    return snapshot;
}

void ViewportBridge::publish(FrameReport report, std::string error) {
    // Invoking through a context QObject drops queued work when it is destroyed.
    QMetaObject::invokeMethod(
        this,
        [this, report = std::move(report), error = std::move(error)] {
            Q_EMIT frameCompleted(report, QString::fromStdString(error));
        },
        Qt::QueuedConnection);
}

void ViewportBridge::requestFrame() { Q_EMIT frameRequested(); }

void ViewportBridge::setCameraTransitionsEnabled(bool enabled) {
    cameraTransitionsEnabled_ = enabled;
    if (!enabled) {
        cancelTransition();
    }
}

void ViewportBridge::setTransitionDurationMs(int durationMs) {
    transitionDurationMs_ = std::clamp(durationMs, 0, 2000);
}

void ViewportBridge::syncCameraBasis() {
    const auto view = cameraView(state_.camera(), 1, 1);
    const QVector3D right(view.right[0], view.right[1], view.right[2]);
    const QVector3D down(view.down[0], view.down[1], view.down[2]);
    const QVector3D forward(view.forward[0], view.forward[1], view.forward[2]);
    if (!vectorNear(right, cachedRight_) || !vectorNear(down, cachedDown_) ||
        !vectorNear(forward, cachedForward_)) {
        cachedRight_ = right;
        cachedDown_ = down;
        cachedForward_ = forward;
        Q_EMIT cameraBasisChanged();
    }
}

void ViewportBridge::cancelTransition() {
    if (!transition_) {
        return;
    }
    transitionTimer_.stop();
    transition_.reset();
    Q_EMIT cameraTransitioningChanged();
}

void ViewportBridge::transitionToCamera(const CameraState& target, bool animated) {
    const auto from = state_.camera();
    if (!animated || !cameraTransitionsEnabled_ || transitionDurationMs_ <= 0 || from == target ||
        from.projection != target.projection || from.intrinsics != target.intrinsics) {
        state_.setCamera(target);
        refreshCamera();
        return;
    }
    const bool wasTransitioning = transition_.has_value();
    const bool modeChanged = from.freeFlight != target.freeFlight ||
                             from.verticalFieldOfViewDegrees != target.verticalFieldOfViewDegrees;
    auto start = from;
    start.freeFlight = target.freeFlight;
    state_.setCamera(start);
    transition_ = CameraTransition{start, target, std::chrono::steady_clock::now(), transitionDurationMs_};
    if (!transitionTimer_.isActive()) {
        transitionTimer_.start();
    }
    if (!wasTransitioning) {
        Q_EMIT cameraTransitioningChanged();
    }
    if (modeChanged) {
        Q_EMIT cameraModeChanged();
    }
    requestFrame();
}

void ViewportBridge::advanceTransition() {
    if (!transition_) {
        transitionTimer_.stop();
        return;
    }
    const auto elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - transition_->started)
            .count();
    const double t = std::clamp(elapsedMs / double(transition_->durationMs), 0., 1.);
    if (t >= 1.) {
        const auto target = transition_->to;
        transitionTimer_.stop();
        transition_.reset();
        state_.setCamera(target);
        Q_EMIT cameraTransitioningChanged();
        syncCameraBasis();
        Q_EMIT cameraModeChanged();
        requestFrame();
        return;
    }
    const float inv = float(1. - t);
    const float u = 1.f - inv * inv * inv;
    const auto& from = transition_->from;
    const auto& to = transition_->to;
    auto current = to;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        current.target[axis] = std::lerp(from.target[axis], to.target[axis], u);
    }
    current.distance = lerpLog(from.distance, to.distance, u);
    current.orthographicSpan = lerpLog(from.orthographicSpan, to.orthographicSpan, u);
    current.yawDegrees = lerpAngleDegrees(from.yawDegrees, to.yawDegrees, u);
    current.pitchDegrees = std::clamp(std::lerp(from.pitchDegrees, to.pitchDegrees, u), -89.f, 89.f);
    current.rollDegrees = lerpAngleDegrees(from.rollDegrees, to.rollDegrees, u);
    current.verticalFieldOfViewDegrees =
        std::lerp(from.verticalFieldOfViewDegrees, to.verticalFieldOfViewDegrees, u);
    state_.setCamera(current);
    syncCameraBasis();
    requestFrame();
}

void ViewportBridge::setFreeCamera(bool enabled) {
    cancelTransition();
    auto camera = state_.camera();
    camera.freeFlight = enabled;
    restoreCamera(camera, false);
}

void ViewportBridge::setOrthographic(bool enabled) {
    cancelTransition();
    auto camera = state_.camera();
    const auto nextProjection = enabled ? CameraProjection::Orthographic : CameraProjection::Perspective;
    const float halfTan = std::tan(camera.verticalFieldOfViewDegrees * radiansPerDegree * .5f);
    if (camera.projection != nextProjection && halfTan > 1e-4f && std::isfinite(halfTan)) {
        if (nextProjection == CameraProjection::Orthographic) {
            camera.orthographicSpan = std::clamp(2.f * camera.distance * halfTan,
                                                 camera.sceneRadius * minimumSpanFactor,
                                                 camera.sceneRadius * maximumSpanFactor);
        } else {
            camera.distance = std::clamp(camera.orthographicSpan / (2.f * halfTan),
                                         camera.sceneRadius * minimumSpanFactor,
                                         camera.sceneRadius * maximumSpanFactor);
        }
    }
    camera.projection = nextProjection;
    camera.intrinsics.reset();
    restoreCamera(camera, false);
}

void ViewportBridge::setFovDegrees(double degrees) {
    if (!std::isfinite(degrees)) {
        return;
    }
    cancelTransition();
    auto camera = state_.camera();
    const float clamped = float(std::clamp(degrees, minimumFovDegrees, maximumFovDegrees));
    if (camera.verticalFieldOfViewDegrees == clamped && !camera.intrinsics) {
        return;
    }
    camera.verticalFieldOfViewDegrees = clamped;
    camera.intrinsics.reset();
    restoreCamera(camera, false);
}

void ViewportBridge::setFlySpeedMultiplier(double multiplier) {
    if (!std::isfinite(multiplier) || multiplier <= 0.) {
        return;
    }
    const float clamped = float(std::clamp(multiplier, double(minimumFlySpeed), double(maximumFlySpeed)));
    if (std::abs(clamped - flySpeedMultiplier_) < 1e-4f) {
        return;
    }
    flySpeedMultiplier_ = clamped;
    Q_EMIT flySpeedMultiplierChanged();
}

void ViewportBridge::adjustFlySpeed(double wheelSteps) {
    if (!std::isfinite(wheelSteps)) {
        return;
    }
    const double steps = std::clamp(wheelSteps, -20., 20.);
    setFlySpeedMultiplier(double(flySpeedMultiplier_) * std::exp(steps * .15));
}

void ViewportBridge::resetFlySpeed() { setFlySpeedMultiplier(1.); }

void ViewportBridge::setStandardView(int view, bool animated) {
    if (!state_.hasScene() || view < Front || view > Bottom) {
        return;
    }
    auto camera = state_.camera();
    camera.freeFlight = false;
    camera.rollDegrees = 0.f;
    switch (view) {
    case Front:
        camera.yawDegrees = 0.f;
        camera.pitchDegrees = 0.f;
        break;
    case Back:
        camera.yawDegrees = 180.f;
        camera.pitchDegrees = 0.f;
        break;
    case Left:
        camera.yawDegrees = 90.f;
        camera.pitchDegrees = 0.f;
        break;
    case Right:
        camera.yawDegrees = -90.f;
        camera.pitchDegrees = 0.f;
        break;
    case Top:
        camera.yawDegrees = 0.f;
        camera.pitchDegrees = 89.f;
        break;
    case Bottom:
        camera.yawDegrees = 0.f;
        camera.pitchDegrees = -89.f;
        break;
    default:
        return;
    }
    transitionToCamera(camera, animated);
}

bool ViewportBridge::focusPoint(double x, double y, double z, bool animated) {
    if (!state_.hasScene() || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    auto camera = state_.camera();
    const auto view = cameraView(camera, 1, 1);
    const float dx = float(x) - view.eye[0];
    const float dy = float(y) - view.eye[1];
    const float dz = float(z) - view.eye[2];
    const float eyeDistance = std::hypot(dx, dy, dz);
    const float previousDistance = std::max(1e-6f, camera.distance);
    camera.target = {float(x), float(y), float(z)};
    if (std::isfinite(eyeDistance) && eyeDistance > 0.f) {
        camera.distance = std::clamp(std::min(camera.distance, eyeDistance * .65f),
                                     camera.sceneRadius * .05f,
                                     camera.sceneRadius * 100.f);
    }
    if (camera.projection == CameraProjection::Orthographic) {
        camera.orthographicSpan = std::clamp(camera.orthographicSpan * (camera.distance / previousDistance),
                                             camera.sceneRadius * minimumSpanFactor,
                                             camera.sceneRadius * maximumSpanFactor);
    }
    transitionToCamera(camera, animated);
    return true;
}

void ViewportBridge::moveCamera(float right, float up, float forward, float seconds, bool fast) {
    cancelTransition();
    auto camera = state_.camera();
    camera.moveLocal(right, up, forward, seconds, fast, flySpeedMultiplier_);
    state_.setCamera(camera);
    requestFrame();
}

void ViewportBridge::orbitCamera(float yawDegrees, float pitchDegrees) {
    cancelTransition();
    state_.orbitCamera(yawDegrees, pitchDegrees);
    syncCameraBasis();
    requestFrame();
}

void ViewportBridge::panCamera(float horizontalFraction, float verticalFraction) {
    cancelTransition();
    state_.panCamera(horizontalFraction, verticalFraction);
    requestFrame();
}

void ViewportBridge::zoomCamera(float steps) {
    cancelTransition();
    state_.zoomCamera(steps);
    requestFrame();
}

void ViewportBridge::fitCamera(bool animated) {
    if (!state_.hasScene()) {
        return;
    }
    transitionToCamera(state_.fittedCamera(), animated);
}

void ViewportBridge::resetCamera(bool animated) {
    resetFlySpeed();
    transitionToCamera(state_.resetCameraState(), animated);
}

void ViewportBridge::restoreCamera(const CameraState& camera, bool animated) {
    transitionToCamera(camera, animated);
}

void ViewportBridge::refreshCamera() {
    cancelTransition();
    syncCameraBasis();
    Q_EMIT cameraModeChanged();
    requestFrame();
}

bool ViewportBridge::focusBounds(double minX,
                                 double minY,
                                 double minZ,
                                 double maxX,
                                 double maxY,
                                 double maxZ,
                                 bool animated) {
    if (!state_.hasScene() || !std::isfinite(minX) || !std::isfinite(minY) || !std::isfinite(minZ) ||
        !std::isfinite(maxX) || !std::isfinite(maxY) || !std::isfinite(maxZ) || minX > maxX || minY > maxY ||
        minZ > maxZ) {
        return false;
    }
    const std::array<float, 3> center{
        float((minX + maxX) * 0.5), float((minY + maxY) * 0.5), float((minZ + maxZ) * 0.5)};
    const double dx = maxX - minX;
    const double dy = maxY - minY;
    const double dz = maxZ - minZ;
    const float radius = std::max(0.01f, float(0.5 * std::sqrt(dx * dx + dy * dy + dz * dz)));
    auto camera = state_.camera();
    const float sceneRadius = camera.sceneRadius;
    camera.fit(center, radius);
    camera.sceneRadius = sceneRadius;
    transitionToCamera(camera, animated);
    return true;
}
}
