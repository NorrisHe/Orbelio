#include <camera_tools.hpp>
#include <orbelio/core/gaussian_selection.hpp>
#include <QCoreApplication>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <cmath>
#include <algorithm>
#include <deque>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class ManualExecutor final : public orbelio::IExecutor {
public:
    bool acceptsTasks = true;
    std::deque<Task> tasks;
    std::size_t retainedBytes = 0;

    bool tryPost(Task task, std::size_t bytes) override {
        if (!acceptsTasks) {
            return false;
        }
        retainedBytes = bytes;
        tasks.push_back(std::move(task));
        return true;
    }

    void runOne() {
        require(!tasks.empty(), "No deferred task");
        auto task = std::move(tasks.front());
        tasks.pop_front();
        task();
    }
};

class UnusedRendererFactory final : public orbelio::IVulkanRendererFactory {
public:
    std::unique_ptr<orbelio::IVulkanRenderer> create() const override {
        throw std::runtime_error("Camera services must not create a renderer");
    }
};

struct Fixture {
    ManualExecutor worker;
    ManualExecutor completions;
    orbelio::ViewportState state;
    orbelio::ViewportBridge bridge{state, std::make_shared<UnusedRendererFactory>()};
    std::unique_ptr<orbelio::CameraTools> tools =
        std::make_unique<orbelio::CameraTools>(state, bridge, worker, completions);
    orbelio::FrameReport report{};
    QTemporaryDir directory;

    Fixture() {
        require(directory.isValid(), "Could not create temporary output directory");
        state.setScene(std::make_shared<orbelio::StaticScene>());
        report.frame.sceneVersion = state.sceneVersion();
        report.frame.viewportWidth = 2;
        report.frame.viewportHeight = 2;
        tools->acceptFrame(report, {});
    }

    QUrl path(const char* name) const { return QUrl::fromLocalFile(directory.filePath(name)); }

    void finishWrite() {
        worker.runOne();
        require(tools->busy(), "Worker mutated GUI state directly");
        completions.runOne();
        require(!tools->busy(), "Completion left output busy");
    }
};

void bookmarksAreBoundedAndRestoreFullState() {
    Fixture fixture;
    fixture.bridge.setFreeCamera(true);
    fixture.bridge.moveCamera(1, 0, 1, .1f, true);
    const auto saved = fixture.state.camera();
    fixture.tools->saveBookmark();
    fixture.bridge.resetCamera();
    fixture.tools->restoreBookmark(0);
    const auto restored = fixture.state.camera();
    require(restored.target == saved.target && restored.freeFlight == saved.freeFlight &&
                restored.distance == saved.distance && restored.sceneRadius == saved.sceneRadius &&
                restored.verticalFieldOfViewDegrees == saved.verticalFieldOfViewDegrees,
            "Bookmark did not restore full state");
    for (int index = 0; index < 30; ++index) {
        fixture.tools->saveBookmark();
    }
    require(fixture.tools->bookmarks().size() == 16, "Bookmark memory is unbounded");
    fixture.tools->removeBookmark(0);
    fixture.tools->saveBookmark();
    require(fixture.tools->bookmarks().back() == "View 17", "Removed bookmark name was reused");
    fixture.state.setScene({});
    fixture.tools->sceneChanged();
    require(fixture.tools->bookmarks().isEmpty(), "Scene change retained bookmarks");
}

void exportIsDeferredAndRejectsConcurrentWrites() {
    Fixture fixture;
    const auto destination = fixture.path("camera.json");
    fixture.tools->exportCamera(destination);
    fixture.tools->exportCamera(fixture.path("ignored.json"));
    require(fixture.tools->busy() && fixture.worker.tasks.size() == 1 &&
                !QFileInfo::exists(destination.toLocalFile()),
            "Output ran synchronously or queued concurrent writes");
    fixture.finishWrite();
    require(fixture.tools->status() == "Saved" && QFileInfo::exists(destination.toLocalFile()) &&
                !QFileInfo::exists(fixture.path("ignored.json").toLocalFile()),
            "Deferred export failed");
}

