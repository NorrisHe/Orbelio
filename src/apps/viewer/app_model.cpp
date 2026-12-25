#include "app_model.hpp"
#include "gaussian_edit_file.hpp"
#include "opening_camera.hpp"
#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QSettings>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>

namespace orbelio {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto uiRefreshInterval = std::chrono::milliseconds(250);
constexpr double mebibyte = 1048576.;
constexpr double millisecondsPerSecond = 1000.;
constexpr int maximumRecentFiles = 10;

QString mebibytes(std::size_t bytes) { return QString::number(double(bytes) / mebibyte, 'f', 2) + " MiB"; }

QString canonicalRecentPath(const QString& path) {
    const QFileInfo info(path);
    const auto canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
}

bool sameRecentPath(const QString& first, const QString& second) {
#ifdef Q_OS_WIN
    return first.compare(second, Qt::CaseInsensitive) == 0;
#else
    return first == second;
#endif
}
} // namespace

AppModel::AppModel(SceneLoader& sceneLoader, ViewportState& viewport, BytePool& cpuPool)
    : sceneLoader_(sceneLoader), viewport_(viewport), cpuPool_(cpuPool),
      sequencePlayer_(sceneLoader, viewport, this) {
    loadRecentFiles();
    connect(&sequencePlayer_, &SequencePlayer::frameRequested, this, &AppModel::frameRequested);
    connect(&sequencePlayer_, &SequencePlayer::frameRequested, this, &AppModel::changed);
    connect(this, &AppModel::sceneChanged, this, &AppModel::inspectorChanged);
    connect(this, &AppModel::sceneCommitted, this, &AppModel::inspectorChanged);
    connect(this, &AppModel::renderSettingsChanged, this, &AppModel::inspectorChanged);
}

AppModel::~AppModel() {
    if (modelRead_) {
        modelRead_->request_stop();
    }
}

void AppModel::installGaussianEditor(IExecutor& worker, IExecutor& completions) {
    gaussianEditor_ = std::make_unique<GaussianEditor>(viewport_, worker, completions);
    connect(this, &AppModel::sceneCommitted, gaussianEditor_.get(), &GaussianEditor::reset);
    connect(gaussianEditor_.get(), &GaussianEditor::editScopeActivated, this, [this](double timestamp) {
        if (sequencePlayer_.active()) {
            sequencePlayer_.seek(timestamp);
        }
    });
    connect(gaussianEditor_.get(), &GaussianEditor::boundsChanged, this, &AppModel::inspectorChanged);
    connect(gaussianEditor_.get(), &GaussianEditor::renderRequested, this, &AppModel::frameRequested);
    connect(gaussianEditor_.get(), &GaussianEditor::renderRequested, this, [this] {
        gaussianEditStatus_.clear();
        Q_EMIT changed();
    });
}

bool AppModel::gaussianEditsDirty() const {
    const auto current = viewport_.content().edits;
    return current != savedGaussianEdits_ &&
           (!current || !savedGaussianEdits_ || *current != *savedGaussianEdits_);
}

bool AppModel::canSaveGaussianEdits() const {
    return !deviceLost_ && !isLoading() && viewport_.hasScene() && !modelPath_.isEmpty() &&
           !modelPath_.startsWith(":/");
}

void AppModel::dismissError() {
    if (loadState_ != LoadState::Error || deviceLost_) {
        return;
    }
    loadState_ = viewport_.hasScene() ? LoadState::Ready : LoadState::Empty;
    ioStatus_ = viewport_.hasScene() ? QString("Loaded %1 Gaussians").arg(viewport_.gaussianCount())
                                     : QStringLiteral("No model loaded");
    Q_EMIT changed();
}

bool AppModel::saveGaussianEditDocument() {
    if (!canSaveGaussianEdits() || !gaussianEditsDirty()) {
        return false;
    }
    const auto current = viewport_.content().edits;
    const auto error = saveGaussianEdits(modelPath_, sequencePlayer_.frameSequence(), current.get());
    if (error.isEmpty()) {
        savedGaussianEdits_ = current;
        gaussianEditStatus_ = QStringLiteral("编辑已保存");
    } else {
        gaussianEditStatus_ = QStringLiteral("保存编辑失败：") + error;
    }
    Q_EMIT changed();
    return error.isEmpty();
}

