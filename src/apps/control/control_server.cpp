#include "control_server.hpp"
#include <app_model.hpp>
#include <camera_tools.hpp>
#include <viewport_bridge.hpp>
#include <QBuffer>
#include <QCryptographicHash>
#include <QImage>
#include <QJsonArray>
#include <QFileInfo>
#include <QDir>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace orbelio {
namespace {
constexpr qsizetype maximumRequestBytes = 8192;
constexpr std::size_t maximumClients = 8;
constexpr int connectionDeadlineMs = 5000;
constexpr int operationDeadlineMs = 15000;
constexpr int openDeadlineMs = 60000;
constexpr std::size_t retainedOperations = 128;
constexpr auto viewportId = "main";
constexpr auto schemaVersion = "1.0";
constexpr auto renderMethod = "orbelio_set_render_settings";
constexpr auto seekMethod = "orbelio_seek";
constexpr auto playbackMethod = "orbelio_set_playback";
constexpr auto openMethod = "orbelio_open_scene";
constexpr auto unloadMethod = "orbelio_unload_scene";
constexpr auto cancelMethod = "orbelio_cancel_operation";
constexpr auto modelRootId = "models";
constexpr auto outputRootId = "artifacts";
constexpr auto captureMethod = "orbelio_capture_viewport";
constexpr auto exportMethod = "orbelio_export_camera";
constexpr auto artifactMethod = "orbelio_get_artifact";
constexpr std::size_t maxCaptureBytes = 32 * 1024 * 1024;
constexpr qsizetype maxArtifactBytes = 8 * 1024 * 1024;
constexpr std::size_t retainedArtifacts = 4;
constexpr std::size_t rgbaChannels = 4;

bool isReservedDeviceName(const QString& segment) {
    const auto dot = segment.indexOf('.');
    const auto stem = (dot >= 0 ? segment.left(dot) : segment).toUpper();
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") {
        return true;
    }
    if (stem.size() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT"))) {
        const auto digit = stem[3];
        return digit >= '1' && digit <= '9';
    }
    return false;
}

QString cleanRelativePath(QString relative) {
    relative.replace('\\', '/');
    const auto segments = relative.split('/');
    if (relative.size() > 1024 || relative.contains(':') || relative.contains(QChar(0)) ||
        std::ranges::any_of(segments, [](const QString& part) {
            return part.isEmpty() || part == "." || part == ".." || part.endsWith('.') ||
                   part.endsWith(' ') || isReservedDeviceName(part);
        })) {
        return {};
    }
    return relative;
}

bool underRoot(const QString& root, const QString& path) {
    const QString prefix = root.endsWith('/') ? root : root + '/';
#ifdef Q_OS_WIN
    return path.startsWith(prefix, Qt::CaseInsensitive);
#else
    return path.startsWith(prefix);
#endif
}

bool sameRoot(const QString& root, const QString& path) {
#ifdef Q_OS_WIN
    return path.compare(root, Qt::CaseInsensitive) == 0;
#else
    return path == root;
#endif
}

bool redirectedPath(const QString& root, const QString& relative) {
    QString path = root;
    for (const auto& component : relative.split('/')) {
        path = QDir(path).filePath(component);
        const QFileInfo part(path);
        if (part.isSymLink() || part.isJunction()) {
            return true;
        }
    }
    return false;
}

bool modelSidecarsStayInRoot(const QString& root, const QString& path) {
    for (const auto* suffix : {".camera.json", ".orbelio-edits"}) {
        const QFileInfo sidecar(path + suffix);
        if (sidecar.isSymLink() || sidecar.isJunction() ||
            (sidecar.exists() && (!sidecar.isFile() || !underRoot(root, sidecar.canonicalFilePath())))) {
            return false;
        }
    }
    return true;
}

QString allowedModelPath(const QString& root, const QString& requested) {
    const auto relative = cleanRelativePath(requested);
    if (relative.isEmpty() || redirectedPath(root, relative)) {
        return {};
    }
    const QFileInfo source(QDir(root).filePath(relative));
    const auto path = source.canonicalFilePath();
    const QStringList formats{"ply", "fdu4d", "spz", "splat", "ksplat", "npz"};
    return underRoot(root, path) && source.isFile() &&
                   formats.contains(QFileInfo(path).suffix(), Qt::CaseInsensitive) &&
                   modelSidecarsStayInRoot(root, path)
               ? path
               : QString{};
}

QString allowedOutputPath(const QString& root, const QString& requested, const QString& suffix) {
    const auto relative = cleanRelativePath(requested);
    if (relative.isEmpty() || redirectedPath(root, relative)) {
        return {};
    }
    const QFileInfo file(QDir(root).filePath(relative));
    const auto parent = file.dir().canonicalPath();
    const auto path = QDir(parent).filePath(file.fileName());
    const QFileInfo destination(path);
    if ((!sameRoot(root, parent) && !underRoot(root, parent)) || !QFileInfo(parent).isDir() ||
        destination.isSymLink() || destination.isJunction() ||
        (destination.exists() && !destination.isFile()) ||
        file.suffix().compare(suffix, Qt::CaseInsensitive)) {
        return {};
    }
    return path;
}

bool writeArtifact(const QString& path, const QByteArray& bytes, bool overwrite) {
    if (overwrite) {
        QSaveFile output(path);
        return output.open(QIODevice::WriteOnly) && output.write(bytes) == bytes.size() && output.commit();
    }
    QTemporaryFile output(QFileInfo(path).dir().filePath(".orbelio-XXXXXX"));
    if (!output.open() || output.write(bytes) != bytes.size() || !output.flush() || !output.rename(path)) {
        return false;
    }
    output.setAutoRemove(false);
    return true;
}

QByteArray encodePng(const FrameCapture& image) {
    QByteArray png;
    QBuffer buffer(&png);
    const QImage view(image.rgba.data(),
                      int(image.width),
                      int(image.height),
                      int(image.width * rgbaChannels),
                      QImage::Format_RGBA8888);
    return buffer.open(QIODevice::WriteOnly) && view.save(&buffer, "PNG") ? png : QByteArray{};
}

QString newId() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

QJsonObject success(QJsonObject payload) {
    payload["schemaVersion"] = schemaVersion;
    payload["ok"] = true;
    return payload;
}

bool isRetryableError(std::string_view code) {
    return code == "BUSY" || code == "CONFLICT" || code == "STALE_SCENE" || code == "SNAPSHOT_EXPIRED";
}

QJsonObject failure(const char* code, const char* message) {
    return {{"schemaVersion", schemaVersion},
            {"ok", false},
            {"error",
             QJsonObject{{"code", code},
                         {"message", message},
                         {"retryable", isRetryableError(code)},
                         {"traceId", newId()}}}};
}

bool allowedKeys(const QJsonObject& object, std::initializer_list<QStringView> names) {
    for (auto entry = object.begin(); entry != object.end(); ++entry) {
        if (std::ranges::find(names, QStringView(entry.key())) == names.end()) {
            return false;
        }
    }
    return true;
}

bool validId(const QString& id) { return !id.isEmpty() && id.size() <= 128; }

bool cameraMethod(const QString& method) {
    return method == "orbelio_set_camera" || method == "orbelio_fit_camera" ||
           method == "orbelio_reset_camera";
}

