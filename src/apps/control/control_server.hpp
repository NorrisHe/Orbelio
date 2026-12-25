#pragma once
#include <renderer_stats.hpp>
#include <orbelio/core/executor.hpp>

#include <QJsonObject>
#include <QLocalServer>
#include <QPointer>
#include <QString>
#include <deque>
#include <optional>
#include <vector>

namespace orbelio {
class AppModel;
class ViewportState;
class ViewportBridge;

// The pipe and its command handlers run on the Viewer owner thread.
class ControlServer final {
public:
    struct Permissions {
        bool cameraWrites = false;
        bool renderWrites = false;
        QString sceneRoot;
        QString outputRoot;
    };

    ControlServer(AppModel& model,
                  ViewportState& viewport,
                  ViewportBridge& bridge,
                  IExecutor& worker,
                  IExecutor& completions,
                  const Permissions& permissions);
    ~ControlServer();

    const QString& endpoint() const { return endpoint_; }

private:
    void acceptConnections();
    void receive(QLocalSocket& connection);
    QJsonObject dispatch(const QJsonObject& request);
    QJsonObject context(const QJsonObject& arguments);
    QJsonObject scene(const QJsonObject& arguments) const;
    QJsonObject performance(const QJsonObject& arguments) const;
    QJsonObject target() const;
    QJsonObject completedSnapshot() const;
    QJsonObject timeline() const;
    QJsonObject render() const;
    QJsonObject sceneSummary() const;
    QJsonObject controlState() const;
    void refreshControlRevision();
    void observeCamera();
    void observeRender();
    void observeTimeline();
    QJsonObject changeTimeline(const QString& method, const QJsonObject& args);
    QJsonObject changeRender(const QJsonObject& args);
    void observeScene();
    QJsonObject changeScene(const QString& method, const QJsonObject& args);
    QJsonObject cancelOperation(const QJsonObject& args);
    QJsonObject createArtifact(const QString& method, const QJsonObject& args);
    QJsonObject getArtifact(const QJsonObject& args) const;
    void acceptCapture(const FrameReport& report, const QString& error);
    void encodeCapture(std::shared_ptr<const FrameCapture> image);
    void publishArtifact(QByteArray bytes, bool alreadyWritten = false);
    void finalizeArtifact(QByteArray bytes);
    bool deferOperationWait(QLocalSocket& connection, const QJsonObject& request);
    void notifyOperationWaiters(const QString& operationId);
    void sendReply(QLocalSocket& connection, const QJsonObject& reply);
    std::optional<QJsonObject> replay(const QString& method, const QJsonObject& args) const;
    std::optional<QJsonObject> admission(const QString& method,
                                         const QJsonObject& args,
                                         bool replaceSeek = false);
    QJsonObject acknowledge(const QString& method,
                            const QJsonObject& args,
                            const char* revision,
                            quint64 value,
                            std::optional<double> seekTime = {});
    QJsonObject changeCamera(const QString& method, const QJsonObject& arguments);
    QJsonObject getOperation(const QJsonObject& arguments) const;
    void finishOperation(const char* status, const char* errorCode = nullptr, const char* message = nullptr);

    AppModel& model_;
    ViewportState& viewport_;
    ViewportBridge& bridge_;
    IExecutor& worker_;
    IExecutor& completions_;
    const bool cameraWrites_;
    const bool renderWrites_;
    const QString sceneRoot_;
    const QString outputRoot_;
    const QString instanceId_;
    const QString endpoint_;
    QString sceneId_;
    QJsonObject lastControls_;
    quint64 controlRevision_ = 0;
    quint64 cameraRevision_ = 1;
    CameraState observedCamera_;
    quint64 renderRevision_ = 1;
    RenderSettings observedRender_;

    struct Operation {
        QString id;
        QString method;
        QJsonObject request;
        QJsonObject result;
        std::uint64_t floor;
        std::optional<double> seekTime;
        std::uint64_t revision;
        std::optional<std::uint64_t> sceneGeneration = {};
        QString previousSceneId = {};
    };

    std::deque<Operation> operations_;
    Operation* pending_ = nullptr;

    struct Completed {
        ViewportSnapshot snapshot;
        FrameStats frame;
    };

    std::optional<Completed> completed_;

    struct Artifact {
        QJsonObject metadata;
        QByteArray bytes;
    };

    std::deque<Artifact> artifacts_;
    std::optional<Completed> captureSource_;
    std::uint64_t captureId_ = 0;

    struct OperationWaiter {
        QPointer<QLocalSocket> socket;
        QString operationId;
    };

    std::vector<OperationWaiter> operationWaiters_;
    std::size_t clients_ = 0;
    QLocalServer server_;
};
}
