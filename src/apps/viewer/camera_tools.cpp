#include "camera_tools.hpp"
#include <orbelio/core/gaussian_selection.hpp>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSaveFile>
#include <cmath>

namespace orbelio {
namespace {
constexpr std::size_t maximumBookmarks = 16;
constexpr int captureTimeoutMs = 15000;
constexpr std::size_t maximumScreenshotBytes = 64 * 1024 * 1024;
constexpr std::size_t rgbaChannels = 4;

QJsonArray vectorJson(const std::array<float, 3>& vector) { return {vector[0], vector[1], vector[2]}; }

QJsonObject projectionDocument(const CameraState& camera, const CameraView& view) {
    return {{"model", camera.projection == CameraProjection::Orthographic ? "orthographic" : "pinhole"},
            {"fx", view.intrinsics[0]},
            {"fy", view.intrinsics[1]},
            {"cx", view.intrinsics[2]},
            {"cy", view.intrinsics[3]},
            {"nearClip", camera.nearClip},
            {"farClip", camera.farClip ? QJsonValue(*camera.farClip) : QJsonValue(QJsonValue::Null)},
            {"orthographicSpan", camera.orthographicSpan}};
}

}

QByteArray cameraDocument(const CameraState& camera, std::uint32_t width, std::uint32_t height) {
    const auto view = cameraView(camera, width, height);
    const bool calibrated = camera.intrinsics || camera.projection != CameraProjection::Perspective ||
                            camera.rollDegrees != 0 || camera.nearClip != CameraState{}.nearClip ||
                            camera.farClip;
    QJsonArray matrix;
    for (const auto value : view.worldToCamera) {
        matrix.append(value);
    }
    return QJsonDocument(
               QJsonObject{{"schema", "orbelio.camera"},
                           {"version", calibrated ? 2 : 1},
                           {"mode", camera.freeFlight ? "free" : "orbit"},
                           {"target", vectorJson(camera.target)},
                           {"distance", camera.distance},
                           {"yawDegrees", camera.yawDegrees},
                           {"pitchDegrees", camera.pitchDegrees},
                           {"rollDegrees", camera.rollDegrees},
                           {"projection", projectionDocument(camera, view)},
                           {"verticalFieldOfViewDegrees", camera.verticalFieldOfViewDegrees},
                           {"fovAxis",
                            camera.intrinsics                                     ? "calibrated intrinsics"
                            : camera.projection == CameraProjection::Orthographic ? "orthographic span"
                                                                                  : "shorter viewport axis"},
                           {"sceneRadius", camera.sceneRadius},
                           {"eye", vectorJson(view.eye)},
                           {"worldToCameraColumnMajor", matrix},
                           {"coordinates", "right/down/forward camera axes; world up is -Y"},
                           {"viewportPixels", QJsonArray{int(width), int(height)}}})
        .toJson();
}

namespace {
QString writeDocument(const QString& path, const QByteArray& document) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(document) != document.size() || !file.commit()) {
        return file.errorString();
    }
    return {};
}

QString writeScreenshot(const QString& path, const FrameCapture& capture) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return file.errorString();
    }
    const QImage image(capture.rgba.data(),
                       int(capture.width),
                       int(capture.height),
                       int(capture.width * rgbaChannels),
                       QImage::Format_RGBA8888);
    if (!image.save(&file, "PNG") || !file.commit()) {
        return "Could not encode or write PNG: " + file.errorString();
    }
    return {};
}
}

CameraTools::CameraTools(ViewportState& viewport,
                         ViewportBridge& bridge,
                         IExecutor& worker,
                         IExecutor& completions)
    : viewport_(viewport), bridge_(bridge), worker_(worker), completions_(completions) {
    captureTimeout_.setSingleShot(true);
    connect(&captureTimeout_, &QTimer::timeout, this, [this] {
        cancelCapture("Screenshot timed out; try again after the scene is ready");
    });
    connect(&bridge_, &ViewportBridge::frameCompleted, this, &CameraTools::acceptFrame);
}

QString CameraTools::screenshotSize() const {
    return QStringLiteral("仅视口区域 · %1 × %2 px · PNG").arg(width_).arg(height_);
}