std::optional<CameraState> requestedCamera(const QJsonObject& values, CameraState current) {
    if (!allowedKeys(values,
                     {u"target", u"distance", u"yawDegrees", u"pitchDegrees", u"fovDegrees", u"mode"})) {
        return {};
    }
    const auto target = values["target"].toArray();
    const auto mode = values["mode"].toString();
    const auto number = [](const QJsonValue& value) {
        return value.toDouble(std::numeric_limits<double>::quiet_NaN());
    };
    const auto distance = number(values["distance"]);
    const auto yaw = number(values["yawDegrees"]);
    const auto pitch = number(values["pitchDegrees"]);
    const auto fov = number(values["fovDegrees"]);
    if (target.size() != 3 || (mode != "orbit" && mode != "free") || !(distance > 0 && distance <= 1e10) ||
        !(std::abs(yaw) <= 1e10) || !(pitch >= -89 && pitch <= 89) || !(fov > 0 && fov < 180)) {
        return {};
    }
    for (std::size_t axis = 0; axis < current.target.size(); ++axis) {
        const auto value = number(target[qsizetype(axis)]);
        if (!(std::abs(value) <= 1e10)) {
            return {};
        }
        current.target[axis] = float(value);
    }
    current.distance = float(distance);
    current.yawDegrees = float(std::remainder(yaw, 360));
    current.pitchDegrees = float(pitch);
    current.verticalFieldOfViewDegrees = float(fov);
    current.freeFlight = mode == "free";
    current.projection = CameraProjection::Perspective;
    current.intrinsics.reset();
    return current.distance > 0 ? std::optional(current) : std::nullopt;
}

QJsonObject requestedFields(const QJsonObject& fields, const QJsonValue& requested) {
    if (requested.isUndefined()) {
        return fields;
    }
    auto result = QJsonObject{};
    for (const auto& field : requested.toArray()) {
        const auto name = field.toString();
        if (fields.contains(name)) {
            result[name] = fields[name];
        }
    }
    return result;
}

bool stringList(const QJsonValue& value, qsizetype limit) {
    if (value.isUndefined()) {
        return true;
    }
    if (!value.isArray()) {
        return false;
    }
    const auto values = value.toArray();
    return values.size() <= limit && std::ranges::all_of(values, [](const QJsonValue& item) {
               return item.isString() && !item.toString().isEmpty() && item.toString().size() <= 128;
           });
}

QJsonObject cameraPose(const CameraState& state) {
    QJsonObject result{
        {"target", QJsonArray{state.target[0], state.target[1], state.target[2]}},
        {"distance", state.distance},
        {"yawDegrees", state.yawDegrees},
        {"pitchDegrees", state.pitchDegrees},
        {"rollDegrees", state.rollDegrees},
        {"fovDegrees", state.verticalFieldOfViewDegrees},
        {"mode", state.freeFlight ? "free" : "orbit"},
        {"projection", state.projection == CameraProjection::Perspective ? "pinhole" : "orthographic"},
        {"orthographicSpan", state.orthographicSpan},
        {"nearClip", state.nearClip},
        {"sceneRadius", state.sceneRadius}};
    if (state.farClip) {
        result["farClip"] = *state.farClip;
    }
    if (state.intrinsics) {
        const auto& lens = *state.intrinsics;
        result["intrinsics"] = QJsonObject{{"fx", lens.fx},
                                           {"fy", lens.fy},
                                           {"cx", lens.cx},
                                           {"cy", lens.cy},
                                           {"width", qint64(lens.width)},
                                           {"height", qint64(lens.height)}};
    }
    return result;
}

QJsonObject settingsFor(const RenderSettings& settings) {
    return {
        {"maxGaussians", qint64(settings.maxGaussians)},
        {"uploadGaussiansPerFrame", qint64(settings.uploadGaussiansPerFrame)},
        {"attributeView", int(settings.attributeView)},
        {"attributeMinimum", settings.attributeMinimum},
        {"attributeMaximum", settings.attributeMaximum},
        {"outputs", int(settings.outputs)},
        {"background", QJsonArray{settings.background[0], settings.background[1], settings.background[2]}},
        {"rasterMode", int(settings.rasterMode)},
        {"tilePairCapacity", qint64(settings.tilePairCapacity)},
        {"tileBinningWidth", qint64(settings.tileBinningWidth)},
        {"separateShading", settings.separateShading},
        {"gpuPreviewBytes", QString::number(settings.gpuPreviewBytes)},
        {"sequencePreview", settings.sequencePreview}};
}
}

ControlServer::ControlServer(AppModel& model,
                             ViewportState& viewport,
                             ViewportBridge& bridge,
                             IExecutor& worker,
                             IExecutor& completions,
                             const Permissions& permissions)
    : model_(model), viewport_(viewport), bridge_(bridge), worker_(worker), completions_(completions),
      cameraWrites_(permissions.cameraWrites || permissions.renderWrites || !permissions.sceneRoot.isEmpty()),
      renderWrites_(permissions.renderWrites || !permissions.sceneRoot.isEmpty()),
      sceneRoot_(permissions.sceneRoot.isEmpty() ? QString{}
                                                 : QFileInfo(permissions.sceneRoot).canonicalFilePath()),
      outputRoot_(permissions.outputRoot.isEmpty() ? QString{}
                                                   : QFileInfo(permissions.outputRoot).canonicalFilePath()),
      instanceId_(newId()), endpoint_(QString("Orbelio-") +
                                      (!sceneRoot_.isEmpty() ? "model-"
                                       : renderWrites_       ? "viewport-"
                                       : cameraWrites_       ? "camera-"
                                                             : "") +
                                      (outputRoot_.isEmpty() ? "" : "artifact-") + "control-" + instanceId_),
      sceneId_(viewport.hasScene() ? newId() : QString{}), observedCamera_(viewport.camera()),
      observedRender_(viewport.renderSettings()) {
#if !defined(Q_OS_WIN) && !defined(Q_OS_LINUX)
    throw std::runtime_error("User-restricted local inspection is currently available on Windows and Linux");
#endif
    if (!permissions.sceneRoot.isEmpty() && (sceneRoot_.isEmpty() || !QFileInfo(sceneRoot_).isDir())) {
        throw std::invalid_argument("Local model control requires an existing directory");
    }
    if (!permissions.outputRoot.isEmpty() && (outputRoot_.isEmpty() || !QFileInfo(outputRoot_).isDir())) {
        throw std::invalid_argument("Local artifact control requires an existing directory");
    }
    QObject::connect(&model_, &AppModel::sceneChanged, &server_, [this] {
        sceneId_ = viewport_.hasScene() ? newId() : QString{};
        completed_.reset();
        if (pending_) {
            if (model_.lastRenderFailure() == RenderFailure::DeviceLost) {
                finishOperation("failed", "DEVICE_LOST", "The Vulkan device was lost");
            } else if (!pending_->sceneGeneration) {
                finishOperation("superseded", "STALE_SCENE", "The viewport scene changed");
            }
        }
        observeCamera();
        observeRender();
    });
    QObject::connect(&model_, &AppModel::changed, &server_, [this] { observeScene(); });
    QObject::connect(&bridge, &ViewportBridge::frameRequested, &server_, [this] { observeCamera(); });
    QObject::connect(&model_, &AppModel::renderSettingsChanged, &server_, [this] { observeRender(); });
    QObject::connect(
        &model_.sequencePlayer(), &SequencePlayer::changed, &server_, [this] { observeTimeline(); });
    QObject::connect(
        &bridge, &ViewportBridge::frameCompleted, &server_, [this](const auto& report, const QString& error) {
            acceptCapture(report, error);
            const auto& frame = report.frame;
            const bool matches =
                pending_ && pending_->method != captureMethod && pending_->method != exportMethod &&
                report.viewportSnapshot && report.viewportSnapshot->renderSerial > pending_->floor &&
                (pending_->sceneGeneration ? *pending_->sceneGeneration == model_.loadGeneration()
                 : pending_->seekTime      ? report.viewportSnapshot->timestampSeconds == *pending_->seekTime
                 : pending_->method == renderMethod
                     ? report.viewportSnapshot->renderSettings == viewport_.renderSettings()
                     : cameraMethod(pending_->method) &&
                           report.viewportSnapshot->camera == viewport_.camera());
            if (error.isEmpty() && report.viewportSnapshot && frame.gaussianCount &&
                frame.sceneVersion == viewport_.sceneVersion()) {
                completed_ = Completed{*report.viewportSnapshot, frame};
                completed_->frame.capture.reset();
                if (matches &&
                    (!pending_->sceneGeneration ||
                     (pending_->method == openMethod && model_.loadState() == "Ready")) &&
                    (!pending_->seekTime || (model_.sequencePlayer().frameTime() == *pending_->seekTime &&
                                             (pending_->request["readyLevel"] == "first_frame"
                                                  ? frame.submittedGaussians != 0
                                                  : !frame.refining && !model_.sequencePlayer().busy())))) {
                    finishOperation("succeeded");
                }
            } else if (matches && frame.sceneVersion == viewport_.sceneVersion() && error.isEmpty() &&
                       pending_->method == unloadMethod && !viewport_.hasScene() && !frame.gaussianCount) {
                finishOperation("succeeded");
            } else if (matches && frame.sceneVersion == viewport_.sceneVersion() && !error.isEmpty()) {
                finishOperation("failed",
                                frame.failure == RenderFailure::DeviceLost ? "DEVICE_LOST"
                                : frame.failure == RenderFailure::Capacity ? "BUDGET_EXCEEDED"
                                                                           : "CONFLICT",
                                "The Viewer could not complete the requested frame");
            }
        });
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    server_.setMaxPendingConnections(int(maximumClients));
    QObject::connect(&server_, &QLocalServer::newConnection, &server_, [this] { acceptConnections(); });
    if (!server_.listen(endpoint_)) {
        throw std::runtime_error(server_.errorString().toStdString());
    }
}