void calibratedCameraSurvivesBookmarkAndExport() {
    Fixture fixture;
    auto camera = fixture.state.camera();
    camera.projection = orbelio::CameraProjection::Orthographic;
    camera.intrinsics = orbelio::CameraIntrinsics{10, 20, .4f, .8f, 2, 2};
    camera.nearClip = .2f;
    camera.farClip = 20;
    camera.rollDegrees = 30;
    fixture.state.setCamera(camera);
    fixture.tools->saveBookmark();
    fixture.bridge.resetCamera();
    fixture.tools->restoreBookmark(0);
    const auto path = fixture.path("calibrated.json");
    fixture.tools->exportCamera(path);
    fixture.finishWrite();
    QFile file(path.toLocalFile());
    require(file.open(QIODevice::ReadOnly), "Cannot read calibrated camera export");
    const auto document = QJsonDocument::fromJson(file.readAll()).object();
    const auto projection = document["projection"].toObject();
    require(document["version"] == 2 && projection["model"] == "orthographic" && projection["fx"] == 10 &&
                projection["fy"] == 20 && std::abs(projection["cx"].toDouble() - .4) < 1e-6 &&
                projection["farClip"] == 20 && document["rollDegrees"] == 30,
            "Bookmark or camera export lost projection, calibration, clipping or roll");
}

void screenshotMatchesRequestAndDefersEncoding() {
    Fixture fixture;
    const auto destination = fixture.path("viewport.png");
    fixture.tools->saveScreenshot(destination);
    auto capture = std::make_shared<orbelio::FrameCapture>();
    capture->requestId = fixture.state.frame(0, 1, 1).captureRequestId;
    capture->width = 2;
    capture->height = 2;
    capture->rgba = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    fixture.report.frame.capture = capture;
    ++fixture.report.frame.sceneVersion;
    fixture.tools->acceptFrame(fixture.report, {});
    require(fixture.worker.tasks.empty(), "Stale scene capture reached the writer");
    --fixture.report.frame.sceneVersion;
    fixture.tools->acceptFrame(fixture.report, {});
    require(fixture.worker.tasks.size() == 1 && fixture.worker.retainedBytes == capture->rgba.size() &&
                fixture.state.frame(0, 1, 1).captureRequestId == 0 &&
                !QFileInfo::exists(destination.toLocalFile()),
            "Capture encoding ran on GUI or request/accounting was retained");
    fixture.finishWrite();
    const auto image = QImage(destination.toLocalFile()).convertToFormat(QImage::Format_RGBA8888);
    require(!image.isNull() && image.width() == 2 && image.height() == 2 &&
                std::equal(capture->rgba.begin(), capture->rgba.end(), image.constBits()),
            "PNG encoding lost captured pixels");
}

void rejectedWritesAndSceneChangesRecover() {
    Fixture fixture;
    fixture.worker.acceptsTasks = false;
    fixture.tools->exportCamera(fixture.path("rejected.json"));
    require(!fixture.tools->busy() && fixture.tools->status().contains("IO queue is full"),
            "Rejected worker task left output busy");
    fixture.worker.acceptsTasks = true;
    fixture.tools->exportCamera(fixture.path("missing/camera.json"));
    fixture.finishWrite();
    require(fixture.tools->status().startsWith("Save failed:"), "Disk failure was not surfaced");
    fixture.tools->saveScreenshot(fixture.path("cancelled.png"));
    fixture.state.setScene({});
    fixture.tools->sceneChanged();
    require(!fixture.tools->busy() && fixture.worker.tasks.empty() &&
                fixture.state.frame(0, 1, 1).captureRequestId == 0,
            "Scene change failed to cancel pending capture");
}

void destroyedReceiverDropsCompletion() {
    Fixture fixture;
    fixture.tools->exportCamera(fixture.path("after-close.json"));
    fixture.tools.reset();
    fixture.worker.runOne();
    fixture.completions.runOne();
    require(QFileInfo::exists(fixture.path("after-close.json").toLocalFile()),
            "Owned output data was destroyed with GUI receiver");
}