bool AppModel::exportGaussianPly(const QUrl& destination) {
    if (!gaussianEditor_ || gaussianEditor_->exporting() || gaussianEditor_->dragging() || deviceLost_ ||
        isLoading() || !viewport_.hasScene() || sequencePlayer_.playing() || sequencePlayer_.busy() ||
        !destination.isLocalFile()) {
        return false;
    }
    QStringList sources{modelPath_};
    if (const auto* sequence = sequencePlayer_.frameSequence(); sequence && !sequence->source) {
        sources.reserve(qsizetype(sequence->frames.size()) + 1);
        for (const auto& entry : sequence->frames) {
            sources.append(QString::fromStdString(entry.asset));
        }
    }
    const auto frameAsset = sequencePlayer_.frameAsset();
    gaussianEditor_->exportPly(destination.toLocalFile(),
                               std::move(sources),
                               frameAsset.isEmpty() ? modelPath_ : frameAsset,
                               sceneLoader_.exportReader());
    return true;
}

QString AppModel::modelName() const {
    return modelPath_.isEmpty() ? QStringLiteral("未加载模型") : QFileInfo(modelPath_).fileName();
}

QVariantList AppModel::recentFiles() const {
    QVariantList result;
    result.reserve(recentFiles_.size());
    for (const auto& path : recentFiles_) {
        const QFileInfo info(path);
        result.append(QVariantMap{{"path", path},
                                  {"name", info.fileName()},
                                  {"directory", QDir::toNativeSeparators(info.absolutePath())}});
    }
    return result;
}

void AppModel::loadRecentFiles() {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Orbelio", "Viewer");
    settings.setFallbacksEnabled(false);
    const auto stored = settings.value("recentFiles/paths").toStringList();
    QStringList cleaned;
    for (const auto& raw : stored) {
        if (raw.isEmpty() || raw.startsWith(":/") || !QFileInfo::exists(raw)) {
            continue;
        }
        const auto normalized = canonicalRecentPath(raw);
        const bool duplicate = std::ranges::any_of(
            cleaned, [&](const QString& existing) { return sameRecentPath(existing, normalized); });
        if (!duplicate) {
            cleaned.append(normalized);
            if (cleaned.size() >= maximumRecentFiles) {
                break;
            }
        }
    }
    recentFiles_ = std::move(cleaned);
}

void AppModel::saveRecentFiles() const {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "Orbelio", "Viewer");
    settings.setFallbacksEnabled(false);
    if (recentFiles_.isEmpty()) {
        settings.remove("recentFiles/paths");
    } else {
        settings.setValue("recentFiles/paths", recentFiles_);
    }
}

void AppModel::recordRecentFile(const QString& path) {
    if (path.isEmpty() || path.startsWith(":/")) {
        return;
    }
    const auto normalized = canonicalRecentPath(path);
    if (normalized.isEmpty()) {
        return;
    }
    QStringList updated;
    updated.append(normalized);
    for (const auto& existing : recentFiles_) {
        if (!sameRecentPath(existing, normalized)) {
            updated.append(existing);
            if (updated.size() >= maximumRecentFiles) {
                break;
            }
        }
    }
    if (updated != recentFiles_) {
        recentFiles_ = std::move(updated);
        saveRecentFiles();
        Q_EMIT recentFilesChanged();
    }
}

void AppModel::openRecentFile(const QString& path) {
    if (path.isEmpty()) {
        return;
    }
    loadModel(path);
}

void AppModel::removeRecentFile(const QString& path) {
    const auto normalized = canonicalRecentPath(path);
    const auto previousSize = recentFiles_.size();
    recentFiles_.erase(std::remove_if(recentFiles_.begin(),
                                      recentFiles_.end(),
                                      [&](const QString& existing) {
                                          return sameRecentPath(existing, path) ||
                                                 (!normalized.isEmpty() &&
                                                  sameRecentPath(existing, normalized));
                                      }),
                       recentFiles_.end());
    if (recentFiles_.size() != previousSize) {
        saveRecentFiles();
        Q_EMIT recentFilesChanged();
    }
}

void AppModel::clearRecentFiles() {
    if (recentFiles_.isEmpty()) {
        return;
    }
    recentFiles_.clear();
    saveRecentFiles();
    Q_EMIT recentFilesChanged();
}

