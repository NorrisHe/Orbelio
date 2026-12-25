#include <app_model.hpp>
#include <asset_reader.hpp>
#include <gaussian_export.hpp>
#include "fdu_fixture.hpp"
#include "dynamic_npz_fixture.hpp"
#include <QCoreApplication>
#include <QDataStream>
#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QSettings>
#include <deque>
#include <iostream>
#include <stdexcept>

namespace {
constexpr std::size_t guitarCount = 90854;
constexpr std::size_t bikerCount = 152746;
constexpr int rapidRequests = 100;
const QString guitarPath = ORBELIO_SAMPLE_DIR "/guitar/guitar.compressed.ply";
const QString bikerPath = ORBELIO_SAMPLE_DIR "/biker/biker.compressed.ply";

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class ManualExecutor final : public orbelio::IExecutor {
public:
    bool acceptsTasks = true;
    std::deque<Task> tasks;
    std::size_t maximumPending = 0;

    bool tryPost(Task task, std::size_t) override {
        if (!acceptsTasks || !task) {
            return false;
        }
        tasks.push_back(std::move(task));
        maximumPending = std::max(maximumPending, tasks.size());
        return true;
    }

    void runOne() {
        require(!tasks.empty(), "No queued task");
        auto task = std::move(tasks.front());
        tasks.pop_front();
        task();
    }
};

class CountingReader final : public orbelio::IAssetReader {
public:
    QStringList paths;
    orbelio::QtAssetReader reader;
    bool streams = false;

    orbelio::BytePool::Lease read(std::string_view asset,
                                  orbelio::BytePool& pool,
                                  std::size_t limit) override {
        paths.append(QString::fromUtf8(asset.data(), qsizetype(asset.size())));
        return reader.read(asset, pool, limit);
    }

    std::unique_ptr<orbelio::IAssetStream> openStream(std::string_view asset) override {
        if (!streams) {
            return {};
        }
        paths.append(QString::fromUtf8(asset.data(), qsizetype(asset.size())));
        return reader.openStream(asset);
    }
};

struct Fixture {
    explicit Fixture(orbelio::ModelLimits limits = {}) : loader(worker, completions, reader, pool, limits) {}

    orbelio::BytePool pool{orbelio::SceneLoader::modelByteBudget};
    CountingReader reader;
    ManualExecutor worker;
    ManualExecutor completions;
    orbelio::SceneLoader loader;
    orbelio::ViewportState viewport;
    std::unique_ptr<orbelio::AppModel> model = std::make_unique<orbelio::AppModel>(loader, viewport, pool);

    void completeRead() {
        worker.runOne();
        completions.runOne();
    }

    void completeFrame() {
        orbelio::FrameReport report{};
        report.frame.sceneVersion = viewport.sceneVersion();
        report.frame.gaussianCount = viewport.gaussianCount();
        report.frame.sceneUploads = 1;
        model->acceptFrame(report, {});
    }