ControlServer::~ControlServer() {
    if (captureId_ && viewport_.captureRequestId() == captureId_) {
        viewport_.requestCapture(0);
    }
    for (auto& waiter : operationWaiters_) {
        if (waiter.socket) {
            waiter.socket->abort();
            waiter.socket->deleteLater();
        }
    }
    operationWaiters_.clear();
}

void ControlServer::acceptConnections() {
    while (auto* connection = server_.nextPendingConnection()) {
        if (clients_ >= maximumClients) {
            connection->abort();
            connection->deleteLater();
            continue;
        }
        ++clients_;
        connection->setReadBufferSize(maximumRequestBytes + 1);
        QObject::connect(connection, &QObject::destroyed, &server_, [this] {
            if (clients_ > 0) {
                --clients_;
            }
        });
        QObject::connect(connection, &QLocalSocket::disconnected, connection, &QObject::deleteLater);
        QObject::connect(
            connection, &QLocalSocket::readyRead, &server_, [this, connection] { receive(*connection); });
        QTimer::singleShot(connectionDeadlineMs, connection, [connection] {
            if (!connection->property("answered").toBool()) {
                connection->abort();
                connection->deleteLater();
            }
        });
        receive(*connection);
        if (connection->state() == QLocalSocket::UnconnectedState) {
            connection->deleteLater();
        }
    }
}

void ControlServer::sendReply(QLocalSocket& connection, const QJsonObject& reply) {
    if (connection.property("replied").toBool() || connection.state() == QLocalSocket::UnconnectedState) {
        return;
    }
    connection.setProperty("replied", true);
    connection.write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
    connection.disconnectFromServer();
}

bool ControlServer::deferOperationWait(QLocalSocket& connection, const QJsonObject& request) {
    if (!(cameraWrites_ || !outputRoot_.isEmpty()) ||
        request["method"].toString() != "orbelio_get_operation" || !request["arguments"].isObject() ||
        !allowedKeys(request, {u"method", u"arguments"})) {
        return false;
    }
    const auto args = request["arguments"].toObject();
    const auto id = args["operationId"].toString();
    const auto waitValue = args["waitMs"];
    if (args["instanceId"] != instanceId_ || !validId(id) ||
        !allowedKeys(args, {u"instanceId", u"operationId", u"waitMs"}) || waitValue.isUndefined() ||
        !waitValue.isDouble()) {
        return false;
    }
    const double rawWait = waitValue.toDouble(-1.);
    if (!std::isfinite(rawWait) || rawWait <= 0. || rawWait > 30000. || std::floor(rawWait) != rawWait) {
        return false;
    }
    if (!pending_ || pending_->id != id) {
        return false;
    }
    const int waitMs = int(rawWait);
    const QPointer<QLocalSocket> socket(&connection);
    operationWaiters_.push_back({socket, id});
    QTimer::singleShot(waitMs, &connection, [this, socket, id] {
        if (!socket || socket->property("replied").toBool()) {
            return;
        }
        std::erase_if(operationWaiters_,
                      [&](const OperationWaiter& w) { return !w.socket || w.socket == socket; });
        const auto known = std::ranges::find(operations_, id, &Operation::id);
        const auto reply = known == operations_.end()
                               ? failure("INVALID_REQUEST", "The operation is unknown or expired")
                               : success({{"operation", known->result}});
        sendReply(*socket, reply);
    });
    return true;
}

void ControlServer::notifyOperationWaiters(const QString& operationId) {
    if (operationWaiters_.empty()) {
        return;
    }
    const auto known = std::ranges::find(operations_, operationId, &Operation::id);
    const auto reply = known == operations_.end()
                           ? failure("INVALID_REQUEST", "The operation is unknown or expired")
                           : success({{"operation", known->result}});
    std::vector<QPointer<QLocalSocket>> matched;
    std::erase_if(operationWaiters_, [&](const OperationWaiter& waiter) {
        if (!waiter.socket || waiter.socket->property("replied").toBool()) {
            return true;
        }
        if (waiter.operationId == operationId) {
            matched.push_back(waiter.socket);
            return true;
        }
        return false;
    });
    for (const auto& socket : matched) {
        if (socket) {
            sendReply(*socket, reply);
        }
    }
}

void ControlServer::receive(QLocalSocket& connection) {
    if (connection.property("answered").toBool() ||
        (!connection.canReadLine() && connection.bytesAvailable() <= maximumRequestBytes)) {
        return;
    }
    connection.setProperty("answered", true);
    const auto line = connection.readLine(maximumRequestBytes + 2);
    const auto document = QJsonDocument::fromJson(line);
    QJsonObject reply;
    if (line.size() > maximumRequestBytes || !line.endsWith('\n') || !document.isObject()) {
        reply = failure("INVALID_REQUEST", "Expected one bounded JSON request");
    } else {
        const auto request = document.object();
        if (deferOperationWait(connection, request)) {
            return;
        }
        try {
            reply = dispatch(request);
        } catch (const std::exception&) {
            reply = failure("CONFLICT", "The Viewer could not complete the local control command");
        }
    }
    sendReply(connection, reply);
}