QVariantMap AppModel::inspector() const {
    const auto content = previousScene_ ? previousScene_->content : sequencePlayer_.confirmedContent();
    const auto* spatial = content.fdu4d ? &content.fdu4d->spatial : content.scene.get();
    if (!spatial) {
        return {};
    }
    const auto path = previousScene_ ? previousScene_->path : modelPath_;
    QVariantMap result{
        {"name", QFileInfo(path).fileName()},
        {"path", path},
        {"format", QString::fromStdString(spatial->format)},
        {"gaussians", qulonglong(content.fdu4d ? content.fdu4d->sourceCount() : spatial->sourceCount())},
        {"shDegree", spatial->shDegree},
        {"representation", content.fdu4d ? "FDU 4DGS" : "Static 3DGS"},
        {"hasStableIds", bool(content.fdu4d) || content.sequenceIsTracked}};
    std::optional<CenterBounds> centerBounds;
    if (GaussianEditor::needsBoundsMeasurement(content)) {
        const auto* measurement = gaussianEditor_ ? gaussianEditor_->measuredBounds(content) : nullptr;
        if (measurement) {
            centerBounds = measurement->bounds;
            if (!centerBounds) {
                result["boundsUnavailableReason"] = QStringLiteral("当前范围没有可见中心");
            }
        } else {
            result["boundsUnavailableReason"] = QStringLiteral("正在测量当前范围");
        }
    } else {
        centerBounds = spatial->centerBounds;
        if (!centerBounds) {
            result["boundsUnavailableReason"] = QStringLiteral("没有解码中心");
        }
    }
    if (centerBounds) {
        const auto& bounds = *centerBounds;
        result["boundsMinimum"] = QVariantList{bounds.minimum[0], bounds.minimum[1], bounds.minimum[2]};
        result["boundsMaximum"] = QVariantList{bounds.maximum[0], bounds.maximum[1], bounds.maximum[2]};
        const auto sourceCount = content.fdu4d ? content.fdu4d->sourceCount() : spatial->sourceCount();
        result["boundsPartial"] = spatial->count() < sourceCount;
    }
    if (!previousScene_ && sequencePlayer_.active()) {
        result["representation"] = content.fdu4d ? "FDU 4DGS"
                                   : sequencePlayer_.frameSequence()->source
                                       ? QString::fromStdString(spatial->format)
                                       : "PLY Sequence";
        result["framePath"] = sequencePlayer_.frameAsset();
        result["frameIndex"] = sequencePlayer_.frameIndex();
        result["frameTime"] = sequencePlayer_.frameTime();
    }
    return result;
}

void AppModel::setAttributeView(int value) {
    if (value < int(AttributeView::Normal) || value > int(AttributeView::Scale)) {
        return;
    }
    auto settings = viewport_.renderSettings();
    settings.attributeView = AttributeView(value);
    const auto& range = attributeRanges_[std::size_t(value)];
    settings.attributeMinimum = range.first;
    settings.attributeMaximum = range.second;
    setRenderSettings(settings);
}

bool AppModel::setAttributeRange(double minimum, double maximum) {
    return applyRenderControls(viewport_.renderSettings(), std::pair{minimum, maximum});
}

bool AppModel::applyRenderControls(RenderSettings settings, std::optional<std::pair<double, double>> range) {
    if (!range) {
        const auto [minimum, maximum] = attributeRanges_[std::size_t(settings.attributeView)];
        settings.attributeMinimum = minimum;
        settings.attributeMaximum = maximum;
        setRenderSettings(settings);
        return true;
    }
    const auto [minimum, maximum] = *range;
    if (!std::isfinite(minimum) || !std::isfinite(maximum) || minimum >= maximum ||
        std::abs(minimum) > std::numeric_limits<float>::max() ||
        std::abs(maximum) > std::numeric_limits<float>::max() ||
        settings.attributeView == AttributeView::Normal || settings.attributeView == AttributeView::Opacity ||
        (settings.attributeView == AttributeView::Scale && minimum <= 0)) {
        return false;
    }
    settings.attributeMinimum = float(minimum);
    settings.attributeMaximum = float(maximum);
    if (settings.attributeMinimum >= settings.attributeMaximum ||
        (settings.attributeView == AttributeView::Scale &&
         (settings.attributeMinimum <= 0 ||
          std::log(settings.attributeMinimum) >= std::log(settings.attributeMaximum)))) {
        return false;
    }
    attributeRanges_[std::size_t(settings.attributeView)] = {settings.attributeMinimum,
                                                             settings.attributeMaximum};
    setRenderSettings(settings);
    return true;
}