void exportCameraRequiresReadyViewport() {
    orbelio::ViewportState state;
    auto scene = std::make_shared<orbelio::StaticScene>();
    scene->positions = {0, 0, 0};
    scene->opacityLogits = {0};
    state.setScene(scene);
    orbelio::ViewportBridge bridge(state, std::make_shared<UnusedRendererFactory>());
    ManualExecutor worker;
    ManualExecutor completions;
    orbelio::CameraTools tools(state, bridge, worker, completions);
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create temporary directory");
    const auto path = QUrl::fromLocalFile(directory.filePath("unready.json"));
    tools.exportCamera(path);
    require(!tools.busy() && tools.status().contains("ready viewport") && worker.tasks.empty() &&
                !QFileInfo::exists(path.toLocalFile()),
            "Camera export accepted an uninitialized 0x0 viewport");
}

void bookmarkRenameUpdateAndFocusBounds() {
    Fixture fixture;
    fixture.tools->saveBookmark();
    require(fixture.tools->renameBookmark(0, "Hero Angle") &&
                fixture.tools->bookmarks().first() == "Hero Angle",
            "Bookmark rename failed");
    require(!fixture.tools->renameBookmark(0, "   "), "Blank bookmark name was accepted");

    auto moved = fixture.state.camera();
    moved.yawDegrees += 45.f;
    fixture.state.setCamera(moved);
    require(fixture.tools->updateBookmark(0), "Bookmark update failed");
    fixture.bridge.resetCamera();
    fixture.tools->restoreBookmark(0);
    require(std::abs(fixture.state.camera().yawDegrees - moved.yawDegrees) < 1e-3f,
            "Updated bookmark did not restore new camera pose");

    const float priorSceneRadius = fixture.state.camera().sceneRadius;
    require(fixture.bridge.focusBounds(-1.0, -2.0, -3.0, 3.0, 2.0, 1.0),
            "ViewportBridge::focusBounds failed on valid bounds");
    const auto target = fixture.state.camera().target;
    require(std::abs(target[0] - 1.f) < 1e-4f && std::abs(target[1] - 0.f) < 1e-4f &&
                std::abs(target[2] + 1.f) < 1e-4f &&
                std::abs(fixture.state.camera().sceneRadius - priorSceneRadius) < 1e-5f,
            "ViewportBridge::focusBounds did not center camera or clobbered sceneRadius");
    require(!fixture.bridge.focusBounds(2.0, 0.0, 0.0, 1.0, 1.0, 1.0),
            "ViewportBridge::focusBounds accepted inverted bounds");
}

