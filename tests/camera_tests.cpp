#include <orbelio/core/viewport_state.hpp>
#include <orbelio/core/gaussian_selection.hpp>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace {
constexpr std::array<float, 3> sceneCenter{2, -3, 4};
constexpr float sceneRadius = 2;
constexpr std::uint32_t viewportWidth = 800;
constexpr std::uint32_t viewportHeight = 600;
constexpr float tolerance = 1e-5f;
constexpr float legacyDistanceFactor = 2.7f;
constexpr float legacyHeightRatio = .1f;
constexpr float legacyHalfFovDegrees = 25;
constexpr float radiansPerDegree = std::numbers::pi_v<float> / 180.f;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

bool near(float first, float second) { return std::abs(first - second) < tolerance; }

float transformAxis(const std::array<float, 16>& matrix, const std::array<float, 3>& point, int row) {
    return matrix[row] * point[0] + matrix[4 + row] * point[1] + matrix[8 + row] * point[2] +
           matrix[12 + row];
}

void defaultViewMatchesExistingConvention() {
    orbelio::CameraState camera;
    camera.fit(sceneCenter, sceneRadius);
    const auto view = orbelio::cameraView(camera, viewportWidth, viewportHeight);
    require(near(view.eye[0], sceneCenter[0]) &&
                near(view.eye[1], sceneCenter[1] - sceneRadius * legacyDistanceFactor * legacyHeightRatio) &&
                near(view.eye[2], sceneCenter[2] + sceneRadius * legacyDistanceFactor),
            "Initial camera no longer matches the previous framing");
    require(near(transformAxis(view.worldToCamera, view.eye, 0), 0) &&
                near(transformAxis(view.worldToCamera, view.eye, 1), 0) &&
                near(transformAxis(view.worldToCamera, view.eye, 2), 0),
            "World-to-camera matrix does not map the eye to the origin");
    require(near(transformAxis(view.worldToCamera, camera.target, 0), 0) &&
                near(transformAxis(view.worldToCamera, camera.target, 1), 0) &&
                near(transformAxis(view.worldToCamera, camera.target, 2), camera.distance),
            "Camera target is not centered in front of the camera");
    require(view.right[0] < 0 && view.down[1] > 0 && view.forward[2] < 0,
            "Camera handedness or Y-down convention changed");
    const float expectedFocal = viewportHeight * .5f / std::tan(legacyHalfFovDegrees * radiansPerDegree);
    require(near(view.focalPixels, expectedFocal), "Projection FOV changed");
    const auto portrait = orbelio::cameraView(camera, viewportHeight, viewportWidth);
    const auto highDpi = orbelio::cameraView(camera, viewportWidth * 2, viewportHeight * 2);
    require(near(portrait.focalPixels, view.focalPixels) && near(highDpi.focalPixels, view.focalPixels * 2),
            "Portrait or DPI scaling changes the camera framing");
}

void gesturesAndFitHaveSeparateResponsibilities() {
    orbelio::CameraState camera;
    camera.fit(sceneCenter, sceneRadius);
    const auto initial = camera;
    camera.orbit(90, 10);
    require(camera.target == initial.target && camera.distance == initial.distance,
            "Orbit moved its target or changed distance");
    const auto rotated = camera;
    camera.pan(.1f, -.2f);
    require(camera.target != rotated.target && camera.yawDegrees == rotated.yawDegrees &&
                camera.pitchDegrees == rotated.pitchDegrees,
            "Pan changed orientation or failed to move the target");
    camera.zoom(1);
    require(camera.distance < initial.distance, "Wheel-up failed to zoom in");
    camera.zoom(-1);
    require(near(camera.distance, initial.distance), "Opposite zoom steps did not restore distance");
    camera.fit(sceneCenter, sceneRadius);
    require(camera.target == initial.target && camera.distance == initial.distance &&
                camera.yawDegrees == rotated.yawDegrees && camera.pitchDegrees == rotated.pitchDegrees,
            "Fit did not preserve orientation while restoring framing");
    camera.reset(sceneCenter, sceneRadius);
    require(camera.target == initial.target && camera.distance == initial.distance &&
                camera.yawDegrees == initial.yawDegrees && camera.pitchDegrees == initial.pitchDegrees,
            "Reset did not restore the initial camera");
}

