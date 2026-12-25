#include <app_model.hpp>
#include <control_server.hpp>
#include <viewport_bridge.hpp>
#include <asset_reader.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <deque>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class StubRendererFactory final : public orbelio::IVulkanRendererFactory {
public:
    std::unique_ptr<orbelio::IVulkanRenderer> create() const override { return nullptr; }
};

class ImmediateExecutor final : public orbelio::IExecutor {
public:
    std::deque<Task> tasks;

    bool tryPost(Task task, std::size_t) override {
        if (!task) {
            return false;
        }
        tasks.push_back(std::move(task));
        return true;
    }

    void drain() {
        while (!tasks.empty()) {
            auto task = std::move(tasks.front());
            tasks.pop_front();
            task();
        }
    }
};

struct ControlFixture {
    QTemporaryDir modelsDir;
    QTemporaryDir outputDir;
    orbelio::BytePool pool{32 * orbelio::ModelLimits::mebibyte};
    orbelio::QtAssetReader reader;
    ImmediateExecutor worker;
    ImmediateExecutor completions;
    orbelio::SceneLoader loader{worker, completions, reader, pool, orbelio::ModelLimits{}};
    orbelio::ViewportState viewport;
    orbelio::AppModel model{loader, viewport, pool};
    orbelio::ViewportBridge bridge{viewport, std::make_shared<StubRendererFactory>()};
    std::unique_ptr<orbelio::ControlServer> server;

    ControlFixture() {
        require(modelsDir.isValid() && outputDir.isValid(), "Could not create temp dirs");
        const auto sample = QStringLiteral(ORBELIO_SAMPLE_DIR "/guitar/guitar.compressed.ply");
        require(QFile::copy(sample, modelsDir.filePath("guitar.compressed.ply")), "Could not copy sample");
        QFile bad(modelsDir.filePath("broken.ply"));
        require(bad.open(QIODevice::WriteOnly) && bad.write("not-a-ply") == 9, "Could not write broken.ply");
        bad.close();

        // Connect AppModel BEFORE ControlServer, matching main.cpp signal order.
        QObject::connect(
            &bridge, &orbelio::ViewportBridge::frameCompleted, &model, &orbelio::AppModel::acceptFrame);
        server = std::make_unique<orbelio::ControlServer>(
            model,
            viewport,
            bridge,
            worker,
            completions,
            orbelio::ControlServer::Permissions{.cameraWrites = false,
                                                .renderWrites = false,
                                                .sceneRoot = modelsDir.path(),
                                                .outputRoot = outputDir.path()});
    }

    void pump() {
        worker.drain();
        completions.drain();
        QCoreApplication::processEvents();
    }

    QJsonObject call(const QString& method, const QJsonObject& arguments) {
        QLocalSocket socket;
        socket.connectToServer(server->endpoint());
        QElapsedTimer timer;
        timer.start();
        while (socket.state() != QLocalSocket::ConnectedState && timer.elapsed() < 2000) {
            QCoreApplication::processEvents();
        }
        require(socket.state() == QLocalSocket::ConnectedState, "Could not connect to ControlServer");
        const auto bytes = QJsonDocument(QJsonObject{{"method", method}, {"arguments", arguments}})
                               .toJson(QJsonDocument::Compact) +
                           '\n';
        require(socket.write(bytes) == bytes.size(), "Could not write control request");
        socket.flush();
        QByteArray reply;
        while (timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            reply += socket.readAll();
            if (reply.contains('\n')) {
                break;
            }
            if (socket.state() == QLocalSocket::UnconnectedState && socket.bytesAvailable() == 0) {
                break;
            }
        }
        const auto doc = QJsonDocument::fromJson(reply.trimmed());
        require(doc.isObject(), "ControlServer returned non-JSON reply");
        return doc.object();
    }