void AppModel::resetAttributeRanges() {
    const auto content = viewport_.content();
    const auto* spatial = content.fdu4d ? &content.fdu4d->spatial : content.scene.get();
    attributeRanges_ = {{{0, 1}, {0, 10}, {0, 1}, {.001f, 1}}};
    if (spatial) {
        attributeRanges_[1] = {0, std::max(1.f, viewport_.camera().distance + spatial->radius * 2)};
        if (spatial->logScaleRange) {
            const auto& range = *spatial->logScaleRange;
            attributeRanges_[3] = {std::exp(range[0]) * .5f, std::exp(range[1]) * 2};
        }
    }
    const auto range = attributeRanges_[std::size_t(attributeView())];
    auto settings = viewport_.renderSettings();
    settings.attributeMinimum = range.first;
    settings.attributeMaximum = range.second;
    viewport_.setRenderSettings(settings);
}

void AppModel::restoreLastScene() {
    if (!previousScene_) {
        return;
    }
    viewport_.restoreContent(previousScene_->content);
    viewport_.setCamera(previousScene_->camera);
    modelPath_ = previousScene_->path;
    savedGaussianEdits_ = previousScene_->savedEdits;
    gaussianEditStatus_ = previousScene_->editStatus;
    hasSavedOpeningCamera_ = savedOpeningCamera(modelPath_).has_value();
    previousScene_.reset();
    sequencePlayer_.resume();
    resetMeasurements();
    performance_.clear();
    lastUiRefresh_ = {};
    Q_EMIT sceneChanged();
}

void AppModel::resetMeasurements() {
    metrics_.clear();
    sceneFrames_ = 0;
}

void AppModel::setRenderSettings(RenderSettings settings) {
    if (settings == viewport_.renderSettings()) {
        return;
    }
    viewport_.setRenderSettings(settings);
    resetMeasurements();
    performance_.clear();
    lastUiRefresh_ = {};
    Q_EMIT renderSettingsChanged();
    Q_EMIT changed();
    Q_EMIT frameRequested();
}

void AppModel::setMaxGaussians(int value) {
    auto settings = viewport_.renderSettings();
    settings.maxGaussians = std::clamp(value, 0, int(ModelLimits{}.maxGaussians));
    setRenderSettings(settings);
}

void AppModel::setUploadGaussiansPerFrame(int value) {
    auto settings = viewport_.renderSettings();
    settings.uploadGaussiansPerFrame = std::clamp(value, 0, int(ModelLimits{}.maxGaussians));
    setRenderSettings(settings);
}

void AppModel::setGpuPreviewBytes(std::size_t bytes) {
    auto settings = viewport_.renderSettings();
    settings.gpuPreviewBytes = bytes;
    sceneLoader_.setGpuPreviewBytes(bytes);
    setRenderSettings(settings);
    sequencePlayer_.previewBudgetChanged();
}

void AppModel::trimMemory(std::size_t cacheBytes) {
    cpuPool_.trim();
    sequencePlayer_.trimCache(cacheBytes);
    refreshCpuResourceRows();
}

void AppModel::setMemoryCeilings(MemoryCeilings cpu, MemoryCeilings gpu) {
    cpuCeilings_ = cpu;
    gpuCeilings_ = gpu;
    refreshCpuResourceRows();
}

void AppModel::refreshCpuResourceRows() {
    if (const auto entry = performance_.find("resourceRows"); entry != performance_.end()) {
        auto rows = entry.value().toMap();
        addMemoryCeilingRows(rows);
        addCpuMemoryRows(rows);
        if (rows != entry.value().toMap()) {
            entry.value() = rows;
            Q_EMIT changed();
        }
    }
}

QString AppModel::loadState() const {
    switch (loadState_) {
    case LoadState::Empty:
        return "Empty";
    case LoadState::Loading:
        return "Loading";
    case LoadState::Ready:
        return "Ready";
    case LoadState::Error:
        return "Error";
    }
    return "Error";
}

void AppModel::failModelLoad(QString error) {
    pendingRequest_.reset();
    uploadPendingVersion_.reset();
    pendingSequence_.reset();
    loadingFileName_.clear();
    uploadProgress_ = -1.;
    restoreLastScene();
    loadState_ = LoadState::Error;
    ioStatus_ = "Model error: " + error;
    Q_EMIT changed();
}