QJsonObject ControlServer::dispatch(const QJsonObject& request) {
    const auto method = request["method"].toString();
    if (method.isEmpty() || !request["arguments"].isObject() ||
        !allowedKeys(request, {u"method", u"arguments"})) {
        return failure("INVALID_REQUEST", "Expected method and arguments");
    }
    const auto args = request["arguments"].toObject();
    if (method == "orbelio_list_instances") {
        if (!args.isEmpty()) {
            return failure("INVALID_REQUEST", "Instance discovery takes no arguments");
        }
        return success(
            {{"instances",
              QJsonArray{QJsonObject{{"instanceId", instanceId_}, {"displayName", "Orbelio Viewer"}}}}});
    }
    if (args["instanceId"] != instanceId_) {
        return failure("INSTANCE_EXPIRED", "Discover the current Viewer instance again");
    }
    if (method == "orbelio_get_context") {
        return context(args);
    }
    if (method == "orbelio_get_scene") {
        return scene(args);
    }
    if (method == "orbelio_get_performance") {
        return performance(args);
    }
    if (cameraWrites_ && cameraMethod(method)) {
        return changeCamera(method, args);
    }
    if (renderWrites_ && method == renderMethod) {
        return changeRender(args);
    }
    if (renderWrites_ && (method == seekMethod || method == playbackMethod)) {
        return changeTimeline(method, args);
    }
    if (!sceneRoot_.isEmpty() && (method == openMethod || method == unloadMethod)) {
        return changeScene(method, args);
    }
    if (!sceneRoot_.isEmpty() && method == cancelMethod) {
        return cancelOperation(args);
    }
    if (!outputRoot_.isEmpty() && (method == captureMethod || method == exportMethod)) {
        return createArtifact(method, args);
    }
    if (!outputRoot_.isEmpty() && method == artifactMethod) {
        return getArtifact(args);
    }
    if ((cameraWrites_ || !outputRoot_.isEmpty()) && method == "orbelio_get_operation") {
        return getOperation(args);
    }
    return failure("ACCESS_DENIED", "This local endpoint does not authorize the requested command");
}

void ControlServer::observeCamera() {
    if (observedCamera_ != viewport_.camera()) {
        observedCamera_ = viewport_.camera();
        ++cameraRevision_;
        if (pending_ && cameraMethod(pending_->method)) {
            finishOperation("superseded", "CONFLICT", "The viewport camera changed before GPU completion");
        }
    }
}

void ControlServer::observeTimeline() {
    auto& player = model_.sequencePlayer();
    if (pending_ && pending_->seekTime) {
        if (player.commandRevision() != pending_->revision) {
            finishOperation("superseded", "CONFLICT", "The timeline changed before Seek completed");
        } else if (!player.error().isEmpty()) {
            const auto failureKind = model_.lastRenderFailure();
            finishOperation("failed",
                            failureKind == RenderFailure::DeviceLost ? "DEVICE_LOST"
                            : failureKind == RenderFailure::Capacity ? "BUDGET_EXCEEDED"
                                                                     : "CONFLICT",
                            "The requested timeline frame could not be loaded");
        }
    }
}

void ControlServer::observeRender() {
    if (observedRender_ != viewport_.renderSettings()) {
        observedRender_ = viewport_.renderSettings();
        ++renderRevision_;
        if (pending_ && pending_->method == renderMethod) {
            finishOperation("superseded", "CONFLICT", "The render settings changed before GPU completion");
        }
    }
}

QJsonObject ControlServer::getOperation(const QJsonObject& args) const {
    const auto id = args["operationId"].toString();
    const auto waitValue = args["waitMs"];
    bool validWait = waitValue.isUndefined();
    if (!validWait && waitValue.isDouble()) {
        const double raw = waitValue.toDouble(-1.);
        validWait = std::isfinite(raw) && raw >= 0. && raw <= 30000. && std::floor(raw) == raw;
    }
    if (!validId(id) || !allowedKeys(args, {u"instanceId", u"operationId", u"waitMs"}) || !validWait) {
        return failure("INVALID_REQUEST", "Expected an operation ID and valid waitMs (0..30000)");
    }
    const auto known = std::ranges::find(operations_, id, &Operation::id);
    if (known == operations_.end()) {
        return failure("INVALID_REQUEST", "The operation is unknown or expired");
    }
    return success({{"operation", known->result}});
}

void ControlServer::finishOperation(const char* status, const char* errorCode, const char* message) {
    if (!pending_) {
        return;
    }
    auto& operation = pending_->result;
    operation["status"] = status;
    operation.remove("pollAfterMs");
    if (errorCode) {
        operation["error"] = failure(errorCode, message)["error"];
    } else if (std::string_view(status) == "succeeded") {
        auto result = operation["result"].toObject();
        if (completed_ && pending_->method != unloadMethod && pending_->method != captureMethod &&
            pending_->method != exportMethod) {
            result["snapshot"] = completedSnapshot();
        }
        if (pending_->sceneGeneration) {
            result["target"] = target();
        }
        if (pending_->seekTime) {
            result["timeline"] = timeline();
        }
        operation["result"] = result;
    }
    if (captureId_ && viewport_.captureRequestId() == captureId_) {
        viewport_.requestCapture(0);
    }
    captureId_ = 0;
    captureSource_.reset();
    const auto finishedId = pending_->id;
    pending_ = nullptr;
    notifyOperationWaiters(finishedId);
}

QJsonObject ControlServer::changeCamera(const QString& method, const QJsonObject& args) {
    const auto id = args["requestId"].toString();
    const auto expected = args["expectedCameraRevision"].toString();
    const bool set = method == "orbelio_set_camera";
    if (!validId(id) || !validId(expected) ||
        !allowedKeys(
            args,
            {u"instanceId", u"sceneId", u"viewportId", u"requestId", u"expectedCameraRevision", u"camera"}) ||
        (set ? !args["camera"].isObject() : !args["camera"].isUndefined())) {
        return failure("INVALID_REQUEST", "Invalid camera request");
    }
    if (const auto blocked = admission(method, args)) {
        return *blocked;
    }
    observeCamera();
    if (expected != QString::number(cameraRevision_)) {
        return failure("CONFLICT", "The camera revision changed");
    }
    if (set) {
        const auto camera = requestedCamera(args["camera"].toObject(), viewport_.camera());
        if (!camera) {
            return failure("INVALID_REQUEST", "Invalid camera pose");
        }
        try {
            cameraView(*camera, completed_->frame.viewportWidth, completed_->frame.viewportHeight);
        } catch (const std::invalid_argument&) {
            return failure("INVALID_REQUEST", "Camera pose exceeds the viewport projection range");
        }
        viewport_.setCamera(*camera);
    } else if (method == "orbelio_fit_camera") {
        viewport_.fitCamera();
    } else {
        viewport_.resetCamera();
    }
    observeCamera();
    const auto result = acknowledge(method, args, "cameraRevision", cameraRevision_);
    bridge_.refreshCamera();
    return result;
}

std::optional<QJsonObject> ControlServer::replay(const QString& method, const QJsonObject& args) const {
    for (const auto& known : operations_) {
        if (known.request["requestId"] == args["requestId"]) {
            return known.method == method && known.request == args
                       ? success({{"operation", known.result}})
                       : failure("CONFLICT", "Request ID already identifies a different command");
        }
    }
    return {};
}

std::optional<QJsonObject> ControlServer::admission(const QString& method,
                                                    const QJsonObject& args,
                                                    bool replaceSeek) {
    if (const auto prior = replay(method, args)) {
        return prior;
    }
    if (sceneId_.isEmpty() || args["sceneId"] != sceneId_ || args["viewportId"] != viewportId) {
        return failure("STALE_SCENE", "The requested viewport or scene is no longer current");
    }
    if (model_.isLoading() || !viewport_.hasScene() || !completed_ ||
        (pending_ && !(replaceSeek && pending_->seekTime))) {
        return failure("BUSY", "Wait for the viewport or pending operation");
    }
    return {};
}