void extremeGesturesRemainFinite() {
    orbelio::CameraState camera;
    camera.orbit(1e30f, 1e30f);
    camera.zoom(1e30f);
    require(camera.distance > 0 && std::abs(camera.pitchDegrees) < 90, "Camera bounds failed");
    camera.zoom(-1e30f);
    const auto view = orbelio::cameraView(camera, 0, 0);
    require(std::all_of(view.worldToCamera.begin(),
                        view.worldToCamera.end(),
                        [](float value) { return std::isfinite(value); }) &&
                view.focalPixels > 0,
            "Extreme input or empty viewport produced an invalid matrix");
    const auto stable = camera;
    const float invalid = std::numeric_limits<float>::quiet_NaN();
    camera.orbit(invalid, 0);
    camera.pan(0, invalid);
    camera.zoom(invalid);
    require(camera.target == stable.target && camera.distance == stable.distance &&
                camera.yawDegrees == stable.yawDegrees && camera.pitchDegrees == stable.pitchDegrees,
            "Invalid input corrupted the camera");
    camera.reset({}, 0);
    require(std::isfinite(camera.distance) && camera.distance > 0, "Degenerate bounds broke Fit");
}

void cameraAndSceneTimeHaveIndependentSnapshots() {
    orbelio::ViewportState viewport;
    auto scene = std::make_shared<orbelio::StaticScene>();
    scene->center = sceneCenter;
    scene->radius = sceneRadius;
    viewport.setScene(scene);
    const auto initial = viewport.frame(0, viewportWidth, viewportHeight);
    const auto later = viewport.frame(10, viewportWidth, viewportHeight);
    require(initial.camera.target == later.camera.target &&
                initial.camera.yawDegrees == later.camera.yawDegrees,
            "Scene time still drives the camera");
    viewport.orbitCamera(30, 10);
    viewport.panCamera(.1f, .1f);
    viewport.zoomCamera(1);
    viewport.setScene(scene);
    const auto moved = viewport.frame(0, viewportWidth, viewportHeight);
    require(moved.timestampSeconds == initial.timestampSeconds && moved.scene == initial.scene &&
                moved.camera.yawDegrees != initial.camera.yawDegrees &&
                moved.camera.target != initial.camera.target &&
                moved.camera.distance < initial.camera.distance,
            "Paused gestures changed the asset/time or same-scene assignment reset the camera");
    viewport.resetCamera();
    require(moved.camera.yawDegrees != viewport.frame(0, 1, 1).camera.yawDegrees,
            "A later reset mutated an immutable frame snapshot");
    orbelio::ViewportState other;
    require(other.frame(0, 1, 1).camera.target != initial.camera.target, "Camera leaked between viewports");
}

void freeFlightKeepsEyeAndNormalizesMovement() {
    orbelio::CameraState camera;
    camera.fit(sceneCenter, sceneRadius);
    const auto initial = orbelio::cameraView(camera, viewportWidth, viewportHeight);
    camera.freeFlight = true;
    require(orbelio::cameraView(camera, viewportWidth, viewportHeight).eye == initial.eye,
            "Mode switch moved the eye");
    camera.orbit(75, 20);
    const auto turned = orbelio::cameraView(camera, viewportWidth, viewportHeight);
    for (std::size_t axis = 0; axis < initial.eye.size(); ++axis) {
        require(near(initial.eye[axis], turned.eye[axis]), "Free look orbited around the target");
    }
    auto straight = camera;
    auto diagonal = camera;
    straight.moveLocal(0, 0, 1, .1f, false);
    diagonal.moveLocal(1, 0, 1, .1f, false);
    const auto distanceFrom = [&camera](const orbelio::CameraState& moved) {
        return std::hypot(moved.target[0] - camera.target[0],
                          moved.target[1] - camera.target[1],
                          moved.target[2] - camera.target[2]);
    };
    require(near(distanceFrom(straight), sceneRadius * .1f) &&
                near(distanceFrom(straight), distanceFrom(diagonal)),
            "Movement speed depends on diagonal input");
    auto fast = camera;
    fast.moveLocal(0, 0, 1, 100, true);
    require(near(distanceFrom(fast), distanceFrom(straight) * 4),
            "Fast movement or elapsed-time clamp failed");
    auto descending = camera;
    descending.moveLocal(0, -1, 1, .1f, false);
    require(distanceFrom(descending) <= sceneRadius * .1f + tolerance,
            "Combined forward/vertical movement exceeded maximum speed");
    const auto stable = camera;
    camera.moveLocal(0, 1, 0, std::numeric_limits<float>::infinity(), false);
    require(camera.target == stable.target, "Non-finite movement changed the camera");
    camera.freeFlight = false;
    camera.moveLocal(1, 0, 0, .1f, false);
    require(camera.target == stable.target, "Orbit mode accepted free movement");
}