    void publishFrame(std::uint64_t frameIndex,
                      std::size_t submitted,
                      std::size_t budgeted,
                      bool refining,
                      orbelio::RenderFailure failure = orbelio::RenderFailure::None,
                      const QString& error = {},
                      std::shared_ptr<orbelio::FrameCapture> capture = {}) {
        orbelio::FrameReport report{};
        report.frame.frameIndex = frameIndex;
        report.frame.sceneVersion = viewport.sceneVersion();
        report.frame.gaussianCount = viewport.gaussianCount();
        report.frame.submittedGaussians = submitted;
        report.frame.budgetedGaussians = budgeted;
        report.frame.refining = refining;
        report.frame.limitedGpuPreview = refining;
        report.frame.viewportWidth = 64;
        report.frame.viewportHeight = 64;
        report.frame.failure = failure;
        report.frame.capture = std::move(capture);
        report.viewportSnapshot = orbelio::ViewportSnapshot{
            1, viewport.camera(), viewport.renderSettings(), 0.0, bridge.nextRenderSerial()};
        bridge.publish(report, error.toStdString());
        pump();
    }
};

void checkClientCleanupAndPathSecurity() {
    ControlFixture fixture;
    // Open and immediately abort 12 connections (exceeding maximumClients = 8) to ensure no client slot leak.
    for (int i = 0; i < 12; ++i) {
        QLocalSocket socket;
        socket.connectToServer(fixture.server->endpoint());
        socket.abort();
        QCoreApplication::processEvents();
    }
    const auto list = fixture.call("orbelio_list_instances", {});
    require(list["ok"].toBool(), "Server exhausted client slots after early disconnects");
    const auto instanceId = list["instances"].toArray().first().toObject()["instanceId"].toString();
    require(!instanceId.isEmpty(), "Missing instanceId");

    // Constructor should enforce renderWrites/cameraWrites when sceneRoot is set.
    const auto ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    require(ctx["ok"].toBool(), "get_context failed");
    const auto caps = ctx["context"].toObject()["capabilities"].toObject();
    require(caps["profile"] == "model" && caps["writeEnabled"].toBool() &&
                caps["renderWriteEnabled"].toBool(),
            "Model profile did not enforce camera/render write capabilities");
    const auto controlRev = ctx["controlRevision"].toString();

    // Windows reserved DOS device names must be rejected.
    const auto reserved = fixture.call("orbelio_open_scene",
                                       {{"instanceId", instanceId},
                                        {"requestId", "req-reserved"},
                                        {"expectedControlRevision", controlRev},
                                        {"rootId", "models"},
                                        {"relativePath", "CON.ply"}});
    require(!reserved["ok"].toBool() && reserved["error"].toObject()["code"] == "ACCESS_DENIED" &&
                !reserved["error"].toObject()["retryable"].toBool(),
            "Reserved device filename was not rejected with non-retryable ACCESS_DENIED");

    // Invalid performance arguments must return INVALID_REQUEST, unsupported string view UNSUPPORTED_CAPABILITY.
    const auto badPerf = fixture.call("orbelio_get_performance", {{"instanceId", instanceId}, {"view", 123}});
    require(!badPerf["ok"].toBool() && badPerf["error"].toObject()["code"] == "INVALID_REQUEST",
            "Non-string performance view did not return INVALID_REQUEST");
}