    void loadReady(const QString& path) {
        model->loadModel(path);
        completeRead();
        completeFrame();
        require(model->loadState() == "Ready", "Model did not reach Ready");
    }
};

void selectionTracksPlyFrameAndKeepsFduIdentity() {
    ManualExecutor worker;
    ManualExecutor completions;
    orbelio::ViewportState viewport;
    orbelio::GaussianEditor editor(viewport, worker, completions);
    const auto observe = [&] {
        orbelio::FrameStats stats{};
        stats.sceneVersion = viewport.sceneVersion();
        stats.viewportWidth = 100;
        stats.viewportHeight = 100;
        editor.observeFrame(stats);
    };
    auto ply = std::make_shared<orbelio::StaticScene>();
    ply->positions = {0, 0, 0};
    ply->opacityLogits = {1};
    viewport.setScene(ply);
    viewport.setSequenceFrame(ply, 0);
    observe();
    editor.select({0, 0}, {1, 1}, 0, 0);
    worker.runOne();
    completions.runOne();
    require(editor.count() == 1, "Current PLY frame was not selected");
    const std::array translation{.25f, 0.f, 0.f};
    require(editor.translate(.25, 0, 0) &&
                viewport.frame(0, 100, 100).transforms->at(0).offset == translation,
            "PLY translation was not published for the current frame");
    editor.select({0, 0}, {1, 1}, 0, 0);
    viewport.setSequenceFrame(ply, 1);
    observe();
    worker.runOne();
    require(editor.count() == 0 && !editor.busy() && completions.tasks.empty(),
            "A stale PLY query published results after changing frames");
    require(!viewport.frame(0, 100, 100).transforms,
            "An independent PLY frame inherited another frame's edit");
    viewport.setSequenceFrame(ply, 0);
    require(viewport.frame(0, 100, 100).transforms->at(0).offset == translation,
            "Returning to an edited PLY frame lost its translation");

    editor.reset();
    viewport.setSequenceFrame(ply, 0, true);
    observe();
    editor.select({0, 0}, {1, 1}, 0, 0);
    worker.runOne();
    completions.runOne();
    const auto trackedMarkers = editor.markers();
    editor.select({0, 0}, {0, 0}, 0, 0);
    auto laterPly = std::make_shared<orbelio::StaticScene>();
    laterPly->positions = {-.5f, 0, 0};
    laterPly->opacityLogits = {1};
    viewport.setSequenceFrame(laterPly, 1, true);
    observe();
    worker.runOne();
    completions.runOne();
    require(editor.count() == 1 && !editor.busy() && !editor.markers().empty() &&
                editor.markers() != trackedMarkers,
            "A tracked PLY seek lost the selected identity or applied an obsolete query");
    require(!viewport.frame(0, 100, 100).transforms && editor.translate(.25, 0, 0) &&
                viewport.transforms(1.)->at(0).offset == translation && !viewport.transforms(std::nullopt),
            "Tracked selection must still commit edits to the current PLY frame");

    editor.reset();
    auto fdu = std::make_shared<orbelio::Fdu4dScene>();
    fdu->spatial.positions = {0, 0, 0};
    fdu->spatial.opacityLogits = {1};
    fdu->times = {0};
    fdu->variances = {1};
    fdu->velocities = {.5f, 0, 0};
    viewport.setFdu4d(fdu);
    observe();
    editor.select({0, 0}, {1, 1}, 0, 0);
    worker.runOne();
    completions.runOne();
    const auto before = editor.markers();
    require(editor.translate(.25, 0, 0) && editor.markers() != before,
            "FDU translation did not move its marker");
    const auto translated = editor.markers();
    viewport.setFduTime(.5);
    observe();
    require(editor.count() == 1 && !editor.markers().empty() && editor.markers() != translated &&
                viewport.frame(0, 100, 100).transforms->at(0).offset == translation,
            "FDU seek discarded the selected source identity or used its stale projected center");
    const auto later = editor.markers();
    editor.undo();
    require(!viewport.frame(0, 100, 100).transforms && editor.markers() != later,
            "Undo after FDU seek did not clear the source translation");
    editor.redo();
    require(editor.markers() == later, "Redo after an FDU seek did not restore the translated center");
    require(editor.rotate(0, 0, 90) && editor.scale(2), "Could not transform the FDU selection");
    viewport.setFduTime(1);
    const std::array ids{std::size_t(0)};
    const auto moved = orbelio::gaussianSelectionCentroid(viewport.frame(0, 100, 100), ids);
    require(moved && std::abs((*moved)[0] - .5) < 1e-5 && std::abs((*moved)[1] - .5) < 1e-5,
            "FDU source motion did not rotate and scale around the evaluated selection centroid");
    observe();
    const auto selectedBounds = editor.selectionBounds();
    require(selectedBounds["minimum"] == selectedBounds["maximum"] &&
                std::abs(selectedBounds["maximum"].toList().value(1).toDouble() - .5) < 1e-5,
            "Inspector selection bounds did not include conditioned and edited geometry");
    const auto committed = viewport.transforms(std::nullopt);
    const auto gestureStart = editor.pivot();
    const auto gestureEnd = gestureStart + QPointF(.1, 0);
    require(editor.beginDrag(0, gestureStart), "Could not start an FDU translation handle");
    editor.updateDrag(gestureEnd);
    require(viewport.frame(0, 100, 100).dragPreview.has_value() &&
                viewport.transforms(std::nullopt) == committed,
            "Drag preview changed the committed FDU edit document");
    viewport.setFduTime(.25);
    require(!viewport.frame(0, 100, 100).dragPreview.has_value() &&
                viewport.frame(0, 100, 100).transforms == committed,
            "Preview leaked into a different FDU time");
    editor.finishDrag(gestureEnd);
    require(!editor.dragging() && viewport.transforms(std::nullopt) == committed,
            "FDU seek allowed a stale gesture to commit");
    require(editor.setOpacity(.5) && editor.hideSelection() && editor.markers().empty() &&
                editor.canRestoreVisibility(),
            "FDU hide did not suppress the selected source");
    viewport.setFduTime(.75);
    observe();
    require(editor.markers().empty() && editor.deleteSelection() &&
                viewport.transforms(std::nullopt)->at(0).visibility == orbelio::GaussianVisibility::Deleted,
            "FDU hidden or deleted source did not persist after Seek");
    editor.clear();
    require(editor.restoreVisibility() && viewport.transforms(std::nullopt)->at(0).opacity == .5f &&
                orbelio::gaussianSelectionCentroid(viewport.frame(0, 100, 100), ids),
            "Restoring deleted FDU geometry lost its opacity or source transform");
    editor.select({0, 0}, {1, 1}, 0, 0);
    worker.runOne();
    completions.runOne();
    require(editor.cropToSelection() && editor.cropped(), "Could not crop the FDU source selection");
    const auto crop = viewport.frame(0, 100, 100).crop;
    viewport.setFduTime(.25);
    observe();
    require(crop && *crop == orbelio::GaussianCrop{0} && crop == viewport.frame(0, 100, 100).crop,
            "FDU crop did not preserve source IDs over Seek");
    editor.undo();
    require(!viewport.frame(0, 100, 100).crop, "FDU crop could not be undone after Seek");
}

void fduInspectorMeasuresOnlyItsCurrentEditedTime() {
    QTemporaryDir directory;
    const auto path = directory.filePath("bounds.fdu4d");
    QFile source(path);
    const auto fixtureBytes = fdu_fixture::model();
    require(directory.isValid() && source.open(QIODevice::WriteOnly) &&
                source.write(fixtureBytes.data(), qsizetype(fixtureBytes.size())) ==
                    qsizetype(fixtureBytes.size()),
            "Could not create FDU bounds fixture");
    source.close();
    Fixture fixture;
    fixture.model->installGaussianEditor(fixture.worker, fixture.completions);
    fixture.loadReady(path);
    const auto processTimer = [&] {
        QEventLoop loop;
        QTimer timer;
        timer.setSingleShot(true);
        timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
        timer.start(180);
        loop.exec();
        require(!fixture.worker.tasks.empty(), "Inspector did not schedule bounds on the worker");
    };
    require(!fixture.model->inspector().contains("boundsMinimum"), "Unmeasured FDU used static bounds");
    processTimer();
    fixture.worker.runOne();
    const auto initial = fixture.viewport.frame(0, 100, 100);
    fixture.viewport.setFduTime(initial.fdu4d->endTime);
    fixture.completeFrame();
    fixture.completions.runOne();
    require(!fixture.model->inspector().contains("boundsMinimum"),
            "A delayed result published at the wrong time");
    processTimer();
    fixture.worker.runOne();
    fixture.completions.runOne();
    const auto prior = fixture.model->inspector();
    require(prior.contains("boundsMinimum") && prior["hasStableIds"].toBool(),
            "Inspector did not publish measured FDU source bounds");
    const auto move = std::make_shared<orbelio::GaussianTransforms>();
    move->emplace(0, orbelio::GaussianTransform{.offset = {3, 0, 0}});
    fixture.viewport.setEdits(std::nullopt,
                              {move, std::make_shared<orbelio::GaussianCrop>(orbelio::GaussianCrop{0})});
    fixture.completeFrame();
    require(!fixture.model->inspector().contains("boundsMinimum"), "Edited scene still advertised old range");
    processTimer();
    fixture.worker.runOne();
    fixture.completions.runOne();
    const auto changed = fixture.model->inspector();
    const auto priorX = prior["boundsMinimum"].toList().value(0).toDouble();
    const auto movedX = changed["boundsMinimum"].toList().value(0).toDouble();
    require(changed.contains("boundsMinimum") && changed["boundsMinimum"] == changed["boundsMaximum"] &&
                std::abs(movedX - priorX - 3.) < 1e-5,
            "Inspector bounds did not follow the cropped and translated FDU source");
}

void gaussianPlyExportBakesEditsAndStreamsFduPages() {
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create export directory");
    const auto input = directory.filePath("source.ply");
    const auto output = directory.filePath("edited.ply");
    require(QFile::copy(guitarPath, input), "Could not copy the export source");
    Fixture fixture;
    fixture.model->installGaussianEditor(fixture.worker, fixture.completions);
    const auto exportFile = [&](const QString& path) {
        require(fixture.model->exportGaussianPly(QUrl::fromLocalFile(path)), "Export was not scheduled");
        fixture.worker.runOne();
        fixture.completions.runOne();
        return fixture.model->gaussianEditor()->exportStatus();
    };
    fixture.loadReady(input);
    const auto source = fixture.viewport.content().scene;
    auto edits = std::make_shared<orbelio::GaussianTransforms>();
    edits->emplace(2,
                   orbelio::GaussianTransform{.offset = {.25f, .5f, .75f}, .logScale = .1f, .opacity = .25f});
    edits->emplace(8, orbelio::GaussianTransform{.visibility = orbelio::GaussianVisibility::Deleted});
    edits->emplace(10, orbelio::GaussianTransform{.visibility = orbelio::GaussianVisibility::Hidden});
    fixture.viewport.setEdits(
        std::nullopt, {edits, std::make_shared<orbelio::GaussianCrop>(orbelio::GaussianCrop{2, 8, 10})});
    require(exportFile(input).contains(QStringLiteral("失败")), "Export could overwrite its own source");
    require(QFileInfo(input).size() == QFileInfo(guitarPath).size(), "Source PLY was changed");
    require(exportFile(output) == QStringLiteral("模型已导出"), "Could not complete PLY export");
    Fixture reopened;
    reopened.loadReady(output);
    const auto result = reopened.viewport.content().scene;
    require(result->count() == 2 && result->opacityLogits[1] == -100.f &&
                std::abs(result->opacityLogits[0] - std::log(1.f / 3.f)) < 1e-5 &&
                std::abs(result->positions[0] - source->positions[6] * std::exp(.1f) - .25f) < 1e-6 &&
                std::abs(result->logScales[0] - source->logScales[6] - .1f) < 1e-5 &&
                result->sh0[0] == source->sh0[6],
            "Exported geometry, opacity, cleanup or SH did not reopen faithfully");

    const auto sequencePath = directory.filePath("export.gsseq");
    QFile manifest(sequencePath);
    const QByteArray sequence = R"({"schema":"orbelio.ply-sequence","version":1,"endTimeSeconds":1,)"
                                R"("frames":[{"timestampSeconds":0,"path":"source.ply"}]})";
    require(manifest.open(QIODevice::WriteOnly) && manifest.write(sequence) == sequence.size(),
            "Could not create PLY sequence for export");
    manifest.close();
    orbelio::ModelLimits limits;
    limits.plySequencePreview = true;
    limits.gpuPreviewBytes = orbelio::ModelLimits::mebibyte;
    Fixture ply(limits);
    ply.reader.streams = true;
    ply.model->installGaussianEditor(ply.worker, ply.completions);
    ply.loadReady(sequencePath);
    require(ply.viewport.content().scene->count() < guitarCount, "Sequence fixture did not use reduced PLY");
    const auto framePath = directory.filePath("exported-frame.ply");
    require(ply.model->exportGaussianPly(QUrl::fromLocalFile(framePath)),
            "Current PLY frame export was not scheduled");
    ply.worker.runOne();
    ply.completions.runOne();
    require(ply.model->gaussianEditor()->exportStatus() == QStringLiteral("模型已导出"),
            "Could not export the full PLY frame");
    reopened.loadReady(framePath);
    require(reopened.viewport.gaussianCount() == guitarCount, "PLY frame export baked a reduced preview");

    const auto fduPath = directory.filePath("paged.fdu4d");
    const auto snapshot = directory.filePath("fdu-snapshot.ply");
    const auto bytes = fdu_fixture::pagedModel();
    QFile fduFile(fduPath);
    require(fduFile.open(QIODevice::WriteOnly) &&
                fduFile.write(bytes.data(), qsizetype(bytes.size())) == qsizetype(bytes.size()),
            "Could not write paged FDU export fixture");
    fduFile.close();
    fixture.model->setGpuPreviewBytes(8 * orbelio::ModelLimits::mebibyte);
    fixture.reader.streams = true;
    fixture.loadReady(fduPath);
    const auto fdu = fixture.viewport.content().fdu4d;
    require(fdu && fdu->pageSource && fdu->count() < fdu->sourceCount(),
            "FDU fixture did not use partial residency");
    require(exportFile(snapshot) == QStringLiteral("模型已导出"), "Could not export all FDU pages");
    reopened.loadReady(snapshot);
    const auto baked = reopened.viewport.content().scene;
    require(baked->count() == fdu->sourceCount() &&
                std::abs(baked->positions[orbelio::FduPageSource::pageGaussians * 3] - 1.5f) < 1e-6,
            "Export omitted a nonresident page or failed to condition its time");

    auto shScene = std::make_shared<orbelio::StaticScene>();
    shScene->shDegree = 1;
    shScene->antialiased = true;
    shScene->positions = {0, 0, 0};
    shScene->opacityLogits = {1};
    shScene->logScales = {-2, -3, -4};
    shScene->rotations = {1, 0, 0, 0};
    shScene->sh0 = {.25f, 1, -.25f};
    shScene->shRest = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const auto harmonics = directory.filePath("harmonics.ply");
    orbelio::FrameState harmonicFrame;
    harmonicFrame.scene = shScene;
    require(orbelio::exportGaussianPly(harmonics, {}, {}, harmonicFrame, {}, {}).isEmpty(),
            "Could not export spherical harmonics");
    reopened.loadReady(harmonics);
    const auto harmonicResult = reopened.viewport.content().scene;
    require(harmonicResult->shDegree == 1 && harmonicResult->antialiased &&
                harmonicResult->sh0 == shScene->sh0 && harmonicResult->shRest == shScene->shRest,
            "Export changed SH channel order or antialiasing metadata");
    reopened.model->installGaussianEditor(reopened.worker, reopened.completions);
    auto* editor = reopened.model->gaussianEditor();
    orbelio::FrameStats seen;
    seen.sceneVersion = reopened.viewport.sceneVersion();
    seen.viewportWidth = seen.viewportHeight = 100;
    editor->observeFrame(seen);
    editor->select({0, 0}, {1, 1}, 0, 0);
    reopened.worker.runOne();
    reopened.completions.runOne();
    require(editor->count() == 1 && editor->setBaseColor(.25, .5, .75) &&
                editor->setShCoefficient(1, 18, 21, 24) && !editor->setShCoefficient(4, 0, 0, 0),
            "SH editor did not respect the decoded degree and base color");
    require(reopened.model->saveGaussianEditDocument(), "Could not save the SH edits");
    reopened.loadReady(harmonics);
    const auto editedHarmonics = directory.filePath("harmonics-edited.ply");
    require(orbelio::exportGaussianPly(editedHarmonics, {}, {}, reopened.viewport.frame(0, 100, 100), {}, {})
                .isEmpty(),
            "Could not export the reloaded SH edits");
    reopened.loadReady(editedHarmonics);
    const auto edited = reopened.viewport.content().scene;
    require(edited->sh0[0] == -.25f / orbelio::gaussianShDc && edited->sh0[1] == 0 &&
                edited->sh0[2] == .25f / orbelio::gaussianShDc &&
                edited->shRest == std::vector<float>{18, 21, 24, 4, 5, 6, 7, 8, 9},
            "Saved SH overrides omitted or changed unedited coefficients on export");
    auto outOfRange = std::make_shared<orbelio::GaussianTransforms>();
    outOfRange->emplace(0, orbelio::GaussianTransform{.offset = {2e10f, 0, 0}});
    harmonicFrame.transforms = outOfRange;
    const auto previous = QFileInfo(harmonics).size();
    require(!orbelio::exportGaussianPly(harmonics, {}, {}, harmonicFrame, {}, {}).isEmpty() &&
                QFileInfo(harmonics).size() == previous,
            "Invalid edited coordinates replaced an existing export");
}

void gaussianEditsSaveAndReopenWithTheirSourceFrames() {
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create isolated edit directory");
    const auto first = directory.filePath("first.ply");
    const auto second = directory.filePath("second.ply");
    const auto manifest = directory.filePath("sequence.gsseq");
    require(QFile::copy(guitarPath, first) && QFile::copy(guitarPath, second), "Could not copy PLY fixtures");
    QFile sequence(manifest);
    const QByteArray contents =
        R"({"schema":"orbelio.ply-sequence","version":1,"endTimeSeconds":2,)"
        R"("frames":[{"timestampSeconds":0,"path":"first.ply"},{"timestampSeconds":1,"path":"second.ply"}]})";
    require(sequence.open(QIODevice::WriteOnly) && sequence.write(contents) == contents.size(),
            "Could not write PLY sequence fixture");
    sequence.close();
    const auto move = std::make_shared<orbelio::GaussianTransforms>();
    move->emplace(14,
                  orbelio::GaussianTransform{.offset = {.25f, -.5f, .75f},
                                             .logScale = .5f,
                                             .opacity = .25f,
                                             .visibility = orbelio::GaussianVisibility::Deleted});
    const auto originalSize = QFileInfo(first).size();
    {
        Fixture editor;
        editor.loadReady(first);
        editor.viewport.setTransforms(std::nullopt, move);
        require(editor.model->gaussianEditsDirty() && editor.model->saveGaussianEditDocument() &&
                    !editor.model->gaussianEditsDirty(),
                "Static edits did not save");
        editor.loadReady(manifest);
        editor.viewport.setEdits(
            1., {move, std::make_shared<orbelio::GaussianCrop>(orbelio::GaussianCrop{14, 55})});
        require(editor.model->saveGaussianEditDocument(), "PLY frame edit did not save");
    }
    {
        Fixture reopened;
        reopened.loadReady(first);
        require(reopened.viewport.frame(0, 100, 100).transforms &&
                    *reopened.viewport.frame(0, 100, 100).transforms == *move &&
                    !reopened.model->gaussianEditsDirty() && QFileInfo(first).size() == originalSize,
                "Opening a fresh Viewer did not restore the static edit or changed the source");
        reopened.viewport.setTransforms(std::nullopt, {});
        require(reopened.model->saveGaussianEditDocument(), "Removing the last edit could not be saved");
        reopened.loadReady(manifest);
        require(!reopened.viewport.frame(0, 100, 100).transforms && reopened.viewport.transforms(1.) &&
                    *reopened.viewport.transforms(1.) == *move,
                "The saved PLY edit applied to the wrong frame");
        require(!reopened.viewport.frame(0, 100, 100).crop && reopened.viewport.edits(1.).crop &&
                    *reopened.viewport.edits(1.).crop == orbelio::GaussianCrop{14, 55},
                "The saved crop did not preserve PLY frame identity");
    }
    QFile replaced(second);
    require(replaced.open(QIODevice::Append) && replaced.write("\n") == 1, "Could not replace edited source");
    replaced.close();
    Fixture reopened;
    reopened.loadReady(manifest);
    require(!reopened.viewport.transforms(1.) && !reopened.model->gaussianEditStatus().isEmpty(),
            "Edits were applied to a changed PLY source");
    reopened.loadReady(first);
    require(!reopened.viewport.content().edits && !reopened.model->gaussianEditsDirty(),
            "A removed edit reappeared after reopening");
    const QFileInfo source(first);
    QFile oldEdits(first + ".orbelio-edits");
    require(oldEdits.open(QIODevice::WriteOnly), "Could not write old edits fixture");
    QDataStream stream(&oldEdits);
    stream.setVersion(QDataStream::Qt_6_0);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
    stream << quint32(0x4f524245) << quint32(1) << source.size() << source.lastModified().toMSecsSinceEpoch()
           << quint32(1) << quint32(0xffffffff) << source.size() << source.lastModified().toMSecsSinceEpoch()
           << quint32(1) << quint32(14) << .25f << -.5f << .75f;
    require(stream.status() == QDataStream::Ok, "Could not encode old translation");
    oldEdits.close();
    reopened.loadReady(first);
    require(reopened.viewport.transforms(std::nullopt) &&
                reopened.viewport.transforms(std::nullopt)->at(14) ==
                    orbelio::GaussianTransform{.offset = {.25f, -.5f, .75f}},
            "Version one translation did not survive the file format update");
}

void trackedSequencesRejectFramesWithDifferentCounts() {
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create tracked sequence fixture directory");
    const auto manifest = directory.filePath("scene.gsseq");
    require(QFile::copy(guitarPath, directory.filePath("first.ply")) &&
                QFile::copy(bikerPath, directory.filePath("second.ply")),
            "Could not stage tracked sequence fixtures");
    const auto writeManifest = [&](std::size_t count) {
        QFile file(manifest);
        const QByteArray contents =
            R"({"schema":"orbelio.ply-sequence","version":1,"endTimeSeconds":2,"trackedGaussians":)" +
            QByteArray::number(qulonglong(count)) +
            R"(,"frames":[{"timestampSeconds":0,"path":"first.ply"},{"timestampSeconds":1,"path":"second.ply"}]})";
        require(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size(),
                "Could not write the tracked sequence manifest");
    };
    Fixture fixture;
    writeManifest(bikerCount);
    fixture.model->loadModel(manifest);
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && !fixture.model->hasScene(),
            "A first frame with the wrong count was accepted");
    writeManifest(guitarCount);
    fixture.loadReady(manifest);
    auto& player = fixture.model->sequencePlayer();
    player.seek(1);
    fixture.completeRead();
    require(player.error().contains("declared source Gaussian count") &&
                fixture.viewport.gaussianCount() == guitarCount && player.frameTime() == 0 &&
                fixture.viewport.content().sequenceIsTracked,
            "A mismatched tracked frame replaced the valid frame or lost the sequence identity");
}