QJsonObject ControlServer::acknowledge(const QString& method,
                                       const QJsonObject& args,
                                       const char* revision,
                                       quint64 value,
                                       std::optional<double> seekTime) {
    if (operations_.size() == retainedOperations) {
        operations_.pop_front();
    }
    const auto operationId = newId();
    const bool applied = method == playbackMethod;
    QJsonObject details{{revision, QString::number(value)}};
    if (applied) {
        details["timeline"] = timeline();
    }
    operations_.push_back({operationId,
                           method,
                           args,
                           {{"operationId", operationId},
                            {"status", applied ? "succeeded" : "applied"},
                            {"completionTarget",
                             applied                                             ? "applied"
                             : seekTime                                          ? "timeline"
                             : method == openMethod                              ? "first_frame"
                             : method == unloadMethod                            ? "released"
                             : method == captureMethod || method == exportMethod ? "artifact"
                                                                                 : "snapshot"},
                            {"result", details}},
                           bridge_.renderSerial(),
                           seekTime,
                           value});
    if (applied) {
        return success({{"operation", operations_.back().result}});
    }
    pending_ = &operations_.back();
    pending_->result["pollAfterMs"] = 40;
    QTimer::singleShot(
        method == openMethod ? openDeadlineMs : operationDeadlineMs, &server_, [this, operationId] {
            if (pending_ && pending_->id == operationId) {
                const auto generation =
                    pending_->method == openMethod ? pending_->sceneGeneration : std::nullopt;
                const auto previous = pending_->previousSceneId;
                finishOperation("failed", "BUSY", "Timed out waiting for the requested GPU frame");
                if (generation && model_.cancelModelLoad(*generation) && viewport_.hasScene()) {
                    sceneId_ = previous;
                }
            }
        });
    return success({{"operation", operations_.back().result}});
}

void ControlServer::observeScene() {
    if (!pending_ || !pending_->sceneGeneration) {
        return;
    }
    if (*pending_->sceneGeneration != model_.loadGeneration()) {
        finishOperation("superseded", "STALE_SCENE", "A newer scene command was applied");
    } else if (model_.loadState() == "Error") {
        if (pending_->method == openMethod && viewport_.hasScene()) {
            sceneId_ = pending_->previousSceneId;
        }
        const auto failureKind = model_.lastRenderFailure();
        finishOperation("failed",
                        failureKind == RenderFailure::DeviceLost ? "DEVICE_LOST"
                        : failureKind == RenderFailure::Capacity ? "BUDGET_EXCEEDED"
                                                                 : "CONFLICT",
                        "The Viewer could not open the authorized model");
    }
}

QJsonObject ControlServer::changeScene(const QString& method, const QJsonObject& args) {
    const bool open = method == openMethod;
    const auto expected = args["expectedControlRevision"].toString();
    const auto policy = args["replacePolicy"];
    const bool replace = open && policy == "replace_pending";
    if (!validId(expected) || !validId(args["requestId"].toString()) ||
        (open ? !allowedKeys(args,
                             {u"instanceId",
                              u"requestId",
                              u"expectedControlRevision",
                              u"rootId",
                              u"relativePath",
                              u"replacePolicy"}) ||
                    !args["rootId"].isString() || !args["relativePath"].isString() ||
                    !(policy.isUndefined() || policy == "reject_if_busy" || replace)
              : !allowedKeys(args, {u"instanceId", u"sceneId", u"requestId", u"expectedControlRevision"}))) {
        return failure("INVALID_REQUEST", "Invalid model operation");
    }
    if (const auto prior = replay(method, args)) {
        return *prior;
    }
    if (!open && (sceneId_.isEmpty() || args["sceneId"] != sceneId_)) {
        return failure("STALE_SCENE", "The requested scene is no longer current");
    }
    refreshControlRevision();
    if (expected != QString::number(controlRevision_)) {
        return failure("CONFLICT", "The control revision changed");
    }
    if ((pending_ || model_.isLoading()) && !(replace && pending_ && pending_->method == openMethod)) {
        return failure("BUSY", "Wait for the current Viewer operation");
    }
    const auto path = open && args["rootId"] == modelRootId
                          ? allowedModelPath(sceneRoot_, args["relativePath"].toString())
                          : QString{};
    if (open && path.isEmpty()) {
        return failure("ACCESS_DENIED", "Use an authorized single-file model path");
    }
    const auto previous = pending_ ? pending_->previousSceneId : sceneId_;
    if (pending_) {
        finishOperation("superseded", "CONFLICT", "A newer model load replaced this operation");
    }
    const auto generation = model_.loadGeneration();
    if (open) {
        model_.loadModel(path, false);
    } else {
        model_.unloadModel();
    }
    if (model_.loadGeneration() == generation) {
        return failure("DEVICE_LOST", "The Viewer cannot open another model on this device");
    }
    refreshControlRevision();
    auto accepted = acknowledge(method, args, "controlRevision", controlRevision_);
    pending_->sceneGeneration = model_.loadGeneration();
    pending_->previousSceneId = previous;
    observeScene();
    accepted["operation"] = operations_.back().result;
    bridge_.requestFrame();
    return accepted;
}

QJsonObject ControlServer::cancelOperation(const QJsonObject& args) {
    if (!validId(args["requestId"].toString()) || !validId(args["operationId"].toString()) ||
        !allowedKeys(args, {u"instanceId", u"requestId", u"operationId"})) {
        return failure("INVALID_REQUEST", "Invalid operation cancellation");
    }
    const auto known = std::ranges::find(operations_, args["operationId"].toString(), &Operation::id);
    if (known == operations_.end()) {
        return failure("INVALID_REQUEST", "The operation is unknown or expired");
    }
    if (known->result["status"] == "cancelled") {
        return success({{"accepted", true}, {"operation", known->result}});
    }
    if (&*known != pending_ || known->method != openMethod || !known->sceneGeneration ||
        model_.loadGeneration() != *known->sceneGeneration || !model_.isLoading()) {
        return failure("CANCEL_TOO_LATE", "The operation is no longer cancellable");
    }
    finishOperation("cancelled");
    model_.cancelModelLoad(*known->sceneGeneration);
    if (viewport_.hasScene()) {
        sceneId_ = known->previousSceneId;
    }
    return success({{"accepted", true}, {"operation", known->result}});
}