void checkFailedOpenRecoveryAndFirstFrameCapture() {
    ControlFixture fixture;
    const auto instanceId = fixture.call("orbelio_list_instances", {})["instances"]
                                .toArray()
                                .first()
                                .toObject()["instanceId"]
                                .toString();
    auto ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    auto controlRev = ctx["controlRevision"].toString();

    // Open valid model.
    const auto openOk = fixture.call("orbelio_open_scene",
                                     {{"instanceId", instanceId},
                                      {"requestId", "req-open-1"},
                                      {"expectedControlRevision", controlRev},
                                      {"rootId", "models"},
                                      {"relativePath", "guitar.compressed.ply"}});
    require(openOk["ok"].toBool(), "Opening guitar sample failed");
    fixture.pump();
    const auto total = fixture.viewport.gaussianCount();
    require(total > 0, "Sample model did not decode");
    // Publish a refining first frame so we can also test first_frame capture!
    fixture.publishFrame(1, total / 2, total, true);

    ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    controlRev = ctx["controlRevision"].toString();
    const auto sceneId = ctx["target"].toObject()["sceneId"].toString();
    const auto snapshotId =
        ctx["context"].toObject()["completedSnapshot"].toObject()["snapshotId"].toString();
    const auto cameraRev = ctx["context"].toObject()["cameraRevision"].toString();
    require(!sceneId.isEmpty() && !snapshotId.isEmpty(), "Completed snapshot missing after first frame");

    // Test first_frame capture while refining advances submittedGaussians and finishes refining.
    const auto cap = fixture.call("orbelio_capture_viewport",
                                  {{"instanceId", instanceId},
                                   {"sceneId", sceneId},
                                   {"viewportId", "main"},
                                   {"requestId", "req-cap-1"},
                                   {"snapshotId", snapshotId},
                                   {"readyLevel", "first_frame"}});
    require(cap["ok"].toBool(), "first_frame capture was rejected");
    const auto capOpId = cap["operation"].toObject()["operationId"].toString();
    auto captured = std::make_shared<orbelio::FrameCapture>();
    captured->requestId = fixture.viewport.captureRequestId();
    captured->width = 64;
    captured->height = 64;
    captured->rgba.assign(64 * 64 * 4, 255);
    fixture.publishFrame(2, total, total, false, orbelio::RenderFailure::None, {}, captured);
    fixture.pump();
    const auto capStatus =
        fixture.call("orbelio_get_operation", {{"instanceId", instanceId}, {"operationId", capOpId}});
    require(capStatus["ok"].toBool() && capStatus["operation"].toObject()["status"] == "succeeded",
            "first_frame capture failed when renderer refined between snapshot and readback");

    // Attempt to open broken.ply; it fails and restores guitar.compressed.ply.
    ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    controlRev = ctx["controlRevision"].toString();
    const auto openBad = fixture.call("orbelio_open_scene",
                                      {{"instanceId", instanceId},
                                       {"requestId", "req-open-bad"},
                                       {"expectedControlRevision", controlRev},
                                       {"rootId", "models"},
                                       {"relativePath", "broken.ply"}});
    require(openBad["ok"].toBool(), "open_scene broken.ply did not enqueue");
    fixture.pump();

    // Restored scene must NOT wedge camera controls into BUSY!
    const auto fit = fixture.call("orbelio_fit_camera",
                                  {{"instanceId", instanceId},
                                   {"sceneId", sceneId},
                                   {"viewportId", "main"},
                                   {"requestId", "req-fit-after-fail"},
                                   {"expectedCameraRevision", cameraRev}});
    require(fit["ok"].toBool(), "Camera control stayed wedged in BUSY after failed open_scene");
    const auto fitOpId = fit["operation"].toObject()["operationId"].toString();

    // Simulate DeviceLost while fit_camera is pending; must report DEVICE_LOST, not STALE_SCENE!
    fixture.publishFrame(3, total, total, false, orbelio::RenderFailure::DeviceLost, "VK_ERROR_DEVICE_LOST");
    const auto fitStatus =
        fixture.call("orbelio_get_operation", {{"instanceId", instanceId}, {"operationId", fitOpId}});
    require(fitStatus["ok"].toBool() && fitStatus["operation"].toObject()["status"] == "failed" &&
                fitStatus["operation"].toObject()["error"].toObject()["code"] == "DEVICE_LOST",
            "DeviceLost was masked by AppModel sceneChanged signal ordering");
}