void latestRequestWinsWithBoundedQueues() {
    Fixture fixture;
    fixture.model->loadModel(guitarPath);
    for (int request = 0; request < rapidRequests; ++request) {
        fixture.model->loadModel(request % 2 ? bikerPath : guitarPath);
    }
    require(fixture.worker.tasks.size() == 1, "Rapid requests flooded the worker queue");
    fixture.completeRead();
    require(!fixture.viewport.hasScene() && fixture.model->isLoading(), "Obsolete result was published");
    fixture.completeRead();
    require(fixture.model->isLoading(), "Ready was published before a GPU completion");
    orbelio::FrameReport stale{};
    stale.frame.gaussianCount = guitarCount;
    fixture.model->acceptFrame(stale, {});
    require(fixture.model->isLoading(), "An obsolete frame completed the latest load");
    fixture.completeFrame();
    require(fixture.model->loadState() == "Ready" && fixture.model->modelPath() == bikerPath &&
                fixture.model->gaussianCount() == bikerCount,
            "Latest model was not displayed");
    require(fixture.reader.paths == QStringList{bikerPath}, "Superseded paths reached the reader");
    require(fixture.worker.maximumPending == 1 && fixture.completions.maximumPending == 1,
            "Request or result queue was not bounded");
}

void failurePreservesSceneAndRetryResetsCamera() {
    Fixture fixture;
    fixture.loadReady(guitarPath);
    fixture.viewport.orbitCamera(30, 10);
    const auto original = fixture.viewport.frame(0, 1, 1);
    fixture.model->loadModel(guitarPath + ".missing");
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && fixture.model->hasScene() &&
                fixture.viewport.frame(0, 1, 1).scene == original.scene,
            "Failed read discarded the current scene");
    fixture.loadReady(bikerPath);
    require(fixture.model->gaussianCount() == bikerCount &&
                fixture.viewport.frame(0, 1, 1).camera.yawDegrees == 0,
            "Retry failed or scene switching kept the previous camera");
}