QJsonObject ControlServer::createArtifact(const QString& method, const QJsonObject& args) {
    const bool capture = method == captureMethod;
    const auto snapshotId = args["snapshotId"].toString();
    const auto ready = args["readyLevel"];
    const auto output = args["outputTarget"].toObject();
    if (!validId(args["requestId"].toString()) || !validId(snapshotId) ||
        !allowedKeys(args,
                     {u"instanceId",
                      u"sceneId",
                      u"viewportId",
                      u"requestId",
                      u"snapshotId",
                      u"readyLevel",
                      u"outputTarget"}) ||
        !(ready.isUndefined() || (capture && (ready == "first_frame" || ready == "target_ready"))) ||
        (!args["outputTarget"].isUndefined() &&
         (!args["outputTarget"].isObject() ||
          !allowedKeys(output, {u"outputRootId", u"relativePath", u"overwrite"}) ||
          !output["outputRootId"].isString() || !output["relativePath"].isString() ||
          (!output["overwrite"].isUndefined() && !output["overwrite"].isBool())))) {
        return failure("INVALID_REQUEST", "Invalid artifact arguments");
    }
    if (const auto prior = replay(method, args)) {
        return *prior;
    }
    if (args["viewportId"] != viewportId || sceneId_.isEmpty() || args["sceneId"] != sceneId_) {
        return failure("STALE_SCENE", "The requested viewport scene is no longer current");
    }
    if (!completed_ || completed_->frame.sceneVersion != viewport_.sceneVersion() ||
        completedSnapshot()["snapshotId"] != snapshotId) {
        return failure("SNAPSHOT_EXPIRED", "Request the current completed viewport snapshot");
    }
    if (pending_ || model_.isLoading() || (capture && viewport_.captureRequestId())) {
        return failure("BUSY", "Wait for the pending Viewer operation");
    }
    const auto suffix = capture ? "png" : "json";
    if (!args["outputTarget"].isUndefined() &&
        (output["outputRootId"] != outputRootId ||
         allowedOutputPath(outputRoot_, output["relativePath"].toString(), suffix).isEmpty())) {
        return failure("ACCESS_DENIED", "Use a file in the authorized artifact directory");
    }
    const auto& frame = completed_->frame;
    if (capture && ((ready != "first_frame" && (frame.refining || model_.sequencePlayer().busy())) ||
                    model_.sequencePlayer().playing() || !frame.submittedGaussians)) {
        return failure("BUSY", "Pause playback and wait for the requested snapshot readiness");
    }
    if (capture &&
        (frame.viewportWidth == 0 || frame.viewportHeight == 0 ||
         std::uint64_t(frame.viewportWidth) * frame.viewportHeight > maxCaptureBytes / rgbaChannels)) {
        return failure("BUDGET_EXCEEDED", "The viewport is too large to capture");
    }
    auto result = acknowledge(method, args, "controlRevision", controlRevision_);
    captureSource_ = completed_;
    if (capture) {
        captureId_ = viewport_.nextCaptureRequest();
        bridge_.requestFrame();
    } else {
        try {
            publishArtifact(
                cameraDocument(completed_->snapshot.camera, frame.viewportWidth, frame.viewportHeight));
        } catch (const std::exception&) {
            finishOperation("failed", "CONFLICT", "The viewport camera could not be exported");
        }
        result["operation"] = operations_.back().result;
    }
    return result;
}

void ControlServer::acceptCapture(const FrameReport& report, const QString& error) {
    if (!captureId_ || !pending_ || !report.viewportSnapshot ||
        report.viewportSnapshot->renderSerial <= pending_->floor) {
        return;
    }
    const auto& [source, expected] = *captureSource_;
    const auto& frame = report.frame;
    const auto& snapshot = *report.viewportSnapshot;
    if (snapshot.serial != source.serial || frame.sceneVersion != expected.sceneVersion ||
        viewport_.sceneVersion() != expected.sceneVersion) {
        finishOperation("failed",
                        "SNAPSHOT_EXPIRED",
                        "The viewport changed before the requested snapshot could be captured");
        return;
    }
    if (!error.isEmpty()) {
        finishOperation("failed",
                        frame.failure == RenderFailure::DeviceLost ? "DEVICE_LOST"
                        : frame.failure == RenderFailure::Capacity ? "BUDGET_EXCEEDED"
                                                                   : "CONFLICT",
                        "The Viewer could not read the requested frame");
        return;
    }
    const auto image = frame.capture;
    if (!image || image->requestId != captureId_) {
        return;
    }
    const bool firstFrame = pending_->request["readyLevel"] == "first_frame";
    if (firstFrame ? (frame.submittedGaussians < expected.submittedGaussians ||
                      (!expected.refining && frame.refining))
                   : (frame.refining != expected.refining ||
                      frame.submittedGaussians != expected.submittedGaussians)) {
        finishOperation("failed", "SNAPSHOT_EXPIRED", "The renderer advanced beyond the requested snapshot");
        return;
    }
    if (image->width != expected.viewportWidth || image->height != expected.viewportHeight ||
        image->rgba.size() != std::size_t(image->width) * image->height * rgbaChannels ||
        image->rgba.size() > maxCaptureBytes) {
        finishOperation("failed", "BUDGET_EXCEEDED", "The captured frame exceeded the viewport size limit");
        return;
    }
    captureSource_->frame.frameIndex = frame.frameIndex;
    viewport_.requestCapture(0);
    captureId_ = 0;
    encodeCapture(image);
}

void ControlServer::encodeCapture(std::shared_ptr<const FrameCapture> image) {
    const auto operationId = pending_->id;
    const auto output = pending_->request["outputTarget"].toObject();
    QString outputFile;
    bool overwrite = false;
    if (!output.isEmpty()) {
        outputFile = allowedOutputPath(outputRoot_, output["relativePath"].toString(), "png");
        if (outputFile.isEmpty()) {
            finishOperation("failed", "ACCESS_DENIED", "The authorized output path is unavailable");
            return;
        }
        overwrite = output["overwrite"].toBool();
    }
    const QPointer<QLocalServer> lifetime(&server_);
    if (!worker_.tryPost(
            [this, lifetime, operationId, image, outputFile, overwrite, &completions = completions_] {
                auto png = encodePng(*image);
                bool writeOk = true;
                if (!outputFile.isEmpty() && !png.isEmpty() && png.size() <= maxArtifactBytes) {
                    writeOk = writeArtifact(outputFile, png, overwrite);
                }
                completions.tryPost([this,
                                     lifetime,
                                     operationId,
                                     png = std::move(png),
                                     hasFile = !outputFile.isEmpty(),
                                     writeOk]() mutable {
                    if (lifetime && pending_ && pending_->id == operationId) {
                        if (hasFile && !writeOk) {
                            finishOperation(
                                "failed", "CONFLICT", "Could not publish the artifact to the requested file");
                        } else {
                            publishArtifact(std::move(png), hasFile);
                        }
                    }
                });
            },
            image->rgba.size())) {
        finishOperation("failed", "BUSY", "The image encoding worker is busy");
    }
}

void ControlServer::publishArtifact(QByteArray bytes, bool alreadyWritten) {
    if (bytes.isEmpty() || bytes.size() > maxArtifactBytes) {
        finishOperation("failed",
                        bytes.isEmpty() ? "CONFLICT" : "BUDGET_EXCEEDED",
                        "No encoded artifact fits the output budget");
        return;
    }
    const bool capture = pending_->method == captureMethod;
    const auto output = pending_->request["outputTarget"].toObject();
    if (!alreadyWritten && !output.isEmpty()) {
        const auto file =
            allowedOutputPath(outputRoot_, output["relativePath"].toString(), capture ? "png" : "json");
        if (file.isEmpty()) {
            finishOperation("failed", "ACCESS_DENIED", "The authorized output path is unavailable");
            return;
        }
        const bool overwrite = output["overwrite"].toBool();
        const auto operationId = pending_->id;
        const QPointer<QLocalServer> lifetime(&server_);
        const auto retained = std::size_t(bytes.size());
        if (!worker_.tryPost(
                [this, lifetime, operationId, file, bytes, overwrite, &completions = completions_]() mutable {
                    const bool ok = writeArtifact(file, bytes, overwrite);
                    completions.tryPost(
                        [this, lifetime, operationId, bytes = std::move(bytes), ok]() mutable {
                            if (lifetime && pending_ && pending_->id == operationId) {
                                if (!ok) {
                                    finishOperation("failed",
                                                    "CONFLICT",
                                                    "Could not publish the artifact to the requested file");
                                } else {
                                    finalizeArtifact(std::move(bytes));
                                }
                            }
                        });
                },
                retained)) {
            finishOperation("failed", "BUSY", "The artifact writer worker is busy");
        }
        return;
    }
    finalizeArtifact(std::move(bytes));
}