void checkAsyncArtifactWriteAndOperationLongPoll() {
    ControlFixture fixture;
    const auto instances = fixture.call("orbelio_list_instances", {});
    const auto instanceId = instances["instances"].toArray().first().toObject()["instanceId"].toString();
    auto ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    const auto controlRev = ctx["controlRevision"].toString();
    const auto openOk = fixture.call("orbelio_open_scene",
                                     {{"instanceId", instanceId},
                                      {"requestId", "req-open-poll"},
                                      {"expectedControlRevision", controlRev},
                                      {"rootId", "models"},
                                      {"relativePath", "guitar.compressed.ply"}});
    require(openOk["ok"].toBool(), "Opening guitar sample failed");
    fixture.pump();
    const auto total = fixture.viewport.gaussianCount();
    fixture.publishFrame(1, total, total, false);
    ctx = fixture.call("orbelio_get_context", {{"instanceId", instanceId}});
    const auto sceneId = ctx["target"].toObject()["sceneId"].toString();
    const auto snapshotId =
        ctx["context"].toObject()["completedSnapshot"].toObject()["snapshotId"].toString();

    // Async file export offloads writeArtifact to worker_; long-poll waitMs wakes immediately when finished!
    const auto exp = fixture.call(
        "orbelio_export_camera",
        {{"instanceId", instanceId},
         {"sceneId", sceneId},
         {"viewportId", "main"},
         {"requestId", "req-exp-async"},
         {"snapshotId", snapshotId},
         {"outputTarget",
          QJsonObject{{"outputRootId", "artifacts"}, {"relativePath", "camera.json"}, {"overwrite", true}}}});
    require(exp["ok"].toBool() && exp["operation"].toObject()["status"] == "applied",
            "File-backed export_camera did not offload writeArtifact asynchronously");
    const auto opId = exp["operation"].toObject()["operationId"].toString();

    // Invalid waitMs (> 30000) is rejected, and stale instanceId is NOT bypassed by long-poll.
    const auto badWait = fixture.call("orbelio_get_operation",
                                      {{"instanceId", instanceId}, {"operationId", opId}, {"waitMs", 60000}});
    require(!badWait["ok"].toBool() && badWait["error"].toObject()["code"] == "INVALID_REQUEST",
            "Out-of-range waitMs was accepted");
    const auto staleWait =
        fixture.call("orbelio_get_operation",
                     {{"instanceId", "stale-instance-id"}, {"operationId", opId}, {"waitMs", 5000}});
    require(!staleWait["ok"].toBool() && staleWait["error"].toObject()["code"] == "INSTANCE_EXPIRED",
            "Long-poll bypassed instanceId validation");

    // An unrelated GPU frame finishing while export_camera is writing must NOT prematurely complete it!
    {
        orbelio::FrameReport extra{};
        extra.frame.frameIndex = 2;
        extra.frame.sceneVersion = fixture.viewport.sceneVersion();
        extra.frame.gaussianCount = total;
        extra.frame.submittedGaussians = total;
        extra.frame.budgetedGaussians = total;
        extra.frame.viewportWidth = 64;
        extra.frame.viewportHeight = 64;
        extra.viewportSnapshot = orbelio::ViewportSnapshot{1,
                                                           fixture.viewport.camera(),
                                                           fixture.viewport.renderSettings(),
                                                           0.0,
                                                           fixture.bridge.nextRenderSerial()};
        fixture.bridge.publish(extra, {});
        QCoreApplication::processEvents();
    }
    const auto stillPending =
        fixture.call("orbelio_get_operation", {{"instanceId", instanceId}, {"operationId", opId}});
    require(stillPending["ok"].toBool() && stillPending["operation"].toObject()["status"] == "applied",
            "Unrelated GPU frame prematurely completed async export_camera");

    // Open a non-blocking long-poll socket while operation is running, then complete worker_ and pump!
    QLocalSocket waiter;
    waiter.connectToServer(fixture.server->endpoint());
    QElapsedTimer timer;
    timer.start();
    while (waiter.state() != QLocalSocket::ConnectedState && timer.elapsed() < 2000) {
        QCoreApplication::processEvents();
    }
    require(waiter.state() == QLocalSocket::ConnectedState, "Long-poll socket could not connect");
    const QJsonObject pollArgs{{"instanceId", instanceId}, {"operationId", opId}, {"waitMs", 5000}};
    const QJsonObject pollReq{{"method", QStringLiteral("orbelio_get_operation")}, {"arguments", pollArgs}};
    waiter.write(QJsonDocument(pollReq).toJson(QJsonDocument::Compact) + '\n');
    waiter.flush();
    for (int i = 0; i < 10; ++i) {
        QCoreApplication::processEvents();
    }
    require(waiter.bytesAvailable() == 0, "Long-poll returned prematurely while operation was still running");
    fixture.pump();
    QByteArray reply;
    timer.restart();
    while (timer.elapsed() < 2000 && !reply.contains('\n')) {
        QCoreApplication::processEvents();
        reply += waiter.readAll();
    }
    const auto pollReply = QJsonDocument::fromJson(reply.trimmed()).object();
    require(pollReply["ok"].toBool() && pollReply["operation"].toObject()["status"] == "succeeded" &&
                !pollReply["operation"].toObject()["result"].toObject()["artifact"].toObject().isEmpty() &&
                QFileInfo::exists(fixture.outputDir.filePath("camera.json")),
            "Long-poll did not wake up with succeeded status and artifact after async artifact write");
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        checkClientCleanupAndPathSecurity();
        checkFailedOpenRecoveryAndFirstFrameCapture();
        checkAsyncArtifactWriteAndOperationLongPoll();
        std::cout << "ControlServer lifecycle, path security, recovery, capture and DeviceLost: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