void openingViewsPersistAndStayWithTheirModels() {
    orbelio::CameraIntrinsics lens{800, 820, 400, 300, 800, 600};
    orbelio::CameraView expected;
    {
        Fixture fixture;
        fixture.loadReady(guitarPath);
        auto camera = fixture.viewport.camera();
        camera.orbit(31, -9);
        camera.intrinsics = lens;
        fixture.viewport.setCamera(camera);
        require(fixture.model->saveOpeningCamera(), "Could not store calibrated opening camera");
        expected = orbelio::cameraView(camera, 1500, 700);
        fixture.loadReady(bikerPath);
        require(!fixture.model->hasSavedOpeningCamera(), "Opening view was shared between models");
        fixture.viewport.orbitCamera(-44, 5);
        require(fixture.model->saveOpeningCamera(), "Could not store independent opening camera");
    }
    Fixture restarted;
    restarted.model->loadModel(guitarPath);
    restarted.completeRead();
    const auto actual = orbelio::cameraView(restarted.viewport.camera(), 1500, 700);
    require(actual.worldToCamera == expected.worldToCamera && actual.intrinsics == expected.intrinsics,
            "Saved opening camera was not restored before the first renderer frame");
    restarted.completeFrame();
    require(restarted.model->clearOpeningCamera(), "Could not clear saved opening camera");
    restarted.loadReady(guitarPath);
    require(!restarted.model->hasSavedOpeningCamera() && restarted.viewport.camera().yawDegrees == 0,
            "Clearing the saved camera did not restore automatic framing");
    restarted.loadReady(bikerPath);
    require(restarted.model->hasSavedOpeningCamera() && restarted.viewport.camera().yawDegrees == -44 &&
                restarted.model->clearOpeningCamera(),
            "Clearing one model changed the independent view of another model");
}