CameraTools::~CameraTools() {
    if (focusPick_) {
        focusPick_->request_stop();
    }
    if (captureRequest_) {
        viewport_.requestCapture(0);
    }
}

void CameraTools::saveBookmark() {
    if (!viewport_.hasScene() || bookmarks_.size() == maximumBookmarks) {
        status_ = "Up to 16 bookmarks per scene";
    } else {
        bookmarks_.push_back({QString("View %1").arg(nextBookmarkId_++), viewport_.camera()});
        status_ = "Bookmark saved for this scene (session only)";
    }
    Q_EMIT changed();
}

QStringList CameraTools::bookmarks() const {
    QStringList names;
    for (const auto& bookmark : bookmarks_) {
        names.append(bookmark.name);
    }
    return names;
}

void CameraTools::restoreBookmark(int index) {
    if (index >= 0 && std::size_t(index) < bookmarks_.size()) {
        bridge_.restoreCamera(bookmarks_[index].camera, true);
    }
}

bool CameraTools::renameBookmark(int index, const QString& name) {
    const auto trimmed = name.trimmed();
    if (index < 0 || std::size_t(index) >= bookmarks_.size() || trimmed.isEmpty() || trimmed.size() > 64) {
        return false;
    }
    bookmarks_[std::size_t(index)].name = trimmed;
    status_ = "Bookmark renamed";
    Q_EMIT changed();
    return true;
}

bool CameraTools::updateBookmark(int index) {
    if (!viewport_.hasScene() || index < 0 || std::size_t(index) >= bookmarks_.size()) {
        return false;
    }
    bookmarks_[std::size_t(index)].camera = viewport_.camera();
    status_ = "Bookmark updated to current view";
    Q_EMIT changed();
    return true;
}

void CameraTools::removeBookmark(int index) {
    if (index >= 0 && std::size_t(index) < bookmarks_.size()) {
        bookmarks_.erase(bookmarks_.begin() + index);
        Q_EMIT changed();
    }
}

bool CameraTools::beginWrite(const QUrl& destination) {
    if (busy_) {
        return false;
    }
    if (!viewport_.hasScene() || !destination.isLocalFile() || destination.toLocalFile().isEmpty()) {
        status_ = "Choose a local output file with a scene loaded";
        Q_EMIT changed();
        return false;
    }
    busy_ = true;
    status_ = "Saving...";
    Q_EMIT changed();
    return true;
}

void CameraTools::finishWrite(QString error) {
    busy_ = false;
    status_ = error.isEmpty() ? "Saved" : "Save failed: " + error;
    Q_EMIT changed();
}

void CameraTools::submitWrite(std::function<QString()> write, std::size_t retainedBytes) {
    const QPointer<CameraTools> guard(this);
    auto* completions = &completions_;
    const bool accepted = worker_.tryPost(
        [guard, completions, write = std::move(write)] {
            QString error;
            try {
                error = write();
            } catch (const std::exception& exception) {
                error = QString::fromUtf8(exception.what());
            }
            completions->tryPost([guard, error] {
                if (guard) {
                    guard->finishWrite(error);
                }
            });
        },
        retainedBytes);
    if (!accepted) {
        finishWrite("IO queue is full; retry when loading has finished");
    }
}

void CameraTools::exportCamera(const QUrl& destination) {
    if (!beginWrite(destination)) {
        return;
    }
    if (!width_ || !height_) {
        finishWrite("Camera export requires a ready viewport");
        return;
    }
    const auto document = cameraDocument(viewport_.camera(), width_, height_);
    const auto path = destination.toLocalFile();
    submitWrite([path, document] { return writeDocument(path, document); }, std::size_t(document.size()));
}

void CameraTools::saveScreenshot(const QUrl& destination) {
    if (!beginWrite(destination)) {
        return;
    }
    if (viewport_.captureRequestId()) {
        finishWrite("A viewport capture is already pending");
        return;
    }
    if (!width_ || !height_ || std::size_t(width_) * height_ > maximumScreenshotBytes / rgbaChannels) {
        finishWrite("Screenshot requires a ready viewport with at most 16 million pixels");
        return;
    }
    screenshotPath_ = destination.toLocalFile();
    captureSceneVersion_ = viewport_.sceneVersion();
    captureRequest_ = viewport_.nextCaptureRequest();
    captureTimeout_.start(captureTimeoutMs);
    bridge_.requestFrame();
}