void ControlServer::finalizeArtifact(QByteArray bytes) {
    const bool capture = pending_->method == captureMethod;
    const auto id = newId();
    QJsonObject metadata{
        {"artifactId", id},
        {"uri", "orbelio://artifact/" + id},
        {"mimeType", capture ? "image/png" : "application/json"},
        {"bytes", bytes.size()},
        {"sha256", QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex())},
        {"snapshotId", pending_->request["snapshotId"]},
        {"frameId", QString::number(captureSource_->frame.frameIndex)}};
    if (artifacts_.size() == retainedArtifacts) {
        artifacts_.pop_front();
    }
    artifacts_.push_back({metadata, std::move(bytes)});
    pending_->result["result"] = QJsonObject{{"artifact", metadata}};
    finishOperation("succeeded");
}

QJsonObject ControlServer::getArtifact(const QJsonObject& args) const {
    const auto id = args["artifactId"].toString();
    const auto rep = args["representation"];
    if (!validId(id) || !allowedKeys(args, {u"instanceId", u"artifactId", u"representation"}) ||
        !(rep.isUndefined() || rep == "metadata" || rep == "image" || rep == "json")) {
        return failure("INVALID_REQUEST", "Invalid artifact request");
    }
    const auto found = std::ranges::find_if(
        artifacts_, [&](const Artifact& artifact) { return artifact.metadata["artifactId"] == id; });
    if (found == artifacts_.end()) {
        return failure("INVALID_REQUEST", "The artifact is unknown or expired");
    }
    const bool image = found->metadata["mimeType"] == "image/png";
    if ((image && rep == "json") || (!image && rep == "image")) {
        return failure("UNSUPPORTED_CAPABILITY", "The artifact has a different representation");
    }
    QJsonValue data(QJsonValue::Null);
    if (rep == "image") {
        data = QString::fromLatin1(found->bytes.toBase64());
    } else if (rep == "json") {
        data = QJsonDocument::fromJson(found->bytes).object();
    }
    return success({{"artifact", found->metadata}, {"data", data}});
}

QJsonObject ControlServer::changeTimeline(const QString& method, const QJsonObject& args) {
    auto& player = model_.sequencePlayer();
    const auto revision = args["expectedTimelineRevision"].toString();
    const bool seeking = method == seekMethod;
    const auto time = args["timeSeconds"].toDouble(std::numeric_limits<double>::quiet_NaN());
    const auto replace = args["replacePolicy"];
    const auto ready = args["readyLevel"];
    const bool valid =
        seeking
            ? allowedKeys(args,
                          {u"instanceId",
                           u"sceneId",
                           u"viewportId",
                           u"requestId",
                           u"expectedTimelineRevision",
                           u"timeSeconds",
                           u"replacePolicy",
                           u"readyLevel"}) &&
                  std::abs(time) <= 1e10 &&
                  (replace.isUndefined() || replace == "reject_if_busy" || replace == "replace_pending") &&
                  (ready.isUndefined() || ready == "first_frame" || ready == "target_ready")
            : allowedKeys(args,
                          {u"instanceId",
                           u"sceneId",
                           u"viewportId",
                           u"requestId",
                           u"expectedTimelineRevision",
                           u"playing",
                           u"looping"}) &&
                  args["playing"].isBool() && args["looping"].isBool();
    if (!valid || !validId(revision) || !validId(args["requestId"].toString())) {
        return failure("INVALID_REQUEST", "Invalid timeline controls");
    }
    const bool replaceSeek = seeking && replace == "replace_pending";
    if (const auto blocked = admission(method, args, replaceSeek)) {
        return *blocked;
    }
    if (!player.active()) {
        return failure("UNSUPPORTED_CAPABILITY", "The current scene has no timeline");
    }
    if (revision != QString::number(player.commandRevision())) {
        return failure("CONFLICT", "The timeline revision changed");
    }
    if (seeking) {
        if (player.busy() && !replaceSeek) {
            return failure("BUSY", "Wait for the current timeline transition");
        }
        if (pending_) {
            finishOperation("superseded", "CONFLICT", "A newer Seek replaced this operation");
        }
        const auto targetTime = player.seekFrameTime(time);
        player.seek(time);
        auto response = acknowledge(method, args, "timelineRevision", player.commandRevision(), targetTime);
        observeTimeline();
        response["operation"] = operations_.back().result;
        bridge_.requestFrame();
        return response;
    }
    if (args["playing"].toBool() && !player.error().isEmpty()) {
        return failure("BUSY", "Seek to a valid frame before restarting playback");
    }
    player.setLooping(args["looping"].toBool());
    if (player.playing() != args["playing"].toBool()) {
        player.setPlaying(args["playing"].toBool());
    }
    return acknowledge(method, args, "timelineRevision", player.commandRevision());
}

QJsonObject ControlServer::changeRender(const QJsonObject& args) {
    const auto expected = args["expectedRenderRevision"].toString();
    const auto values = args["settings"].toObject();
    if (!validId(args["requestId"].toString()) || !validId(expected) ||
        !allowedKeys(args,
                     {u"instanceId",
                      u"sceneId",
                      u"viewportId",
                      u"requestId",
                      u"expectedRenderRevision",
                      u"settings"}) ||
        values.isEmpty() ||
        !allowedKeys(values, {u"maxGaussians", u"uploadGaussiansPerFrame", u"attributeView", u"range"})) {
        return failure("INVALID_REQUEST", "Invalid render controls");
    }
    if (const auto blocked = admission(renderMethod, args)) {
        return *blocked;
    }
    observeRender();
    if (expected != QString::number(renderRevision_)) {
        return failure("CONFLICT", "The render revision changed");
    }
    auto settings = viewport_.renderSettings();
    const auto count = [&](const char* key, std::uint32_t& output) {
        const auto limit = values[key];
        if (limit.isUndefined()) {
            return true;
        }
        const auto parsed = limit.toInt(-1);
        if (parsed < 0 || parsed > 8'000'000) {
            return false;
        }
        output = std::uint32_t(parsed);
        return true;
    };
    if (!count("maxGaussians", settings.maxGaussians) ||
        !count("uploadGaussiansPerFrame", settings.uploadGaussiansPerFrame)) {
        return failure("INVALID_REQUEST", "Invalid Gaussian count");
    }
    if (!values["attributeView"].isUndefined()) {
        const QStringList names{"normal", "depth", "opacity", "scale"};
        const auto index = names.indexOf(values["attributeView"].toString());
        if (index < 0) {
            return failure("INVALID_REQUEST", "Invalid attribute view");
        }
        settings.attributeView = AttributeView(index);
    }
    std::optional<std::pair<double, double>> range;
    if (!values["range"].isUndefined()) {
        const auto raw = values["range"].toObject();
        const auto nan = std::numeric_limits<double>::quiet_NaN();
        if (!allowedKeys(raw, {u"minimum", u"maximum"})) {
            return failure("INVALID_REQUEST", "Invalid attribute range");
        }
        range = {raw["minimum"].toDouble(nan), raw["maximum"].toDouble(nan)};
        if (!(std::abs(range->first) <= 1e10 && std::abs(range->second) <= 1e10)) {
            return failure("INVALID_REQUEST", "Invalid attribute range");
        }
    }
    if (!model_.applyRenderControls(settings, range)) {
        return failure("INVALID_REQUEST", "Invalid attribute range for this view");
    }
    observeRender();
    const auto result = acknowledge(renderMethod, args, "renderRevision", renderRevision_);
    bridge_.requestFrame();
    return result;
}

