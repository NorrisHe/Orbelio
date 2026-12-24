#include "viewport_bridge.hpp"
#include <stdexcept>
#include <utility>

namespace orbelio {
ViewportBridge::ViewportBridge(ViewportState& state,
                               std::shared_ptr<const IVulkanRendererFactory> rendererFactory)
    : state_(state), rendererFactory_(std::move(rendererFactory)),
      publisher_(std::make_shared<Publisher>(this)) {
    if (!rendererFactory_) {
        throw std::invalid_argument("Viewport requires a renderer factory");
    }
}

ViewportBridge::~ViewportBridge() {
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

FrameState ViewportBridge::frame(double time, std::uint32_t width, std::uint32_t height) const {
    // Read only at Qt's blocked-GUI sync boundary.
    return state_.frame(time, width, height);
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

void ViewportBridge::setFreeCamera(bool enabled) {
    auto camera = state_.camera();
    camera.freeFlight = enabled;
    restoreCamera(camera);
}

void ViewportBridge::restoreCamera(const CameraState& camera) {
    state_.setCamera(camera);
    refreshCamera();
}

void ViewportBridge::refreshCamera() {
    Q_EMIT cameraModeChanged();
    requestFrame();
}
}