void captureRequestsStayUniqueAfterCompletion() {
    orbelio::ViewportState viewport;
    viewport.requestCapture(42);
    require(viewport.nextCaptureRequest() == 43, "Capture collided with an existing request");
    viewport.requestCapture(0);
    require(viewport.nextCaptureRequest() == 44, "Completed capture ID was reused");
}

void contentRollbackKeepsCameraAndCaptureIndependent() {
    orbelio::ViewportState viewport;
    const auto first = std::make_shared<orbelio::StaticScene>();
    const auto second = std::make_shared<orbelio::StaticScene>();
    viewport.setScene(first);
    viewport.setSequenceFrame(first, .25);
    const auto content = viewport.content();
    viewport.orbitCamera(17, 4);
    const auto camera = viewport.camera();
    const auto request = viewport.nextCaptureRequest();
    viewport.setSequenceFrame(second, .5);
    const auto previousVersion = viewport.sceneVersion();
    viewport.restoreContent(content);
    const auto restored = viewport.frame(7, 640, 480);
    require(restored.scene == first && restored.timestampSeconds == .25 &&
                restored.camera.yawDegrees == camera.yawDegrees && restored.captureRequestId == request &&
                restored.sceneVersion > previousVersion,
            "Content rollback restored unrelated camera/capture state or reused an old version");
    const auto sequenceVersion = viewport.sceneVersion();
    viewport.setScene(first);
    require(viewport.frame(7, 640, 480).timestampSeconds == 7 && viewport.sceneVersion() > sequenceVersion &&
                viewport.camera().yawDegrees == camera.yawDegrees,
            "Replacing sequence time with static content reused its version or reset the camera");
}
}