void fduUsesItsOpeningTimeAndFallsBackFromBadCameraData() {
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create FDU camera fixture directory");
    const auto path = directory.filePath("motion.fdu4d");
    QFile model(path);
    const auto fdu = fdu_fixture::model();
    require(model.open(QIODevice::WriteOnly) &&
                model.write(fdu.data(), qsizetype(fdu.size())) == qsizetype(fdu.size()),
            "Could not write FDU camera fixture");
    model.close();
    Fixture fixture;
    fixture.loadReady(path);
    require(fixture.viewport.camera().target == std::array{.875f, 0.f, 0.f},
            "Opening framing ignored the FDU Gaussian position at start time");
    QFile sidecar(path + ".camera.json");
    constexpr auto authored =
        R"({"schema":"orbelio.camera","version":1,"coordinates":"right/down/forward camera axes; world up is -Y","mode":"orbit","target":[1,2,3],"distance":2,"yawDegrees":22,"pitchDegrees":0,"rollDegrees":0,"verticalFieldOfViewDegrees":50,"sceneRadius":1,"projection":{"model":"pinhole","nearClip":0.01,"orthographicSpan":2}})";
    require(sidecar.open(QIODevice::WriteOnly) && sidecar.write(authored) > 0,
            "Could not write authored camera");
    sidecar.close();
    fixture.loadReady(path);
    require(fixture.viewport.camera().yawDegrees == 22, "Authored camera did not override automatic framing");
    fixture.viewport.orbitCamera(13, 0);
    require(fixture.model->saveOpeningCamera(), "Could not save FDU camera override");
    fixture.loadReady(path);
    require(fixture.viewport.camera().yawDegrees == 35 && fixture.model->clearOpeningCamera(),
            "User camera did not take priority over the authored camera");
    fixture.loadReady(path);
    require(fixture.viewport.camera().yawDegrees == 22, "Clearing did not restore the authored camera");
    require(sidecar.open(QIODevice::WriteOnly | QIODevice::Truncate) && sidecar.write("broken") == 6,
            "Could not corrupt authored camera fixture");
    sidecar.close();
    fixture.loadReady(path);
    require(fixture.viewport.camera().target == std::array{.875f, 0.f, 0.f},
            "Malformed camera did not fall back to FDU opening-time framing");
    const auto edit = std::make_shared<orbelio::GaussianTransforms>();
    edit->emplace(0, orbelio::GaussianTransform{.offset = {.125f, 0.f, 0.f}});
    fixture.viewport.setTransforms(std::nullopt, edit);
    require(fixture.model->saveGaussianEditDocument(), "Could not save FDU source edit");
    Fixture reopened;
    reopened.loadReady(path);
    const auto initial = reopened.viewport.frame(0, 100, 100);
    reopened.viewport.setFduTime(initial.fdu4d->endTime);
    const auto later = reopened.viewport.frame(0, 100, 100);
    require(initial.transforms && *initial.transforms == *edit &&
                initial.timestampSeconds != later.timestampSeconds && initial.transforms == later.transforms,
            "Fresh Viewer lost the saved FDU source edit after Seek");
}

void unloadInvalidatesReadAndQueuedResult() {
    for (const bool resultAlreadyQueued : {false, true}) {
        Fixture fixture;
        fixture.model->loadModel(guitarPath);
        if (resultAlreadyQueued) {
            fixture.worker.runOne();
        }
        fixture.model->unloadModel();
        if (!resultAlreadyQueued) {
            fixture.worker.runOne();
        }
        fixture.completions.runOne();
        require(!fixture.model->hasScene() && fixture.model->loadState() == "Empty" &&
                    fixture.model->modelPath().isEmpty() && fixture.model->performance().isEmpty(),
                "An obsolete completion repopulated an unloaded model");
        require(fixture.model->ioStatus() == "No model loaded", "Unloaded IO status remained busy");
        require(fixture.pool.stats().activeBytes == 0, "Unload retained a read lease");
        require(fixture.reader.paths.size() == (resultAlreadyQueued ? 1 : 0),
                "Unloading before IO started still read the file");
        fixture.loadReady(bikerPath);
    }
}

void invalidDropSupersedesLoadingAndUnicodePathsWork() {
    Fixture fixture;
    fixture.model->loadModel(guitarPath);
    fixture.model->openFiles({QUrl("https://example.com/model.ply")});
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && !fixture.model->hasScene(),
            "Remote URL or obsolete read was accepted");
    fixture.model->openFiles({QUrl::fromLocalFile(guitarPath), QUrl::fromLocalFile(bikerPath)});
    require(fixture.worker.tasks.empty() && fixture.model->loadState() == "Error",
            "Multi-file drop was queued");
    QTemporaryDir directory;
    require(directory.isValid(), "Could not create temporary Unicode fixture directory");
    const auto path = directory.filePath(QString::fromUtf8("模型 空格.compressed.ply"));
    require(QFile::copy(guitarPath, path), "Could not create Unicode fixture");
    fixture.model->openFiles({QUrl::fromLocalFile(path)});
    fixture.completeRead();
    fixture.completeFrame();
    require(fixture.model->loadState() == "Ready" && fixture.model->modelPath() == path &&
                fixture.model->modelName() == QString::fromUtf8("模型 空格.compressed.ply"),
            "File URL decoding corrupted Unicode or spaces");
}

