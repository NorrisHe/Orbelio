#pragma once
#include <orbelio/core/resource_budget.hpp>

#include "sequence_player.hpp"
#include "gaussian_editor.hpp"

#include <orbelio/core/scene_loader.hpp>
#include <orbelio/core/viewport_state.hpp>
#include <renderer_stats.hpp>
#include <QObject>
#include <QVariantMap>
#include <QString>
#include <QUrl>
#include <QList>
#include <orbelio/core/performance.hpp>
#include <map>
#include <chrono>
#include <optional>
#include <array>

namespace orbelio {
class AppModel final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString gpuName READ gpuName CONSTANT)
    Q_PROPERTY(QString ioStatus READ ioStatus NOTIFY changed)
    Q_PROPERTY(QVariantMap performance READ performance NOTIFY changed)
    Q_PROPERTY(QVariantMap inspector READ inspector NOTIFY inspectorChanged)
    Q_PROPERTY(int attributeView READ attributeView WRITE setAttributeView NOTIFY renderSettingsChanged)
    Q_PROPERTY(double attributeMinimum READ attributeMinimum NOTIFY renderSettingsChanged)
    Q_PROPERTY(double attributeMaximum READ attributeMaximum NOTIFY renderSettingsChanged)
    Q_PROPERTY(QString loadState READ loadState NOTIFY changed)
    Q_PROPERTY(bool loading READ isLoading NOTIFY changed)
    Q_PROPERTY(QString loadingFileName READ loadingFileName NOTIFY changed)
    Q_PROPERTY(double uploadProgress READ uploadProgress NOTIFY changed)
    Q_PROPERTY(bool hasScene READ hasScene NOTIFY changed)
    Q_PROPERTY(QString modelName READ modelName NOTIFY changed)
    Q_PROPERTY(QVariantList recentFiles READ recentFiles NOTIFY recentFilesChanged)
    Q_PROPERTY(bool hasSavedOpeningCamera READ hasSavedOpeningCamera NOTIFY changed)
    Q_PROPERTY(QObject* timeline READ timeline CONSTANT)
    Q_PROPERTY(orbelio::GaussianEditor* gaussianEditor READ gaussianEditor CONSTANT)
    Q_PROPERTY(bool gaussianEditsDirty READ gaussianEditsDirty NOTIFY changed)
    Q_PROPERTY(bool canSaveGaussianEdits READ canSaveGaussianEdits NOTIFY changed)
    Q_PROPERTY(QString gaussianEditStatus READ gaussianEditStatus NOTIFY changed)
    Q_PROPERTY(int maxGaussians READ maxGaussians WRITE setMaxGaussians NOTIFY renderSettingsChanged)
    Q_PROPERTY(int uploadGaussiansPerFrame READ uploadGaussiansPerFrame WRITE setUploadGaussiansPerFrame
                   NOTIFY renderSettingsChanged)
public:
    AppModel(SceneLoader& sceneLoader, ViewportState& viewport, BytePool& cpuPool);
    ~AppModel() override;

    QString gpuName() const { return gpuName_; }

    void setGpuName(QString name) { gpuName_ = std::move(name); } // before QML creation

    void setGpuPreviewBytes(std::size_t bytes);
    void trimMemory(std::size_t cacheBytes);

    void setMemoryCeilings(MemoryCeilings cpu, MemoryCeilings gpu);

    QString ioStatus() const { return ioStatus_; }

    QVariantMap performance() const { return performance_; }

    QVariantMap inspector() const;

    int attributeView() const { return int(viewport_.renderSettings().attributeView); }

    double attributeMinimum() const { return viewport_.renderSettings().attributeMinimum; }

    double attributeMaximum() const { return viewport_.renderSettings().attributeMaximum; }

    void setAttributeView(int value);
    Q_INVOKABLE bool setAttributeRange(double minimum, double maximum);

    QString loadState() const;

    bool isLoading() const { return loadState_ == LoadState::Loading; }

    QString loadingFileName() const { return loadingFileName_; }

    double uploadProgress() const { return uploadProgress_; }

    bool hasScene() const { return viewport_.hasScene(); }

    QString modelName() const;
    QVariantList recentFiles() const;

    QString modelPath() const { return modelPath_; }

    bool hasSavedOpeningCamera() const { return hasSavedOpeningCamera_; }

    qulonglong gaussianCount() const { return viewport_.gaussianCount(); }

    unsigned shDegree() const { return viewport_.shDegree(); }

    QObject* timeline() { return &sequencePlayer_; }

    GaussianEditor* gaussianEditor() const { return gaussianEditor_.get(); }

    void installGaussianEditor(IExecutor& worker, IExecutor& completions);

    int maxGaussians() const { return int(viewport_.renderSettings().maxGaussians); }

    int uploadGaussiansPerFrame() const { return int(viewport_.renderSettings().uploadGaussiansPerFrame); }

    void setMaxGaussians(int value);
    bool applyRenderControls(RenderSettings settings, std::optional<std::pair<double, double>> range);
    void setUploadGaussiansPerFrame(int value);

    SequencePlayer& sequencePlayer() { return sequencePlayer_; }

    void loadModel(const QString& path, bool allowRelated = true);

    std::uint64_t loadGeneration() const { return requestGeneration_; }

    RenderFailure lastRenderFailure() const { return lastRenderFailure_; }

    bool cancelModelLoad(std::uint64_t generation);

    Q_INVOKABLE bool cancelCurrentLoad() { return cancelModelLoad(requestGeneration_); }

    Q_INVOKABLE void openFiles(const QList<QUrl>& urls);
    Q_INVOKABLE void openRecentFile(const QString& path);
    Q_INVOKABLE void removeRecentFile(const QString& path);
    Q_INVOKABLE void clearRecentFiles();
    Q_INVOKABLE void unloadModel();
    Q_INVOKABLE void dismissError();
    Q_INVOKABLE bool saveOpeningCamera();
    Q_INVOKABLE bool clearOpeningCamera();
    Q_INVOKABLE bool saveGaussianEditDocument();
    Q_INVOKABLE bool exportGaussianPly(const QUrl& destination);
    bool gaussianEditsDirty() const;
    bool canSaveGaussianEdits() const;

    QString gaussianEditStatus() const { return gaussianEditStatus_; }

    void acceptFrame(const FrameReport& report, const QString& error);