namespace {
void calibratedProjectionAndOrthographicControls() {
    orbelio::CameraState camera;
    camera.intrinsics = orbelio::CameraIntrinsics{500, 300, 77, 39, 640, 480};
    camera.nearClip = .2f;
    camera.farClip = 20;
    const auto calibrated = orbelio::cameraView(camera, 1280, 960);
    require(calibrated.intrinsics == std::array<float, 4>{1000, 600, 154, 78} &&
                calibrated.depthRange == std::array<float, 2>{.2f, 20},
            "Camera calibration or clipping was not scaled correctly");
    camera.intrinsics.reset();
    camera.projection = orbelio::CameraProjection::Orthographic;
    camera.orthographicSpan = 4;
    const auto view = orbelio::cameraView(camera, viewportWidth, viewportHeight);
    require(view.intrinsics == std::array<float, 4>{150, 150, 400, 300},
            "Orthographic scale does not use the shorter image dimension");
    const auto distance = camera.distance;
    camera.zoom(1);
    require(camera.orthographicSpan < 4 && camera.distance == distance,
            "Orthographic zoom must change scale without moving the eye");
    const auto before = camera.target;
    camera.pan(.1f, .2f);
    for (std::size_t axis = 0; axis < before.size(); ++axis) {
        require(
            near(camera.target[axis],
                 before[axis] - camera.orthographicSpan * (.1f * view.right[axis] + .2f * view.down[axis])),
            "Orthographic pan does not preserve screen-space motion");
    }
    camera.intrinsics = orbelio::CameraIntrinsics{200, 200, 400, 300, 800, 600};
    camera.zoom(1);
    require(camera.intrinsics->fx > 200 && camera.intrinsics->fx == camera.intrinsics->fy,
            "Calibrated orthographic zoom did not scale both focal lengths");
}

void rigidCameraMatricesRoundTrip() {
    for (const auto pitch : {-90.f, -65.f, 0.f, 35.f, 90.f}) {
        for (const auto yaw : {-140.f, 0.f, 83.f}) {
            for (const auto roll : {-115.f, 0.f, 72.f}) {
                orbelio::CameraState state;
                state.target = {2, -3, 4};
                state.yawDegrees = yaw;
                state.pitchDegrees = pitch;
                state.rollDegrees = roll;
                const auto original = orbelio::cameraView(state, 640, 480);
                const auto restored =
                    orbelio::cameraView(orbelio::cameraFromViewMatrix(original.worldToCamera), 640, 480);
                for (std::size_t i = 0; i < original.worldToCamera.size(); ++i) {
                    require(std::abs(original.worldToCamera[i] - restored.worldToCamera[i]) < 2e-5f,
                            "Rigid camera matrix round trip changed the view");
                }
            }
        }
    }
    const auto invalid = orbelio::cameraView(orbelio::CameraState{}, 640, 480).worldToCamera;
    for (const auto index : {0u, 3u, 15u}) {
        auto changed = invalid;
        changed[index] += 2;
        bool rejected = false;
        try {
            orbelio::cameraFromViewMatrix(changed);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "Camera accepted a non-rigid view matrix");
    }
}

void invalidProjectionIsRejected() {
    for (int kind = 0; kind < 5; ++kind) {
        orbelio::CameraState state;
        if (kind == 0) {
            state.nearClip = 0;
        }
        if (kind == 1) {
            state.farClip = .001f;
        }
        if (kind == 2) {
            state.intrinsics = orbelio::CameraIntrinsics{0, 1, 0, 0, 640, 480};
        }
        if (kind == 3) {
            state.rollDegrees = std::numeric_limits<float>::quiet_NaN();
        }
        if (kind == 4) {
            state.verticalFieldOfViewDegrees = 360;
        }
        bool rejected = false;
        try {
            orbelio::cameraView(state, 640, 480);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "Camera accepted invalid projection parameters");
    }
}

void gaussianCenterSelectionKeepsOccludedSourceIds() {
    auto scene = std::make_shared<orbelio::StaticScene>();
    scene->positions = {0, 0, 1, 0, 0, -1, 0, 0, 4, 0, 0, 0};
    scene->opacityLogits = {1, 1, 1, -200};
    scene->sourceGaussians = 20;
    orbelio::FrameState frame{};
    frame.scene = std::move(scene);
    frame.width = 100;
    frame.height = 100;
    frame.camera.pitchDegrees = 0;
    frame.camera.distance = 3;
    const orbelio::SelectionRectangle box{{51, 51}, {49, 49}};
    const auto found = orbelio::selectGaussianCenters(frame, box, 4);
    require(found.status == orbelio::SelectionStatus::Complete &&
                found.sourceIndices == std::vector{0uz, 5uz},
            "Center selection dropped an occluded point, used sampled array positions, or included a culled "
            "point");
    const auto limited = orbelio::selectGaussianCenters(frame, box, 1);
    require(limited.status == orbelio::SelectionStatus::LimitExceeded && limited.sourceIndices.empty(),
            "Selection returned a partially applied result at the budget limit");
    std::stop_source stop;
    stop.request_stop();
    require(orbelio::selectGaussianCenters(frame, box, 4, stop.get_token()).status ==
                orbelio::SelectionStatus::Cancelled,
            "Selection ignored cancellation");
}

void gaussianSelectionUsesFduTimeAndSourcePages() {
    auto scene = std::make_shared<orbelio::Fdu4dScene>();
    scene->spatial.positions = {0, 0, 0, 0, 0, 0};
    scene->spatial.opacityLogits = {1, 1};
    scene->times = {0, 50};
    scene->variances = {1, 1};
    scene->velocities = {1, 0, 0, 0, 0, 0};
    scene->pageSource = std::make_shared<orbelio::FduPageSource>();
    scene->sourcePages = {3};
    orbelio::FrameState frame{};
    frame.fdu4d = std::move(scene);
    frame.width = 100;
    frame.height = 100;
    frame.camera.pitchDegrees = 0;
    frame.camera.projection = orbelio::CameraProjection::Orthographic;
    frame.camera.orthographicSpan = 2;
    const orbelio::SelectionRectangle center{{49, 49}, {51, 51}};
    const orbelio::SelectionRectangle moved{{24, 49}, {26, 51}};
    const auto initial = orbelio::selectGaussianCenters(frame, center, 4);
    frame.timestampSeconds = .5;
    const auto later = orbelio::selectGaussianCenters(frame, moved, 4);
    require(initial.sourceIndices == std::vector{3 * orbelio::FduPageSource::pageGaussians} &&
                later.sourceIndices == initial.sourceIndices &&
                orbelio::selectGaussianCenters(frame, center, 4).sourceIndices.empty(),
            "FDU center selection lost source identity or ignored conditioned coordinates");
}
}

int main() {
    try {
        defaultViewMatchesExistingConvention();
        gesturesAndFitHaveSeparateResponsibilities();
        extremeGesturesRemainFinite();
        cameraAndSceneTimeHaveIndependentSnapshots();
        freeFlightKeepsEyeAndNormalizesMovement();
        captureRequestsStayUniqueAfterCompletion();
        contentRollbackKeepsCameraAndCaptureIndependent();
        calibratedProjectionAndOrthographicControls();
        rigidCameraMatricesRoundTrip();
        invalidProjectionIsRejected();
        gaussianCenterSelectionKeepsOccludedSourceIds();
        gaussianSelectionUsesFduTimeAndSourcePages();
        std::cout << "Camera framing, gestures, limits, DPI and snapshot isolation: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