void AppModel::completeModelLoad(const QString& path, SceneLoadResult result) {
    if (result.scene || result.fdu4d) {
        sequencePlayer_.suspend();
        loadState_ = LoadState::Loading;
        resetMeasurements();
        performance_.clear();
        lastUiRefresh_ = {};
        if (!previousScene_) {
            previousScene_ = DisplayedScene{viewport_.content(),
                                            viewport_.camera(),
                                            modelPath_,
                                            savedGaussianEdits_,
                                            gaussianEditStatus_};
        }
        if (result.fdu4d) {
            viewport_.setFdu4d(std::move(result.fdu4d));
        } else {
            viewport_.setScene(std::move(result.scene));
        }
        pendingSequence_ = std::move(result.sequence);
        if (pendingSequence_) {
            viewport_.setSequenceFrame(viewport_.content().scene,
                                       pendingSequence_->frames.front().timestampSeconds,
                                       pendingSequence_->trackedGaussians != 0);
        }
        modelPath_ = path;
        auto edits = loadGaussianEdits(path, pendingSequence_.get(), viewport_.gaussianCount());
        viewport_.setEditDocument(edits.document);
        savedGaussianEdits_ = std::move(edits.document);
        gaussianEditStatus_ = std::move(edits.error);
        applyOpeningCamera(result);
        uploadPendingVersion_ = viewport_.sceneVersion();
        ioStatus_ = "Preparing " + modelName() + " for display...";
        Q_EMIT sceneLoaded(result.ioMilliseconds);
        Q_EMIT sceneChanged();
    } else {
        failModelLoad(QString::fromStdString(result.error));
        return;
    }
    Q_EMIT changed();
}

void AppModel::applyOpeningCamera(const SceneLoadResult& result) {
    const auto saved = savedOpeningCamera(modelPath_);
    hasSavedOpeningCamera_ = saved.has_value();
    if (saved) {
        viewport_.setCamera(*saved);
        return;
    }
    if (const auto authored = authoredOpeningCamera(modelPath_)) {
        viewport_.setCamera(*authored);
        return;
    }
    if (result.openingCamera) {
        viewport_.setCamera(*result.openingCamera);
        return;
    }
    if (const auto& bounds = result.openingBounds) {
        std::array<float, 3> center{};
        std::array<double, 3> span{};
        for (std::size_t axis = 0; axis < center.size(); ++axis) {
            center[axis] = std::midpoint(bounds->minimum[axis], bounds->maximum[axis]);
            span[axis] = double(bounds->maximum[axis]) - bounds->minimum[axis];
        }
        auto camera = viewport_.camera();
        camera.fit(center, float(.5 * std::hypot(span[0], span[1], span[2])));
        viewport_.setCamera(camera);
    }
}

bool AppModel::updateOpeningCamera(const std::optional<CameraState>& camera) {
    if (deviceLost_ || isLoading() || !viewport_.hasScene() || !setSavedOpeningCamera(modelPath_, camera)) {
        return false;
    }
    hasSavedOpeningCamera_ = camera.has_value();
    Q_EMIT changed();
    return true;
}

bool AppModel::saveOpeningCamera() { return updateOpeningCamera(viewport_.camera()); }

bool AppModel::clearOpeningCamera() { return updateOpeningCamera(std::nullopt); }

void AppModel::loadModel(const QString& path, bool allowRelated) {
    if (deviceLost_) {
        return;
    }
    lastRenderFailure_ = RenderFailure::None;
    sequencePlayer_.setPlaying(false);
    if (modelRead_) {
        modelRead_->request_stop();
    }
    pendingRequest_ = LoadRequest{++requestGeneration_, path, allowRelated};
    uploadPendingVersion_.reset();
    loadingFileName_ = QFileInfo(path).fileName();
    uploadProgress_ = -1.;
    loadState_ = LoadState::Loading;
    ioStatus_ =
        modelRead_ ? "Waiting to load " + loadingFileName_ + "..." : "Loading " + loadingFileName_ + "...";
    dispatchPendingRequest();
    Q_EMIT changed();
}

void AppModel::dispatchPendingRequest() {
    if (modelRead_ || !pendingRequest_) {
        return;
    }
    const auto request = std::move(*pendingRequest_);
    pendingRequest_.reset();
    const QPointer<AppModel> receiver(this);
    modelRead_.emplace();
    const bool accepted = sceneLoader_.load(
        request.path.toUtf8().toStdString(),
        [receiver, request](SceneLoadResult result) {
            if (receiver) {
                receiver->finishModelRead(request, std::move(result));
            }
        },
        modelRead_->get_token(),
        request.allowRelated);
    if (!accepted) {
        modelRead_.reset();
        failModelLoad("IO queue is busy or stopped; try opening the file again");
    }
}

void AppModel::finishModelRead(const LoadRequest& request, SceneLoadResult result) {
    modelRead_.reset();
    if (request.id == requestGeneration_) {
        completeModelLoad(request.path, std::move(result));
    }
    result.scene.reset();
    result.fdu4d.reset();
    result.sequence.reset();
    dispatchPendingRequest();
    if (loadState_ == LoadState::Empty) {
        ioStatus_ = "No model loaded";
        Q_EMIT changed();
    }
}