void admissionAndBudgetsFailWithoutPoisoningTheSession() {
    Fixture fixture;
    fixture.worker.acceptsTasks = false;
    fixture.model->loadModel(guitarPath);
    require(fixture.model->loadState() == "Error" && fixture.worker.tasks.empty(),
            "Backpressure was ignored");
    fixture.worker.acceptsTasks = true;
    fixture.loadReady(guitarPath);
    QTemporaryFile oversized;
    require(oversized.open() && oversized.resize(orbelio::SceneLoader::modelByteBudget + 1),
            "Could not create oversized fixture");
    fixture.model->loadModel(oversized.fileName());
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && fixture.model->gaussianCount() == guitarCount,
            "Input budget failure discarded the current model");
    QFile file(guitarPath);
    require(file.open(QIODevice::ReadOnly), "Could not read fixture");
    const auto bytes = file.readAll();
    bool rejected = false;
    try {
        orbelio::decodeCompressedPly(std::as_bytes(std::span(bytes.constData(), std::size_t(bytes.size()))),
                                     1);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "Decoded-memory budget was ignored");
    fixture.loadReady(bikerPath);
}

void unsupportedCheckpointKeepsLastScene() {
    Fixture fixture;
    QTemporaryDir directory;
    const auto checkpoint = directory.filePath("unsupported.PTH");
    QFile source(checkpoint);
    require(source.open(QIODevice::WriteOnly) && source.write("legacy checkpoint") > 0,
            "Cannot create checkpoint fixture");
    source.close();
    fixture.loadReady(guitarPath);
    fixture.model->loadModel(bikerPath);
    fixture.model->loadModel(checkpoint);
    fixture.completeRead();
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && fixture.model->ioStatus().contains("convert_fdu4d.py") &&
                fixture.model->ioStatus().contains(".fdu4d"),
            "Viewer did not explain how to open the checkpoint");
    require(fixture.worker.tasks.empty() && fixture.reader.paths == QStringList{guitarPath, checkpoint} &&
                fixture.model->loadState() == "Error" && fixture.model->modelPath() == guitarPath,
            "An obsolete read or unsupported checkpoint replaced the displayed scene");
    fixture.loadReady(bikerPath);
}

void nativeDynamicArchiveIsIdentifiedAndSeekable() {
    QTemporaryDir directory;
    for (const bool compressed : {false, true}) {
        const auto path = directory.filePath(compressed ? "动态模型.NPZ" : "model.bin");
        dynamicFixture::write(path, compressed, false);
        Fixture fixture;
        fixture.reader.streams = true;
        fixture.loadReady(path);
        auto& player = fixture.model->sequencePlayer();
        require(player.frameCount() == 3 && fixture.viewport.content().sequenceIsTracked &&
                    fixture.model->inspector()["hasStableIds"].toBool() &&
                    fixture.model->inspector()["format"] == "Dynamic 3D Gaussians" &&
                    fixture.viewport.camera().yawDegrees == 180,
                "Native archive was not identified as tracked or lost its opening camera");
        require(fixture.viewport.content().scene->rotations.front() == 1.f,
                "Native rotations were not normalized");
        require(fixture.viewport.frame(0, 640, 360).renderSettings == fixture.viewport.renderSettings(),
                "The viewport snapshot replaced the requested settings with a backend choice");
        while (!fixture.worker.tasks.empty()) {
            fixture.completeRead();
        }
        player.seek(.1);
        fixture.completeRead();
        fixture.completeFrame();
        require(player.frameIndex() == 2 && fixture.viewport.content().scene->positions[0] == -3.f &&
                    fixture.viewport.content().scene->sh0[0] < -2,
                "Native seek did not read the correct positions and signed RGB");
        player.seek(0);
        fixture.completeFrame();
        require(player.frameIndex() == 0 && fixture.viewport.content().scene->positions[0] == -1.f,
                "Native sequence could not seek in reverse");
        const auto bad = directory.filePath("invalid.npz");
        dynamicFixture::write(bad, compressed, true);
        fixture.model->loadModel(bad);
        fixture.completeRead();
        require(fixture.model->loadState() == "Error" &&
                    fixture.model->ioStatus().contains("shapes disagree") &&
                    fixture.model->modelPath() == path,
                "Malformed archive replaced the last good scene");
    }
}

void standaloneOpenRejectsExternalFrameReferences() {
    QTemporaryDir directory;
    const auto mislabeled = directory.filePath("sequence.ply");
    QFile file(mislabeled);
    require(file.open(QIODevice::WriteOnly) &&
                file.write(R"({"schema":"orbelio.ply-sequence","version":1,"endTimeSeconds":1,
                               "frames":[{"path":"outside.ply","timestampSeconds":0}]})") > 0,
            "Cannot create renamed manifest fixture");
    file.close();
    Fixture fixture;
    fixture.loadReady(guitarPath);
    fixture.model->loadModel(mislabeled, false);
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && fixture.model->modelPath() == guitarPath &&
                fixture.model->ioStatus().contains("external sequence frames") &&
                fixture.reader.paths == QStringList{guitarPath, mislabeled},
            "Standalone open followed paths from a renamed sequence manifest");
}

void nativePrefetchReplacesOldFramesWithinBudget() {
    QTemporaryDir directory;
    const auto path = directory.filePath("tracked.npz");
    dynamicFixture::write(path, false, false);
    orbelio::ModelLimits limits{};
    limits.sequenceCacheBytes = 2 * 14 * sizeof(float);
    Fixture fixture(limits);
    fixture.reader.streams = true;
    fixture.loadReady(path);
    auto& player = fixture.model->sequencePlayer();
    player.setPlaying(true);
    fixture.completeRead();
    require(player.statistics()["prefetchedFrames"].toInt() == 1 &&
                player.statistics()["cacheBytes"].toULongLong() == limits.sequenceCacheBytes,
            "Native frame prefetch failed to reuse a full sequence cache");
    player.seek(.05);
    fixture.completeFrame();
    require(fixture.worker.tasks.empty() && player.frameIndex() == 1 && player.cacheHits() == 1,
            "The current timeline did not consume the prefetched frame");
}