Q_SIGNALS:
    void sceneLoaded(double ioMilliseconds);
    void sceneChanged();
    void sceneCommitted();
    void inspectorChanged();
    void changed();
    void recentFilesChanged();
    void frameRequested();
    void renderSettingsChanged();

private:
    enum class LoadState { Empty, Loading, Ready, Error };

    struct LoadRequest {
        std::uint64_t id = 0;
        QString path;
        bool allowRelated = true;
    };

    static constexpr unsigned warmupSceneFrames = 30;

    void resetMeasurements();
    void setRenderSettings(RenderSettings settings);
    void resetAttributeRanges();

    void dispatchPendingRequest();
    void finishModelRead(const LoadRequest& request, SceneLoadResult result);
    void applyOpeningCamera(const SceneLoadResult& result);
    bool updateOpeningCamera(const std::optional<CameraState>& camera);
    void completeModelLoad(const QString& path, SceneLoadResult result);
    void failModelLoad(QString error);
    void restoreLastScene();
    bool finishSceneUpload(const FrameStats& frame);

    void addFrameSamples(const FrameStats& stats);
    void refreshPerformancePanel(const FrameReport& report);
    QVariantMap timingRows() const;
    QVariantMap resourceRows(const BackendStats& backend) const;
    void addMemoryCeilingRows(QVariantMap& rows) const;
    void addCpuMemoryRows(QVariantMap& rows) const;
    void refreshCpuResourceRows();
    void loadRecentFiles();
    void saveRecentFiles() const;
    void recordRecentFile(const QString& path);

    std::map<std::string, RollingMetric, std::less<>> metrics_;
    std::chrono::steady_clock::time_point lastUiRefresh_{};
    unsigned sceneFrames_ = 0;
    QString gpuName_;
    QString ioStatus_ = "Idle";
    QString modelPath_;
    QString loadingFileName_;
    double uploadProgress_ = -1.;
    QStringList recentFiles_;
    bool hasSavedOpeningCamera_ = false;
    LoadState loadState_ = LoadState::Empty;
    std::uint64_t requestGeneration_ = 0;
    MemoryCeilings cpuCeilings_;
    MemoryCeilings gpuCeilings_;
    std::optional<std::stop_source> modelRead_;
    std::shared_ptr<const GaussianEditDocument> savedGaussianEdits_;
    QString gaussianEditStatus_;

    struct DisplayedScene {
        ViewportState::ContentSnapshot content;
        CameraState camera;
        QString path;
        std::shared_ptr<const GaussianEditDocument> savedEdits;
        QString editStatus;
    };

    std::optional<DisplayedScene> previousScene_;
    std::optional<LoadRequest> pendingRequest_;
    std::optional<std::uint64_t> uploadPendingVersion_;
    bool deviceLost_ = false;
    RenderFailure lastRenderFailure_ = RenderFailure::None;
    SceneLoader& sceneLoader_;
    ViewportState& viewport_;
    BytePool& cpuPool_;
    SequencePlayer sequencePlayer_;
    std::unique_ptr<GaussianEditor> gaussianEditor_;
    std::shared_ptr<const FrameSequence> pendingSequence_;
    QVariantMap performance_;
    std::uint32_t viewportWidth_ = 0;
    std::uint32_t viewportHeight_ = 0;
    std::array<std::pair<float, float>, 4> attributeRanges_{{{0, 1}, {0, 10}, {0, 1}, {.001f, 1}}};
};
} // namespace orbelio