void AppModel::openFiles(const QList<QUrl>& urls) {
    if (deviceLost_) {
        return;
    }
    if (urls.size() != 1 || !urls.front().isLocalFile()) {
        ++requestGeneration_;
        if (modelRead_) {
            modelRead_->request_stop();
        }
        failModelLoad("Open one local Gaussian model at a time");
        return;
    }
    loadModel(urls.front().toLocalFile());
}

void AppModel::unloadModel() {
    sequencePlayer_.clear();
    pendingSequence_.reset();
    ++requestGeneration_;
    if (modelRead_) {
        modelRead_->request_stop();
    }
    pendingRequest_.reset();
    uploadPendingVersion_.reset();
    previousScene_.reset();
    viewport_.setScene({});
    modelPath_.clear();
    loadingFileName_.clear();
    uploadProgress_ = -1.;
    savedGaussianEdits_.reset();
    gaussianEditStatus_.clear();
    hasSavedOpeningCamera_ = false;
    loadState_ = LoadState::Empty;
    ioStatus_ = modelRead_ ? "Unloaded; cancelling the pending read" : "No model loaded";
    resetMeasurements();
    performance_.clear();
    lastUiRefresh_ = {};
    Q_EMIT sceneChanged();
    Q_EMIT sceneCommitted();
    Q_EMIT changed();
}

bool AppModel::cancelModelLoad(std::uint64_t generation) {
    if (requestGeneration_ != generation || loadState_ != LoadState::Loading) {
        return false;
    }
    ++requestGeneration_;
    if (modelRead_) {
        modelRead_->request_stop();
    }
    pendingRequest_.reset();
    uploadPendingVersion_.reset();
    pendingSequence_.reset();
    loadingFileName_.clear();
    uploadProgress_ = -1.;
    restoreLastScene();
    loadState_ = viewport_.hasScene() ? LoadState::Ready : LoadState::Empty;
    ioStatus_ = "Model load cancelled";
    Q_EMIT changed();
    Q_EMIT frameRequested();
    return true;
}

bool AppModel::finishSceneUpload(const FrameStats& frame) {
    const bool plyPreview = pendingSequence_ && viewport_.renderSettings().sequencePreview;
    const bool visiblePreview = (frame.limitedGpuPreview || plyPreview) && frame.submittedGaussians;
    if (!uploadPendingVersion_ || *uploadPendingVersion_ != frame.sceneVersion || !frame.gaussianCount ||
        (frame.refining && !visiblePreview)) {
        return false;
    }
    uploadPendingVersion_.reset();
    previousScene_.reset();
    loadingFileName_.clear();
    uploadProgress_ = -1.;
    loadState_ = LoadState::Ready;
    recordRecentFile(modelPath_);
    resetAttributeRanges();
    if (frame.reducedPlyPreview) {
        ioStatus_ =
            QString("PLY preview · %1 of %2 Gaussians").arg(frame.budgetedGaussians).arg(frame.gaussianCount);
    } else if (frame.limitedGpuPreview) {
        ioStatus_ = QString("GPU preview · %1 source Gaussians").arg(frame.gaussianCount);
    } else {
        ioStatus_ = QString("Loaded %1 Gaussians").arg(frame.gaussianCount);
    }
    if (viewport_.content().fdu4d) {
        sequencePlayer_.activateFdu4d(viewport_.content().fdu4d);
    } else {
        sequencePlayer_.activate(std::move(pendingSequence_), viewport_.content().scene);
    }
    Q_EMIT sceneCommitted();
    Q_EMIT renderSettingsChanged();
    Q_EMIT frameRequested();
    return true;
}

void AppModel::addFrameSamples(const FrameStats& stats) {
    if (!stats.gaussianCount || ++sceneFrames_ <= warmupSceneFrames) {
        return;
    }
    auto add = [&](std::string_view key, std::optional<double> value) {
        auto entry = metrics_.find(key);
        if (entry == metrics_.end()) {
            entry = metrics_.try_emplace(std::string(key)).first;
        }
        entry->second.add(value);
    };
    add("completedIntervalMs", stats.frameIntervalMs);
    add("presentationIntervalMs", stats.presentationIntervalMs);
    add("completeFrameMs", stats.completeFrameMs);
    add("engineBlockingMs", stats.cpuSubmitMs);
    add("qtCompletionWaitMs", stats.gpuWaitMs);
    add("backendWaitMs", stats.backendWaitMs);
    add("allGpuWaitsMs", stats.backendWaitMs + stats.gpuWaitMs);
    add("queryReadbackCpuMs", stats.queryReadbackCpuMs);
    add("qtCompositionCpuSpanMs", std::max(0., stats.completeFrameMs - stats.cpuSubmitMs));
    add("gpuPreprocessMs", stats.projectionGpuMs);
    add("gpuDepthSortMs", stats.sortingGpuMs);
    add("gpuRasterMs", stats.rasterGpuMs);
    add("gpuImageComposeMs", stats.composeGpuMs);
    add("gpuGsStagesMs", stats.gpuRenderMs);
    add("temporalEvaluationCpuMs", stats.temporalEvaluationCpuMs);
}