void failedUploadRestoresThePreviousSceneAndCamera() {
    Fixture fixture;
    fixture.loadReady(guitarPath);
    fixture.viewport.orbitCamera(23.f, 7.f);
    fixture.viewport.panCamera(.1f, .2f);
    const auto before = fixture.viewport.frame(0, 1, 1);
    fixture.model->loadModel(bikerPath);
    fixture.completeRead();
    orbelio::FrameReport failure{};
    failure.frame.sceneVersion = fixture.viewport.sceneVersion();
    require(fixture.model->gaussianCount() == bikerCount, "New scene was not prepared");
    fixture.model->acceptFrame(failure, "Injected GPU allocation budget failure");
    const auto restored = fixture.viewport.frame(0, 1, 1);
    require(fixture.model->loadState() == "Error" && fixture.model->gaussianCount() == guitarCount &&
                restored.scene == before.scene && restored.camera.target == before.camera.target &&
                restored.camera.yawDegrees == before.camera.yawDegrees &&
                restored.camera.pitchDegrees == before.camera.pitchDegrees,
            "Failed GPU upload discarded the previous scene/camera");
    fixture.loadReady(bikerPath);
    fixture.model->acceptFrame(failure, "Obsolete GPU error");
    require(fixture.model->loadState() == "Ready" && fixture.model->gaussianCount() == bikerCount,
            "Obsolete render failure poisoned a new scene");
}

void closingDropsLateCompletions() {
    Fixture fixture;
    fixture.model->loadModel(guitarPath);
    fixture.model.reset();
    fixture.worker.runOne();
    fixture.completions.runOne();
    require(!fixture.viewport.hasScene() && fixture.pool.stats().activeBytes == 0,
            "Late completion accessed a destroyed model or retained a read lease");
}

void inspectorTracksCommittedAssetsAndRangeSettings() {
    Fixture fixture;
    require(fixture.model->inspector().isEmpty(), "Empty viewer fabricated model metadata");
    fixture.loadReady(guitarPath);
    const auto first = fixture.model->inspector();
    require(first["gaussians"].toULongLong() == guitarCount && first.contains("boundsMinimum") &&
                first.contains("boundsMaximum") && !first["hasStableIds"].toBool(),
            "Inspector omitted measured bounds or advertised invented IDs");
    fixture.model->setAttributeView(int(orbelio::AttributeView::Scale));
    require(!fixture.model->setAttributeRange(0, 1) && !fixture.model->setAttributeRange(2, 1) &&
                fixture.model->setAttributeRange(.01, .1),
            "Invalid scale range was accepted or valid range rejected");
    require(!fixture.model->setAttributeRange(10, 10.000001) &&
                std::abs(fixture.model->attributeMinimum() - .01) < 1e-6 &&
                std::abs(fixture.model->attributeMaximum() - .1) < 1e-6,
            "Collapsed GPU log-scale range was accepted or changed the previous range");
    const auto camera = fixture.viewport.camera();
    fixture.model->setAttributeView(int(orbelio::AttributeView::Normal));
    fixture.model->setAttributeView(int(orbelio::AttributeView::Scale));
    require(std::abs(fixture.model->attributeMinimum() - .01) < 1e-6 &&
                fixture.viewport.camera().yawDegrees == camera.yawDegrees,
            "Mode switch lost its range or changed the camera");
    fixture.model->loadModel(bikerPath);
    fixture.completeRead();
    require(fixture.model->inspector() == first, "Candidate metadata replaced the last confirmed asset");
    fixture.completeFrame();
    require(fixture.model->inspector()["gaussians"].toULongLong() == bikerCount &&
                fixture.model->inspector()["path"].toString() == bikerPath,
            "New model metadata did not commit atomically");
    fixture.model->unloadModel();
    require(fixture.model->inspector().isEmpty(), "Unloaded Inspector retained the old model");
}

void deviceLossStopsPlaybackAndRejectsFurtherLoads() {
    Fixture fixture;
    fixture.loadReady(guitarPath);
    orbelio::FrameReport failure{};
    failure.frame.sceneVersion = fixture.viewport.sceneVersion();
    failure.frame.failure = orbelio::RenderFailure::DeviceLost;
    fixture.model->acceptFrame(failure, "vkQueueSubmit failed: -4");
    require(fixture.model->loadState() == "Error" && !fixture.model->hasScene() &&
                fixture.model->ioStatus().contains("device lost") &&
                fixture.model->ioStatus().contains("Restart"),
            "Device loss was treated as a recoverable model-capacity error");
    fixture.model->loadModel(bikerPath);
    fixture.model->openFiles({});
    require(fixture.worker.tasks.empty() && fixture.model->loadState() == "Error" &&
                fixture.model->ioStatus().contains("device lost"),
            "A lost device retried rendering or overwrote the device-lost status");
}

void editEqualityAndResetSemantics() {
    orbelio::GaussianTransform first{};
    first.offset = {1.f, 2.f, 3.f};
    first.harmonics = std::make_shared<const orbelio::GaussianShOverrides>(
        orbelio::GaussianShOverrides{{0, {0.5f, 0.25f, 0.75f}}});
    orbelio::GaussianTransform second{};
    second.offset = {1.f, 2.f, 3.f};
    second.harmonics = std::make_shared<const orbelio::GaussianShOverrides>(
        orbelio::GaussianShOverrides{{0, {0.5f, 0.25f, 0.75f}}});
    require(first == second, "GaussianTransform equality should compare SH overrides by value");

    orbelio::GaussianEditLayer layerA{};
    layerA.transforms =
        std::make_shared<orbelio::GaussianTransforms>(orbelio::GaussianTransforms{{0, first}});
    layerA.crop = std::make_shared<orbelio::GaussianCrop>(orbelio::GaussianCrop{0, 2});
    orbelio::GaussianEditLayer layerB{};
    layerB.transforms =
        std::make_shared<orbelio::GaussianTransforms>(orbelio::GaussianTransforms{{0, second}});
    layerB.crop = std::make_shared<orbelio::GaussianCrop>(orbelio::GaussianCrop{0, 2});
    require(layerA == layerB, "GaussianEditLayer equality should compare contents by value");

    orbelio::GaussianTransform invalidHarmonic{};
    invalidHarmonic.harmonics = std::make_shared<const orbelio::GaussianShOverrides>(
        orbelio::GaussianShOverrides{{orbelio::gaussianShCoefficientCount, {0.f, 0.f, 0.f}}});
    require(!invalidHarmonic.valid(), "Out-of-range SH override index must fail validation");
    orbelio::GaussianTransform outOfRangeOpacity{};
    outOfRangeOpacity.opacity = -0.5f;
    require(outOfRangeOpacity.opacityLogit(0.f) == -100.f,
            "Negative opacity should clamp to -100 logit instead of NaN");
}

void selectionSuppressInvertAndDismissError() {
    Fixture fixture;
    fixture.model->installGaussianEditor(fixture.worker, fixture.completions);
    auto* editor = fixture.model->gaussianEditor();
    fixture.loadReady(guitarPath);
    orbelio::FrameStats stats{};
    stats.sceneVersion = fixture.viewport.sceneVersion();
    stats.viewportWidth = 100;
    stats.viewportHeight = 100;
    editor->observeFrame(stats);
    const auto total = fixture.model->gaussianCount();
    require(total > 2 && fixture.model->canSaveGaussianEdits(), "Local file model should allow saving edits");

    // Invert empty selection selects all visible Gaussians.
    require(editor->invertSelection() && std::size_t(editor->count()) == total,
            "Invert on empty selection did not select all visible Gaussians");

    // Hiding/deleting selection prevents cropToSelection() from blanking the viewport.
    require(editor->hideSelection() && !editor->cropToSelection(),
            "Hidden selection should not allow cropping to hidden points");
    require(editor->deleteSelection() && !editor->cropToSelection(),
            "Deleted selection should not allow cropping to deleted points");
    editor->clear();
    require(editor->canRestoreVisibility() && editor->restoreVisibility(),
            "Could not restore hidden visibility");

    // Failed second load leaves previous scene intact, and dismissError() restores Ready.
    fixture.model->loadModel(QStringLiteral("missing-file.ply"));
    fixture.completeRead();
    require(fixture.model->loadState() == "Error" && fixture.model->hasScene() &&
                fixture.model->canSaveGaussianEdits(),
            "Failed second load blocked saving edits on preserved scene");
    fixture.model->dismissError();
    require(fixture.model->loadState() == "Ready" && fixture.model->hasScene(),
            "dismissError did not restore Ready state on preserved scene");
}