QJsonObject ControlServer::target() const {
    QJsonObject result{{"instanceId", instanceId_}, {"viewportId", viewportId}};
    if (!sceneId_.isEmpty()) {
        result["sceneId"] = sceneId_;
    }
    return result;
}

QJsonObject ControlServer::completedSnapshot() const {
    const auto& [snapshot, frame] = *completed_;
    return {{"snapshotId", instanceId_ + ':' + QString::number(snapshot.serial)},
            {"frameId", QString::number(frame.frameIndex)},
            {"contentVersion", QString::number(frame.sceneVersion)},
            {"refining", frame.refining},
            {"timestampSeconds", snapshot.timestampSeconds},
            {"width", qint64(frame.viewportWidth)},
            {"height", qint64(frame.viewportHeight)},
            {"camera", cameraPose(snapshot.camera)},
            {"render", settingsFor(snapshot.renderSettings)}};
}

QJsonObject ControlServer::timeline() const {
    auto& player = model_.sequencePlayer();
    return {{"active", player.active()},
            {"playing", player.playing()},
            {"looping", player.looping()},
            {"requestedTimeSeconds", player.requestedTime()},
            {"frameTimeSeconds", player.frameTime()},
            {"startTimeSeconds", player.startTime()},
            {"endTimeSeconds", player.endTime()},
            {"frameIndex", player.frameIndex()},
            {"busy", player.busy()}};
}

QJsonObject ControlServer::render() const { return settingsFor(viewport_.renderSettings()); }

QJsonObject ControlServer::sceneSummary() const {
    auto result = model_.isLoading() ? QJsonObject{} : QJsonObject::fromVariantMap(model_.inspector());
    result.remove("path");
    result.remove("framePath");
    result["loadState"] = model_.loadState();
    result["contentVersion"] = QString::number(viewport_.sceneVersion());
    return result;
}

QJsonObject ControlServer::controlState() const {
    auto stableTimeline = timeline();
    stableTimeline.remove("requestedTimeSeconds");
    stableTimeline.remove("frameTimeSeconds");
    stableTimeline.remove("frameIndex");
    return {{"target", target()},
            {"scene", sceneSummary()},
            {"camera", cameraPose(viewport_.camera())},
            {"timeline", stableTimeline},
            {"render", render()}};
}

void ControlServer::refreshControlRevision() {
    observeCamera();
    observeRender();
    const auto current = controlState();
    if (current != lastControls_) {
        lastControls_ = current;
        ++controlRevision_;
    }
}

QJsonObject ControlServer::context(const QJsonObject& args) {
    if (!allowedKeys(args, {u"instanceId", u"sections", u"fields"}) || !stringList(args["sections"], 6) ||
        !stringList(args["fields"], 32)) {
        return failure("INVALID_REQUEST", "Invalid context sections or fields");
    }
    refreshControlRevision();
    auto state = QJsonObject{{"scene", sceneSummary()},
                             {"camera", cameraPose(viewport_.camera())},
                             {"timeline", timeline()},
                             {"render", render()}};
    state["capabilities"] = QJsonObject{{"profile",
                                         !sceneRoot_.isEmpty() ? "model"
                                         : renderWrites_       ? "viewport"
                                         : cameraWrites_       ? "camera"
                                                               : "inspect"},
                                        {"writeEnabled", cameraWrites_},
                                        {"timelineWriteEnabled", renderWrites_},
                                        {"renderWriteEnabled", renderWrites_}};
    if (!sceneRoot_.isEmpty()) {
        auto capabilities = state["capabilities"].toObject();
        capabilities["modelRoots"] = QJsonArray{modelRootId};
        state["capabilities"] = capabilities;
    }
    if (!outputRoot_.isEmpty()) {
        auto capabilities = state["capabilities"].toObject();
        capabilities["outputRoots"] = QJsonArray{outputRootId};
        state["capabilities"] = capabilities;
    }
    state["cameraRevision"] = QString::number(cameraRevision_);
    state["renderRevision"] = QString::number(renderRevision_);
    state["timelineRevision"] = QString::number(model_.sequencePlayer().commandRevision());
    state["performance"] = QJsonObject{{"fps", QJsonValue::fromVariant(model_.performance().value("fps"))}};
    state["completedFrame"] =
        completed_ ? QJsonValue(QString::number(completed_->frame.frameIndex)) : QJsonValue(QJsonValue::Null);
    state["completedSnapshot"] = completed_ ? QJsonValue(completedSnapshot()) : QJsonValue(QJsonValue::Null);
    if (!args["sections"].isUndefined()) {
        auto selected = requestedFields(state, args["sections"]);
        selected["completedFrame"] = state["completedFrame"];
        selected["completedSnapshot"] = state["completedSnapshot"];
        selected["cameraRevision"] = state["cameraRevision"];
        selected["renderRevision"] = state["renderRevision"];
        selected["timelineRevision"] = state["timelineRevision"];
        state = selected;
    }
    return success({{"target", target()},
                    {"controlRevision", QString::number(controlRevision_)},
                    {"context", requestedFields(state, args["fields"])}});
}

QJsonObject ControlServer::scene(const QJsonObject& args) const {
    if (!allowedKeys(args, {u"instanceId", u"sceneId", u"fields"}) || !stringList(args["fields"], 32)) {
        return failure("INVALID_REQUEST", "Invalid scene fields");
    }
    if (sceneId_.isEmpty() || args["sceneId"] != sceneId_) {
        return failure("STALE_SCENE", "The requested scene is no longer current");
    }
    if (model_.isLoading()) {
        return failure("BUSY", "Wait for the requested scene's first frame");
    }
    return success({{"target", target()},
                    {"contentVersion", QString::number(viewport_.sceneVersion())},
                    {"scene", requestedFields(sceneSummary(), args["fields"])}});
}

QJsonObject ControlServer::performance(const QJsonObject& args) const {
    if (!allowedKeys(args, {u"instanceId", u"sceneId", u"viewportId", u"view"}) ||
        (!args["view"].isUndefined() && !args["view"].isString())) {
        return failure("INVALID_REQUEST", "Invalid performance request");
    }
    if (!args["view"].isUndefined() && args["view"] != "summary") {
        return failure("UNSUPPORTED_CAPABILITY", "This profile exposes the current performance summary");
    }
    if (sceneId_.isEmpty() || args["sceneId"] != sceneId_ || args["viewportId"] != viewportId) {
        return failure("STALE_SCENE", "The requested viewport or scene is no longer current");
    }
    if (model_.isLoading()) {
        return failure("BUSY", "Wait for the requested scene's first frame");
    }
    if (!completed_) {
        return failure("BUSY", "Wait for the requested scene's first frame");
    }
    const auto& [snapshot, frame] = *completed_;
    QJsonObject metrics{{"completedFrame", QString::number(frame.frameIndex)},
                        {"gaussians", qint64(frame.gaussianCount)},
                        {"submittedGaussians", qint64(frame.submittedGaussians)},
                        {"budgetedGaussians", qint64(frame.budgetedGaussians)},
                        {"sceneUploads", QString::number(frame.sceneUploads)},
                        {"pixelReadbacks", QString::number(frame.pixelReadbacks)},
                        {"completeFrameMs", frame.completeFrameMs},
                        {"refining", frame.refining}};
    if (frame.gpuRenderMs) {
        metrics["gpuRenderMs"] = *frame.gpuRenderMs;
    }
    return success({{"target", target()},
                    {"snapshotId", instanceId_ + ':' + QString::number(snapshot.serial)},
                    {"metrics", metrics}});
}
}