QVariantMap AppModel::timingRows() const {
    QVariantMap rows;
    for (const auto& [key, metric] : metrics_) {
        const auto p50 = metric.percentile(.5);
        const auto p95 = metric.percentile(.95);
        rows[QString::fromStdString(key)] =
            p50 ? QString::number(*p50, 'f', 2) + " / " + QString::number(*p95, 'f', 2) : "Unavailable";
    }
    return rows;
}

QVariantMap AppModel::resourceRows(const BackendStats& backend) const {
    QVariantMap rows;
    auto row = [&](QString name, QString value) { rows[name] = std::move(value); };
    addMemoryCeilingRows(rows);
    addCpuMemoryRows(rows);
    row("Model buffers", mebibytes(backend.modelBytes));
    row("GPU model required", mebibytes(backend.modelRequiredBytes + backend.modelRequiredStagingBytes));
    if (backend.gpuPreviewBudgetBytes) {
        row("GPU preview resident / limit",
            mebibytes(backend.modelResidentBytes) + " / " + mebibytes(backend.gpuPreviewBudgetBytes));
        row("GPU preview pages / evictions",
            QString::number(backend.modelResidentPages) + " / " +
                QString::number(backend.modelPageEvictions));
    }
    row("Preprocess buffers", mebibytes(backend.preprocessingBytes));
    row("Sort scratch", mebibytes(backend.sortingBytes));
    row("Pixel buffers + target", mebibytes(backend.pixelBytes + backend.imageReservedBytes));
    row("Statistics / capture", mebibytes(backend.telemetryBytes));
    row("GS reserved / growths",
        mebibytes(backend.gsReservedBytes) + " / " + QString::number(backend.gsGrowths));
    row("VMA used / reserved",
        mebibytes(backend.allocatorUsedBytes) + " / " + mebibytes(backend.allocatorReservedBytes));
    row("VMA used peak", mebibytes(backend.allocatorPeakBytes));
    row("GPU allocation limit",
        backend.allocatorBudgetBytes ? mebibytes(backend.allocatorBudgetBytes) : QStringLiteral("Automatic"));
    row("GS allocations / reuse",
        QString::number(backend.gsBufferAllocations) + " / " + QString::number(backend.gsBufferReuses));
    row("Image creates / growths",
        QString::number(backend.imageAllocations) + " / " +
            QString::number(backend.imageAllocations ? backend.imageAllocations - 1 : 0));
    return rows;
}

void AppModel::addCpuMemoryRows(QVariantMap& rows) const {
    const auto cpu = cpuPool_.stats();
    const auto resident = sceneLoader_.residentBytes();
    const auto cacheOnly = std::min(resident, sequencePlayer_.discardableCacheBytes());
    rows["CPU required"] = mebibytes(resident - cacheOnly + cpu.activeBytes);
    rows["CPU allocated"] = mebibytes(resident + cpu.reservedBytes);
    rows["CPU scenes + queued"] = mebibytes(resident);
    rows["CPU scene peak"] = mebibytes(sceneLoader_.residentPeakBytes());
    rows["Input active / reserved"] = mebibytes(cpu.activeBytes) + " / " + mebibytes(cpu.reservedBytes);
    rows["Input peak / allocations"] = mebibytes(cpu.peakBytes) + " / " + QString::number(cpu.allocations);
}

void AppModel::addMemoryCeilingRows(QVariantMap& rows) const {
    const auto formatted = [](std::optional<std::size_t> bytes) {
        return bytes ? mebibytes(*bytes) : QStringLiteral("Unavailable");
    };
    rows["CPU usable maximum"] = formatted(cpuCeilings_.usable);
    rows["CPU application maximum"] = formatted(cpuCeilings_.application);
    rows["GPU usable maximum"] = formatted(gpuCeilings_.usable);
    rows["GPU model application maximum"] = formatted(gpuCeilings_.application);
}