void projectionFovStandardViewsFlySpeedAndTransitions() {
    Fixture fixture;
    // Perspective <-> Orthographic zoom preservation & FOV clamping
    fixture.bridge.setFovDegrees(60.0);
    require(std::abs(fixture.bridge.fovDegrees() - 60.0) < 1e-4, "setFovDegrees did not apply");
    fixture.bridge.setFovDegrees(5.0);
    require(std::abs(fixture.bridge.fovDegrees() - 15.0) < 1e-4, "setFovDegrees did not clamp lower bound");
    fixture.bridge.setFovDegrees(170.0);
    require(std::abs(fixture.bridge.fovDegrees() - 120.0) < 1e-4, "setFovDegrees did not clamp upper bound");
    fixture.bridge.setFovDegrees(60.0);

    const float initialDistance = fixture.state.camera().distance;
    fixture.bridge.setOrthographic(true);
    require(fixture.bridge.orthographic() &&
                fixture.state.camera().projection == orbelio::CameraProjection::Orthographic,
            "setOrthographic(true) did not switch to orthographic");
    const float expectedSpan = 2.f * initialDistance * std::tan(60.f * 3.14159265f / 180.f * 0.5f);
    require(std::abs(fixture.state.camera().orthographicSpan - expectedSpan) < 1e-3f,
            "Orthographic span did not preserve apparent subject size");
    fixture.bridge.setOrthographic(false);
    require(!fixture.bridge.orthographic() &&
                std::abs(fixture.state.camera().distance - initialDistance) < 1e-3f,
            "Switching back to perspective did not preserve distance");

    // 6 Standard views match right/down/forward basis (world up = -Y)
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Front, false);
    auto view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[2] < -0.99f, "Front view did not face -Z");
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Back, false);
    view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[2] > 0.99f, "Back view did not face +Z");
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Left, false);
    view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[0] < -0.99f && view.eye[0] > fixture.state.camera().target[0],
            "Left view did not place eye on +X looking -X");
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Right, false);
    view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[0] > 0.99f && view.eye[0] < fixture.state.camera().target[0],
            "Right view did not place eye on -X looking +X");
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Top, false);
    view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[1] > 0.99f && view.eye[1] < fixture.state.camera().target[1],
            "Top view did not place eye on -Y (world up) looking +Y");
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Bottom, false);
    view = orbelio::cameraView(fixture.state.camera(), 100, 100);
    require(view.forward[1] < -0.99f && view.eye[1] > fixture.state.camera().target[1],
            "Bottom view did not place eye on +Y looking -Y");

    // Fly speed multiplier clamping & movement scaling
    fixture.bridge.setFreeCamera(true);
    fixture.bridge.adjustFlySpeed(5.0);
    require(fixture.bridge.flySpeedMultiplier() > 1.5, "adjustFlySpeed did not increase speed");
    fixture.bridge.setFlySpeedMultiplier(100.0);
    require(std::abs(fixture.bridge.flySpeedMultiplier() - 16.0) < 1e-4,
            "setFlySpeedMultiplier did not clamp upper bound");
    fixture.bridge.resetFlySpeed();
    require(std::abs(fixture.bridge.flySpeedMultiplier() - 1.0) < 1e-4, "resetFlySpeed failed");

    // Smooth camera transition start & manual interruption
    fixture.bridge.setCameraTransitionsEnabled(true);
    fixture.bridge.setTransitionDurationMs(200);
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Front, false);
    fixture.bridge.setStandardView(orbelio::ViewportBridge::Right, true);
    require(fixture.bridge.cameraTransitioning(), "Animated view change did not start transition");
    fixture.bridge.orbitCamera(1.f, 0.f);
    require(!fixture.bridge.cameraTransitioning(), "Manual orbit did not interrupt active transition");
    fixture.bridge.setCameraTransitionsEnabled(false);

    // Async focusPointAt picks the centered Gaussian and focuses it
    auto focusScene = std::make_shared<orbelio::StaticScene>();
    focusScene->positions = {2.f, 0.f, 0.f};
    focusScene->opacityLogits = {4.f};
    focusScene->rotations = {1.f, 0.f, 0.f, 0.f};
    focusScene->logScales = {0.f, 0.f, 0.f};
    focusScene->sh0 = {0.f, 0.f, 0.f};
    focusScene->center = {2.f, 0.f, 0.f};
    focusScene->radius = 1.f;
    fixture.state.setScene(focusScene);
    orbelio::FrameReport readyReport{};
    readyReport.frame.sceneVersion = fixture.state.sceneVersion();
    readyReport.frame.viewportWidth = 200;
    readyReport.frame.viewportHeight = 200;
    fixture.tools->acceptFrame(readyReport, {});
    fixture.state.panCamera(0.2f, 0.f);
    const auto screenPos =
        orbelio::gaussianViewportPosition(fixture.state.frame(0, 200, 200), {2.f, 0.f, 0.f});
    require(screenPos.has_value(), "Test Gaussian was not projected inside viewport");
    fixture.tools->focusPointAt((*screenPos)[0], (*screenPos)[1]);
    fixture.worker.runOne();
    fixture.completions.runOne();
    require(std::abs(fixture.state.camera().target[0] - 2.f) < 1e-3f &&
                std::abs(fixture.state.camera().target[1]) < 1e-3f &&
                std::abs(fixture.state.camera().target[2]) < 1e-3f,
            "focusPointAt did not focus the picked Gaussian center");
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        bookmarksAreBoundedAndRestoreFullState();
        exportIsDeferredAndRejectsConcurrentWrites();
        calibratedCameraSurvivesBookmarkAndExport();
        screenshotMatchesRequestAndDefersEncoding();
        rejectedWritesAndSceneChangesRecover();
        destroyedReceiverDropsCompletion();
        exportCameraRequiresReadyViewport();
        bookmarkRenameUpdateAndFocusBounds();
        projectionFovStandardViewsFlySpeedAndTransitions();
        std::cout << "Camera bookmarks, deferred output, backpressure and receiver lifetime: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
