#include "viewport_item.hpp"
#include <QPointer>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QThread>
#include <QtQuick/qsgtexture_platform.h>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>

namespace orbelio {
namespace {
class ViewportNode final : public QObject, public QSGSimpleTextureNode {
public:
    ViewportNode(QQuickWindow* window, ViewportBridge& bridge)
        : window_(window), bridgeIdentity_(&bridge), publisher_(bridge.publisher()),
          rendererFactory_(bridge.rendererFactory()) {
        setOwnsTexture(false);
        connect(window, &QQuickWindow::beforeRendering, this, [this] { prepare(); }, Qt::DirectConnection);
        connect(
            window,
            &QQuickWindow::frameSwapped,
            this,
            [this] { observePresentation(); },
            Qt::DirectConnection);
        connect(window, &QQuickWindow::afterFrameEnd, this, [this] { finish(); }, Qt::DirectConnection);
    }

    ~ViewportNode() override {
        // Destruction is on the render thread after Qt has stopped using the node.
        if (renderer_) {
            renderer_->waitIdle();
        }
        texture_.reset();
        renderer_.reset();
    }

    void setFrame(const FrameState& state, const QRectF& rect) {
        if (!snapshotSerial_ || state.sceneVersion != state_.sceneVersion || state.camera != state_.camera ||
            state.renderSettings != state_.renderSettings ||
            state.timestampSeconds != state_.timestampSeconds || state.width != state_.width ||
            state.height != state_.height || state.transforms != state_.transforms ||
            state.crop != state_.crop || state.dragPreview != state_.dragPreview) {
            snapshotSerial_ = publisher_ ? publisher_->nextSnapshotSerial() : 0;
        }
        state_ = state;
        frameRequested_ = true;
        setRect(rect);
        setSourceRect(0, 0, state.width, state.height);
    }

    bool isSubtreeBlocked() const override { return failed_ || !texture_; }

    bool usesBridge(const ViewportBridge* bridge) const { return bridgeIdentity_ == bridge; }

private:
    void publish(FrameReport report, std::string error = {}) {
        if (!publisher_) {
            return;
        }
        publisher_->publish(std::move(report), std::move(error));
    }

    void prepare() {
        if (!std::exchange(frameRequested_, false) || deviceLost_ ||
            (failed_ && failedVersion_ == state_.sceneVersion && failedSettings_ == state_.renderSettings &&
             failedWidth_ == state_.width && failedHeight_ == state_.height)) {
            return;
        }
        failed_ = false;
        renderSerial_ = publisher_ ? publisher_->nextRenderSerial() : 0;
        presentationInterval_.reset();
        presentationQueued_ = false;
        window_->beginExternalCommands();
        try {
            QThread::currentThread()->setObjectName("Orbelio.Render");
            if (!renderer_) {
                renderer_ = rendererFactory_->create();
                if (!renderer_) {
                    throw std::runtime_error("Renderer factory returned no renderer");
                }
            }
            resizeTargetIfNeeded();
            renderer_->render(state_);
            if (!texture_) {
                importTexture();
            }
            rendered_ = true;
        } catch (const std::exception& error) {
            failFrame(error);
        }
        window_->endExternalCommands();
    }

    void failFrame(const std::exception& error) {
        failed_ = true;
        failedVersion_ = state_.sceneVersion;
        failedSettings_ = state_.renderSettings;
        failedWidth_ = state_.width;
        failedHeight_ = state_.height;
        rendered_ = false;
        previousPresentation_.reset();
        if (renderer_) {
            renderer_->waitIdle();
        }
        texture_.reset();
        renderer_.reset();
        markDirty(QSGNode::DirtySubtreeBlocked);
        FrameReport report{};
        report.frame.sceneVersion = state_.sceneVersion;
        report.frame.viewportWidth = state_.width;
        report.frame.viewportHeight = state_.height;
        report.viewportSnapshot = ViewportSnapshot{
            snapshotSerial_, state_.camera, state_.renderSettings, state_.timestampSeconds, renderSerial_};
        report.frame.failure = RenderFailure::Other;
        if (const auto* vulkan = dynamic_cast<const VulkanError*>(&error)) {
            if (vulkan->result() == VK_ERROR_DEVICE_LOST) {
                deviceLost_ = true;
                report.frame.failure = RenderFailure::DeviceLost;
            } else if (vulkan->result() == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
                       vulkan->result() == VK_ERROR_OUT_OF_HOST_MEMORY) {
                report.frame.failure = RenderFailure::Capacity;
            }
        }
        publish(std::move(report), error.what());
        qWarning() << "Viewport frame failed:" << error.what() << "sceneVersion" << state_.sceneVersion
                   << "size" << state_.width << state_.height;
    }

