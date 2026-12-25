#include "opening_camera.hpp"
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <algorithm>
#include <cmath>
#include <limits>

namespace orbelio {
namespace {
constexpr auto cameraDocumentLimit = 16 * 1024;
constexpr float maximumCoordinate = 1e30f;
constexpr auto coordinates = "right/down/forward camera axes; world up is -Y";

QString keyForModel(const QString& path) {
    const QFileInfo source(path);
    auto identity = source.canonicalFilePath();
    if (identity.isEmpty()) {
        identity = source.absoluteFilePath();
    }
    return "openingCamera/" +
           QString::fromLatin1(
               QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QJsonArray lensValues(const CameraIntrinsics& lens) {
    return {lens.fx, lens.fy, lens.cx, lens.cy, double(lens.width), double(lens.height)};
}

QJsonObject storedCamera(const CameraState& camera) {
    QJsonObject result{
        {"schema", "orbelio.opening-camera"},
        {"version", 1},
        {"mode", camera.freeFlight ? "free" : "orbit"},
        {"target", QJsonArray{camera.target[0], camera.target[1], camera.target[2]}},
        {"distance", camera.distance},
        {"yawDegrees", camera.yawDegrees},
        {"pitchDegrees", camera.pitchDegrees},
        {"rollDegrees", camera.rollDegrees},
        {"verticalFieldOfViewDegrees", camera.verticalFieldOfViewDegrees},
        {"sceneRadius", camera.sceneRadius},
        {"model", camera.projection == CameraProjection::Orthographic ? "orthographic" : "pinhole"},
        {"nearClip", camera.nearClip},
        {"orthographicSpan", camera.orthographicSpan}};
    if (camera.farClip) {
        result["farClip"] = *camera.farClip;
    }
    if (camera.intrinsics) {
        result["lens"] = lensValues(*camera.intrinsics);
    }
    return result;
}

float real(QJsonValue value) {
    const auto number = value.toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(number) || std::abs(number) > maximumCoordinate) {
        throw std::invalid_argument("Invalid camera number");
    }
    return float(number);
}

std::uint32_t pixels(QJsonValue value) {
    const auto number = value.toDouble();
    if (number < 1 || number > std::numeric_limits<std::uint32_t>::max() || std::trunc(number) != number) {
        throw std::invalid_argument("Invalid camera dimensions");
    }
    return std::uint32_t(number);
}

CameraState parsePose(const QJsonObject& document) {
    CameraState camera;
    const auto target = document["target"].toArray();
    if (target.size() != camera.target.size() ||
        (document["mode"] != "orbit" && document["mode"] != "free")) {
        throw std::invalid_argument("Invalid camera pose");
    }
    for (std::size_t axis = 0; axis < camera.target.size(); ++axis) {
        camera.target[axis] = real(target[qsizetype(axis)]);
    }
    camera.freeFlight = document["mode"] == "free";
    camera.distance = real(document["distance"]);
    camera.yawDegrees = real(document["yawDegrees"]);
    camera.pitchDegrees = real(document["pitchDegrees"]);
    camera.rollDegrees = real(document["rollDegrees"]);
    camera.verticalFieldOfViewDegrees = real(document["verticalFieldOfViewDegrees"]);
    camera.sceneRadius = real(document["sceneRadius"]);
    if (camera.distance <= 0 || camera.sceneRadius <= 0 || std::abs(camera.pitchDegrees) > 90) {
        throw std::invalid_argument("Invalid camera pose extent");
    }
    return camera;
}

void parseProjection(CameraState& camera, const QJsonObject& projection) {
    if (projection["model"] == "orthographic") {
        camera.projection = CameraProjection::Orthographic;
    } else if (projection["model"] != "pinhole") {
        throw std::invalid_argument("Unknown projection");
    }
    camera.orthographicSpan = real(projection["orthographicSpan"]);
    camera.nearClip = real(projection["nearClip"]);
    const auto far = projection["farClip"];
    if (!far.isUndefined() && !far.isNull()) {
        camera.farClip = real(far);
    }
    if (camera.orthographicSpan <= 0) {
        throw std::invalid_argument("Invalid orthographic span");
    }
}

CameraIntrinsics parseLens(const QJsonArray& lens) {
    if (lens.size() != 6) {
        throw std::invalid_argument("Invalid camera lens");
    }
    return {real(lens[0]), real(lens[1]), real(lens[2]), real(lens[3]), pixels(lens[4]), pixels(lens[5])};
}

std::optional<CameraState> parseCamera(const QByteArray& bytes, bool authored) {
    if (bytes.size() > cameraDocumentLimit) {
        return {};
    }
    const auto document = QJsonDocument::fromJson(bytes).object();
    const auto version = document["version"].toInt();
    if (authored ? document["schema"] != "orbelio.camera" || (version != 1 && version != 2) ||
                       document["coordinates"] != coordinates
                 : document["schema"] != "orbelio.opening-camera" || version != 1) {
        return {};
    }
    try {
        auto camera = parsePose(document);
        const auto projection = authored ? document["projection"].toObject() : document;
        parseProjection(camera, projection);
        if (authored && document["fovAxis"] == "calibrated intrinsics") {
            const auto size = document["viewportPixels"].toArray();
            if (size.size() != 2) {
                return {};
            }
            camera.intrinsics = parseLens({projection["fx"],
                                           projection["fy"],
                                           projection["cx"],
                                           projection["cy"],
                                           size.at(0),
                                           size.at(1)});
        } else if (!authored && document.contains("lens")) {
            camera.intrinsics = parseLens(document["lens"].toArray());
        }
        const auto view = cameraView(camera, 640, 480);
        if (std::ranges::all_of(view.worldToCamera, [](float value) { return std::isfinite(value); })) {
            return camera;
        }
    } catch (const std::invalid_argument&) {
    }
    return {};
}
}

std::optional<CameraState> savedOpeningCamera(const QString& path) {
    if (path.isEmpty()) {
        return {};
    }
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Orbelio", "Viewer");
    settings.setFallbacksEnabled(false);
    return parseCamera(settings.value(keyForModel(path)).toByteArray(), false);
}

std::optional<CameraState> authoredOpeningCamera(const QString& path) {
    const QFileInfo info(path + ".camera.json");
    if (info.isSymLink() || info.isJunction() || !info.isFile()) {
        return {};
    }
    QFile source(info.filePath());
    if (!source.open(QIODevice::ReadOnly)) {
        return {};
    }
    return parseCamera(source.read(cameraDocumentLimit + 1), true);
}

bool setSavedOpeningCamera(const QString& path, const std::optional<CameraState>& camera) {
    if (path.isEmpty()) {
        return false;
    }
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Orbelio", "Viewer");
    settings.setFallbacksEnabled(false);
    const auto key = keyForModel(path);
    if (camera) {
        const auto bytes = QJsonDocument(storedCamera(*camera)).toJson(QJsonDocument::Compact);
        if (!parseCamera(bytes, false)) {
            return false;
        }
        settings.setValue(key, bytes);
    } else {
        settings.remove(key);
    }
    settings.sync();
    return settings.status() == QSettings::NoError;
}
}