void recentFilesCancelLoadAndDragPreviewConstraints() {
    {
        Fixture fixture;
        fixture.model->clearRecentFiles();
        fixture.loadReady(guitarPath);
        require(fixture.model->recentFiles().size() == 1 &&
                    fixture.model->recentFiles().first().toMap()["name"].toString() ==
                        QFileInfo(guitarPath).fileName(),
                "Successful local load did not record a recent file");
        // Bundled :/ resource paths must not enter recent files.
        fixture.loadReady(bikerPath);
        require(fixture.model->recentFiles().size() == 2 &&
                    fixture.model->recentFiles().first().toMap()["name"].toString() ==
                        QFileInfo(bikerPath).fileName(),
                "Second load did not prepend to recent files");
        // Cancel an in-flight load while preserving active scene.
        fixture.model->loadModel(guitarPath);
        require(fixture.model->isLoading() &&
                    fixture.model->loadingFileName() == QFileInfo(guitarPath).fileName(),
                "Loading state did not publish loadingFileName");
        require(fixture.model->cancelCurrentLoad() && !fixture.model->isLoading() &&
                    fixture.model->loadState() == "Ready" && fixture.model->hasScene(),
                "cancelCurrentLoad did not cancel pending load and keep active scene");
        fixture.completeRead();
        require(fixture.model->hasScene() && fixture.model->loadingFileName().isEmpty(),
                "Cancelled late completion corrupted active scene");
    }
    {
        // Recent files persist across AppModel instances and can be removed/cleared.
        Fixture reloaded;
        require(reloaded.model->recentFiles().size() == 2,
                "Recent files did not persist across AppModel instances");
        reloaded.model->removeRecentFile(bikerPath);
        require(reloaded.model->recentFiles().size() == 1, "removeRecentFile failed");
        reloaded.model->clearRecentFiles();
        require(reloaded.model->recentFiles().isEmpty(), "clearRecentFiles failed");

        // Drag preview uses zero-copy FrameState::dragPreview and supports axis lock + snapping.
        reloaded.model->installGaussianEditor(reloaded.worker, reloaded.completions);
        auto* editor = reloaded.model->gaussianEditor();
        reloaded.loadReady(guitarPath);
        orbelio::FrameStats stats{};
        stats.sceneVersion = reloaded.viewport.sceneVersion();
        stats.viewportWidth = 400;
        stats.viewportHeight = 400;
        editor->observeFrame(stats);
        require(editor->invertSelection() && editor->count() > 0, "Could not select for drag test");
        const auto pivot = editor->pivot();
        require(editor->beginDrag(0, pivot) && editor->dragging(), "beginDrag failed");
        editor->toggleDragAxis(0);
        require(editor->dragAxis() == 0, "toggleDragAxis(0) did not lock X axis");
        editor->setDragSnap(true);
        editor->updateDrag(QPointF(pivot.x() + 0.15, pivot.y() + 0.1));
        const auto previewFrame = reloaded.viewport.frame(0, 400, 400);
        require(previewFrame.dragPreview.has_value() &&
                    std::abs(previewFrame.dragPreview->delta.offset[1]) < 1e-6f &&
                    std::abs(previewFrame.dragPreview->delta.offset[2]) < 1e-6f &&
                    !editor->dragReadout().isEmpty() && !editor->canUndo(),
                "Axis-locked drag preview did not constrain delta or polluted undo stack");
        editor->finishDrag(QPointF(pivot.x() + 0.15, pivot.y() + 0.1));
        require(!editor->dragging() && !reloaded.viewport.frame(0, 400, 400).dragPreview.has_value() &&
                    editor->canUndo(),
                "finishDrag did not clear dragPreview and commit edit");

        // Lasso polygon selection, selectAll, and 3D selection bounding-box edges.
        editor->clear();
        require(editor->selectAll() && editor->count() > 0 && !editor->selectionBoxEdges().isEmpty(),
                "selectAll or 3D selectionBoxEdges failed");
        const auto allCount = editor->count();
        const QVariantList fullLasso{
            QPointF(0.0, 0.0), QPointF(1.0, 0.0), QPointF(1.0, 1.0), QPointF(0.0, 1.0)};
        editor->selectLasso(fullLasso, 0);
        reloaded.completeRead();
        require(!editor->busy() && editor->count() > 0 && editor->count() <= allCount,
                "selectLasso did not select projected Gaussians inside polygon");
        const QVariantList tinyOffscreenLasso{QPointF(0.0, 0.0), QPointF(0.001, 0.0), QPointF(0.001, 0.001)};
        editor->selectLasso(tinyOffscreenLasso, 0);
        reloaded.completeRead();
        require(!editor->busy() && editor->count() < allCount,
                "selectLasso selected Gaussians outside tiny corner triangle");
    }
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir settings;
        require(settings.isValid(), "Could not create isolated camera settings directory");
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
        selectionTracksPlyFrameAndKeepsFduIdentity();
        fduInspectorMeasuresOnlyItsCurrentEditedTime();
        gaussianPlyExportBakesEditsAndStreamsFduPages();
        gaussianEditsSaveAndReopenWithTheirSourceFrames();
        trackedSequencesRejectFramesWithDifferentCounts();
        latestRequestWinsWithBoundedQueues();
        failurePreservesSceneAndRetryResetsCamera();
        openingViewsPersistAndStayWithTheirModels();
        fduUsesItsOpeningTimeAndFallsBackFromBadCameraData();
        unloadInvalidatesReadAndQueuedResult();
        invalidDropSupersedesLoadingAndUnicodePathsWork();
        admissionAndBudgetsFailWithoutPoisoningTheSession();
        unsupportedCheckpointKeepsLastScene();
        nativeDynamicArchiveIsIdentifiedAndSeekable();
        standaloneOpenRejectsExternalFrameReferences();
        nativePrefetchReplacesOldFramesWithinBudget();
        failedUploadRestoresThePreviousSceneAndCamera();
        closingDropsLateCompletions();
        inspectorTracksCommittedAssetsAndRangeSettings();
        deviceLossStopsPlaybackAndRejectsFurtherLoads();
        editEqualityAndResetSemantics();
        selectionSuppressInvertAndDismissError();
        recentFilesCancelLoadAndDragPreviewConstraints();
        std::cout << "Model loading, coalescing, stale frames, budgets, recovery and shutdown: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