    void resizeTargetIfNeeded() {
        const bool needsResize =
            !texture_ || state_.width > renderer_->width() || state_.height > renderer_->height();
        if (!needsResize) {
            return;
        }
        // The previous complete-frame fence covers Qt sampling this image.
        texture_.reset();
        renderer_->resize(state_.width, state_.height);
    }

    void importTexture() {
        texture_.reset(
            QNativeInterface::QSGVulkanTexture::fromNative(renderer_->image(),
                                                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                           window_,
                                                           QSize(renderer_->width(), renderer_->height())));
        if (!texture_) {
            throw std::runtime_error("Qt could not import the native Vulkan image");
        }
        texture_->setFiltering(QSGTexture::Linear);
        setTexture(texture_.get());
        markDirty(QSGNode::DirtySubtreeBlocked);
    }

    void finish() {
        if (failed_ || !rendered_) {
            return;
        }
        try {
            auto report = renderer_->finishFrame();
            report.frame.presentationIntervalMs = presentationInterval_;
            report.viewportSnapshot = ViewportSnapshot{snapshotSerial_,
                                                       state_.camera,
                                                       state_.renderSettings,
                                                       state_.timestampSeconds,
                                                       renderSerial_};
            publish(std::move(report));
        } catch (const std::exception& error) {
            failFrame(error);
        }
        rendered_ = false;
        if (!presentationQueued_) {
            previousPresentation_.reset();
        }
    }

    void observePresentation() {
        if (!rendered_ || (!state_.scene && !state_.fdu4d)) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (previousPresentation_) {
            presentationInterval_ =
                std::chrono::duration<double, std::milli>(now - *previousPresentation_).count();
        }
        previousPresentation_ = now;
        presentationQueued_ = true;
    }

    QQuickWindow* window_;
    const ViewportBridge* bridgeIdentity_ = nullptr;
    std::shared_ptr<ViewportBridge::Publisher> publisher_;
    std::shared_ptr<const IVulkanRendererFactory> rendererFactory_;
    FrameState state_{};
    std::uint64_t snapshotSerial_ = 0;
    std::uint64_t renderSerial_ = 0;
    std::unique_ptr<IVulkanRenderer> renderer_;
    std::unique_ptr<QSGTexture> texture_;
    std::optional<std::chrono::steady_clock::time_point> previousPresentation_;
    std::optional<double> presentationInterval_;
    bool presentationQueued_ = false;
    // Qt may redraw the timeline and side panels without changing the viewport texture.
    bool frameRequested_ = false;
    bool rendered_ = false;
    bool deviceLost_ = false;
    bool failed_ = false;
    std::uint64_t failedVersion_ = 0;
    RenderSettings failedSettings_;
    std::uint32_t failedWidth_ = 0;
    std::uint32_t failedHeight_ = 0;
};
} // namespace

ViewportItem::ViewportItem(QQuickItem* parent) : QQuickItem(parent) { setFlag(ItemHasContents); }

void ViewportItem::setSceneTime(double time) {
    if (time_ == time) {
        return;
    }
    time_ = time;
    Q_EMIT sceneTimeChanged();
    update();
}

void ViewportItem::setBridge(ViewportBridge* bridge) {
    if (bridge_ == bridge) {
        return;
    }
    if (bridge_) {
        disconnect(bridge_, nullptr, this, nullptr);
    }
    bridge_ = bridge;
    if (bridge_) {
        connect(bridge_, &ViewportBridge::frameRequested, this, [this] { update(); });
        connect(bridge_, &QObject::destroyed, this, [this] { update(); });
    }
    Q_EMIT bridgeChanged();
    update();
}

FrameState ViewportItem::currentFrameState() const {
    const auto ratio = window()->effectiveDevicePixelRatio();
    const auto physicalWidth = static_cast<std::uint32_t>(std::max(1.0, std::ceil(width() * ratio)));
    const auto physicalHeight = static_cast<std::uint32_t>(std::max(1.0, std::ceil(height() * ratio)));
    return bridge_->frame(time_, physicalWidth, physicalHeight);
}

QSGNode* ViewportItem::updatePaintNode(QSGNode* previous, UpdatePaintNodeData*) {
    auto* node = static_cast<ViewportNode*>(previous);
    if (node && (!bridge_ || !node->usesBridge(bridge_))) {
        delete node;
        node = nullptr;
    }
    if (!bridge_) {
        return nullptr;
    }
    if (!node) {
        node = new ViewportNode(window(), *bridge_);
    }
    node->setFrame(currentFrameState(), boundingRect());
    return node;
}
} // namespace orbelio