void AppModel::refreshPerformancePanel(const FrameReport& report) {
    const auto& frame = report.frame;
    const auto& backend = report.backend;
    const auto interval = metrics_.find("completedIntervalMs");
    const auto mean = interval == metrics_.end() ? std::optional<double>{} : interval->second.mean();
    performance_ = {{"gaussians", QVariant::fromValue<qulonglong>(frame.gaussianCount)}};
    performance_["fps"] = mean && *mean > 0 ? QVariant(millisecondsPerSecond / *mean) : QVariant();
    performance_["timingRows"] = timingRows();
    performance_["samples"] =
        static_cast<int>(metrics_.contains("completeFrameMs") ? metrics_.at("completeFrameMs").count() : 0);
    performance_["visible"] =
        backend.visibleGaussians ? QVariant::fromValue<qulonglong>(*backend.visibleGaussians) : QVariant();
    performance_["resourceRows"] = resourceRows(backend);
    performance_["submittedGaussians"] = QVariant::fromValue<qulonglong>(frame.submittedGaussians);
    performance_["budgetedGaussians"] = QVariant::fromValue<qulonglong>(frame.budgetedGaussians);
    performance_["refining"] = frame.refining;
    performance_["reducedPlyPreview"] = frame.reducedPlyPreview;
}

void AppModel::acceptFrame(const FrameReport& report, const QString& error) {
    lastRenderFailure_ = error.isEmpty() ? RenderFailure::None : report.frame.failure;
    if (report.frame.failure == RenderFailure::DeviceLost) {
        deviceLost_ = true;
        unloadModel();
        loadState_ = LoadState::Error;
        ioStatus_ = "Vulkan device lost: " + error + ". Restart the viewer.";
        Q_EMIT changed();
        return;
    }
    const auto generation = requestGeneration_;
    const auto sequenceFrame = sequencePlayer_.acceptFrame(report.frame, error);
    if (generation != requestGeneration_) {
        return;
    }
    if (sequenceFrame == SequencePlayer::FrameAcceptance::FailedConsumed) {
        Q_EMIT changed();
        return;
    }
    if (!error.isEmpty()) {
        if (report.frame.sceneVersion && report.frame.sceneVersion != viewport_.sceneVersion()) {
            return;
        }
        uploadPendingVersion_.reset();
        pendingSequence_.reset();
        loadingFileName_.clear();
        uploadProgress_ = -1.;
        restoreLastScene();
        loadState_ = LoadState::Error;
        ioStatus_ = "Render error: " + error;
        Q_EMIT changed();
        return;
    }
    const auto& frame = report.frame;
    if (sequenceFrame != SequencePlayer::FrameAcceptance::Committed &&
        frame.sceneVersion != viewport_.sceneVersion()) {
        return;
    }
    if (uploadPendingVersion_ && *uploadPendingVersion_ == frame.sceneVersion &&
        frame.budgetedGaussians > 0) {
        uploadProgress_ =
            std::clamp(double(frame.submittedGaussians) / double(frame.budgetedGaussians), 0., 1.);
    }
    const bool sceneBecameReady = finishSceneUpload(frame);
    if (gaussianEditor_) {
        gaussianEditor_->observeFrame(frame);
        if (!isLoading() && viewport_.hasScene() && !previousScene_) {
            gaussianEditor_->measureBounds(sequencePlayer_.confirmedContent());
        }
    }
    if (sequenceFrame == SequencePlayer::FrameAcceptance::Committed) {
        Q_EMIT inspectorChanged();
    }
    if (generation != requestGeneration_) {
        return;
    }
    if (viewportWidth_ != frame.viewportWidth || viewportHeight_ != frame.viewportHeight) {
        resetMeasurements();
    }
    viewportWidth_ = frame.viewportWidth;
    viewportHeight_ = frame.viewportHeight;
    addFrameSamples(frame);
    const auto now = Clock::now();
    if (!sceneBecameReady && !frame.refining && !performance_.value("refining").toBool() &&
        lastUiRefresh_.time_since_epoch().count() && now - lastUiRefresh_ < uiRefreshInterval) {
        return;
    }
    lastUiRefresh_ = now;
    refreshPerformancePanel(report);
    Q_EMIT changed();
    if (frame.refining && generation == requestGeneration_ && !sequencePlayer_.awaitingNewPreviewFrame()) {
        Q_EMIT frameRequested();
    }
}

} // namespace orbelio