void CameraTools::acceptFrame(const FrameReport& report, const QString& error) {
    if (report.frame.sceneVersion != viewport_.sceneVersion()) {
        return;
    }
    if (width_ != report.frame.viewportWidth || height_ != report.frame.viewportHeight) {
        width_ = report.frame.viewportWidth;
        height_ = report.frame.viewportHeight;
        Q_EMIT changed();
    }
    if (!captureRequest_) {
        return;
    }
    if (!error.isEmpty()) {
        cancelCapture(error);
        return;
    }
    const auto capture = report.frame.capture;
    if (!capture || capture->requestId != captureRequest_) {
        return;
    }
    completeCapture(capture);
}

void CameraTools::cancelCapture(QString error) {
    captureTimeout_.stop();
    viewport_.requestCapture(0);
    captureRequest_ = 0;
    finishWrite(std::move(error));
}

void CameraTools::completeCapture(std::shared_ptr<const FrameCapture> capture) {
    captureTimeout_.stop();
    viewport_.requestCapture(0);
    captureRequest_ = 0;
    const auto path = screenshotPath_;
    if (capture->rgba.size() > maximumScreenshotBytes) {
        finishWrite("Viewport grew beyond the screenshot memory limit; resize and retry");
        return;
    }
    submitWrite([path, capture] { return writeScreenshot(path, *capture); }, capture->rgba.size());
}

void CameraTools::focusPointAt(double normalizedX, double normalizedY) {
    if (!viewport_.hasScene() || !width_ || !height_ || !std::isfinite(normalizedX) ||
        !std::isfinite(normalizedY)) {
        return;
    }
    if (focusPick_) {
        focusPick_->request_stop();
    }
    const auto request = ++focusRequest_;
    const auto stop = focusPick_.emplace().get_token();
    const auto state = viewport_.frame(0, width_, height_);
    const auto sceneVersion = state.sceneVersion;
    const std::array<float, 2> pixel{float(normalizedX * width_), float(normalizedY * height_)};
    constexpr float pickRadiusPixels = 14.f;
    const QPointer<CameraTools> guard(this);
    auto* completions = &completions_;
    const bool accepted = worker_.tryPost(
        [guard, completions, state, sceneVersion, pixel, pickRadiusPixels, request, stop] {
            std::optional<std::array<float, 3>> point;
            try {
                const auto picked = pickGaussianCenter(state, pixel, pickRadiusPixels, stop);
                if (!stop.stop_requested() && picked.status == SelectionStatus::Complete &&
                    !picked.sourceIndices.empty()) {
                    point = gaussianSelectionCentroid(state, picked.sourceIndices);
                }
            } catch (const std::exception&) {
                point.reset();
            }
            if (stop.stop_requested()) {
                return;
            }
            completions->tryPost([guard, request, sceneVersion, point] {
                if (!guard || guard->focusRequest_ != request) {
                    return;
                }
                guard->focusPick_.reset();
                if (!guard->viewport_.hasScene() || guard->viewport_.sceneVersion() != sceneVersion) {
                    return;
                }
                if (point) {
                    guard->bridge_.focusPoint((*point)[0], (*point)[1], (*point)[2], true);
                } else {
                    Q_EMIT guard->focusPointMissed();
                }
            });
        },
        sizeof(state));
    if (!accepted) {
        focusPick_.reset();
    }
}

void CameraTools::sceneChanged() {
    if (focusPick_) {
        focusPick_->request_stop();
        focusPick_.reset();
    }
    ++focusRequest_;
    bookmarks_.clear();
    nextBookmarkId_ = 1;
    if (captureRequest_ && captureSceneVersion_ != viewport_.sceneVersion()) {
        cancelCapture("Scene changed before screenshot completed");
    }
    Q_EMIT changed();
}
}
