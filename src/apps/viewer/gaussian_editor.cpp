#include "gaussian_editor.hpp"
#include "gaussian_export.hpp"
#include <QPointer>
#include <QQuaternion>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace orbelio {
namespace {
constexpr std::size_t maximumSelection = gaussianEditPointLimit;
constexpr std::size_t maximumMarkers = 128;
constexpr std::size_t historyLimit = 20;
constexpr std::size_t historyPointLimit = 4 * maximumSelection;
constexpr int replaceSelection = 0;
constexpr int extendSelection = 1;
constexpr int reduceSelection = 2;
constexpr int moveHandle = 0;
constexpr int rotateHandle = 1;
constexpr int scaleHandle = 2;

bool finitePoint(QPointF point) { return std::isfinite(point.x()) && std::isfinite(point.y()); }

GaussianTransform aroundPoint(GaussianTransform delta, const std::array<float, 3>& center) {
    const auto moved = delta.vector(center);
    for (std::size_t axis = 0; axis < moved.size(); ++axis) {
        delta.offset[axis] = center[axis] - moved[axis];
    }
    return delta;
}

GaussianEditLayer layerFor(const GaussianEditor::Content& content) {
    if (!content.edits) {
        return {};
    }
    const auto layer = content.edits->find(content.fdu4d ? std::nullopt : content.sequenceTime);
    return layer == content.edits->end() ? GaussianEditLayer{} : layer->second;
}

bool sameBoundsContent(const GaussianEditor::Content& first, const GaussianEditor::Content& second) {
    return first.scene == second.scene && first.fdu4d == second.fdu4d &&
           first.sequenceTime == second.sequenceTime && layerFor(first) == layerFor(second);
}
}

GaussianEditor::GaussianEditor(ViewportState& viewport, IExecutor& worker, IExecutor& completions)
    : viewport_(viewport), worker_(worker), completions_(completions) {
    boundsTimer_.setSingleShot(true);
    boundsTimer_.setInterval(150);
    connect(&boundsTimer_, &QTimer::timeout, this, &GaussianEditor::startBoundsMeasurement);
}

GaussianEditor::~GaussianEditor() {
    cancelPending();
    if (boundsWork_) {
        boundsWork_->request_stop();
    }
    if (exportOperation_) {
        exportOperation_->request_stop();
    }
}

void GaussianEditor::exportPly(QString destination,
                               QStringList sourcePaths,
                               QString plyFrame,
                               SceneLoader::ExportReader read) {
    if (exporting() || dragging()) {
        return;
    }
    const auto state = frame();
    const auto stop = exportOperation_.emplace().get_token();
    const QPointer<GaussianEditor> receiver(this);
    auto* completions = &completions_;
    const bool accepted = worker_.tryPost(
        [receiver,
         completions,
         destination = std::move(destination),
         sourcePaths = std::move(sourcePaths),
         plyFrame = std::move(plyFrame),
         read = std::move(read),
         state,
         stop] {
            QString error;
            try {
                error = exportGaussianPly(destination, sourcePaths, plyFrame, state, read, stop);
            } catch (const std::exception& exception) {
                error = QString::fromUtf8(exception.what());
            }
            completions->tryPost([receiver, error = std::move(error)] {
                if (receiver) {
                    receiver->exportOperation_.reset();
                    receiver->exportStatus_ = error.isEmpty() ? QStringLiteral("模型已导出")
                                                              : QStringLiteral("模型导出失败：") + error;
                    Q_EMIT receiver->exportChanged();
                }
            });
        },
        sizeof(state));
    if (accepted) {
        exportStatus_ = QStringLiteral("正在导出 PLY…");
    } else {
        exportOperation_.reset();
        exportStatus_ = QStringLiteral("导出队列繁忙，请重试");
    }
    Q_EMIT exportChanged();
}

QVariantMap GaussianEditor::selectionBounds() const {
    if (!selectionBounds_ || dragging()) {
        return {};
    }
    const auto& [lo, hi] = *selectionBounds_;
    return {{"minimum", QVariantList{lo[0], lo[1], lo[2]}}, {"maximum", QVariantList{hi[0], hi[1], hi[2]}}};
}

bool GaussianEditor::needsBoundsMeasurement(const Content& content) {
    const auto layer = layerFor(content);
    return bool(content.fdu4d) || (content.scene && (layer.transforms || layer.crop));
}

const GaussianEditor::BoundsMeasurement* GaussianEditor::measuredBounds(const Content& content) const {
    return sceneBounds_ && sameBoundsContent(sceneBounds_->content, content) ? &*sceneBounds_ : nullptr;
}

void GaussianEditor::measureBounds(const Content& content) {
    if (!needsBoundsMeasurement(content)) {
        desiredBounds_.reset();
        sceneBounds_.reset();
        boundsTimer_.stop();
        if (boundsWork_) {
            boundsWork_->request_stop();
        }
        return;
    }
    desiredBounds_ = content;
    if (boundsWork_ && boundsInFlight_ && !sameBoundsContent(*boundsInFlight_, content)) {
        boundsWork_->request_stop();
    }
    if (!measuredBounds(content) && !boundsWork_ && !boundsTimer_.isActive()) {
        boundsTimer_.start();
    }
}

void GaussianEditor::startBoundsMeasurement() {
    if (!desiredBounds_ || boundsWork_ || measuredBounds(*desiredBounds_)) {
        return;
    }
    const auto content = *desiredBounds_;
    const auto layer = layerFor(content);
    FrameState state{};
    state.scene = content.scene;
    state.fdu4d = content.fdu4d;
    state.timestampSeconds = content.sequenceTime.value_or(0);
    state.transforms = layer.transforms;
    state.crop = layer.crop;
    const auto stop = boundsWork_.emplace().get_token();
    boundsInFlight_ = content;
    const QPointer<GaussianEditor> receiver(this);
    auto* completions = &completions_;
    const bool accepted = worker_.tryPost(
        [receiver, completions, content, state, stop] {
            const auto bounds = gaussianVisibleCenterBounds(state, stop);
            completions->tryPost([receiver, content, bounds, stop] {
                if (!receiver) {
                    return;
                }
                receiver->boundsWork_.reset();
                receiver->boundsInFlight_.reset();
                if (!stop.stop_requested() && receiver->desiredBounds_ &&
                    sameBoundsContent(content, *receiver->desiredBounds_)) {
                    receiver->sceneBounds_ = BoundsMeasurement{content, bounds};
                    Q_EMIT receiver->boundsChanged();
                }
                if (receiver->desiredBounds_ && !receiver->measuredBounds(*receiver->desiredBounds_)) {
                    receiver->boundsTimer_.start();
                }
            });
        },
        sizeof(state));
    if (!accepted) {
        boundsWork_.reset();
        boundsInFlight_.reset();
        boundsTimer_.start();
    }
}

FrameState GaussianEditor::frame() const { return viewport_.frame(0, width_, height_); }

void GaussianEditor::cancelPending() {
    if (pending_) {
        pending_->request_stop();
        pending_.reset();
    }
    ++request_;
}

void GaussianEditor::clear() {
    cancelDrag();
    cancelPending();
    selectionScope_.reset();
    selected_.clear();
    markers_.clear();
    centroid_.reset();
    selectionBounds_.reset();
    pivot_ = {-1, -1};
    error_.clear();
    Q_EMIT changed();
}

void GaussianEditor::reset() {
    measureBounds({});
    undo_.clear();
    redo_.clear();
    clear();
}

bool GaussianEditor::selectionIsCurrent() const {
    return viewport_.hasScene() && !selected_.empty() && !busy() &&
           viewport_.selectionScope() == selectionScope_;
}

bool GaussianEditor::translate(double x, double y, double z) {
    return transformSelection({.offset = {float(x), float(y), float(z)}}, false);
}

bool GaussianEditor::rotate(double x, double y, double z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    const auto angle = [](double value) { return float(std::remainder(value, 360.)); };
    const auto rotation = QQuaternion::fromAxisAndAngle(0, 0, 1, angle(z)) *
                          QQuaternion::fromAxisAndAngle(0, 1, 0, angle(y)) *
                          QQuaternion::fromAxisAndAngle(1, 0, 0, angle(x));
    return transformSelection({.rotation = {rotation.scalar(), rotation.x(), rotation.y(), rotation.z()}},
                              true);
}

bool GaussianEditor::scale(double factor) {
    return transformSelection({.logScale = float(std::log(factor))}, true);
}

bool GaussianEditor::setOpacity(double opacity) {
    return opacity >= 0 && opacity <= 1 && changeOpacity(float(opacity));
}

bool GaussianEditor::resetOpacity() { return changeOpacity(std::nullopt); }

bool GaussianEditor::setBaseColor(double r, double g, double b) {
    const std::array color{r, g, b};
    if (!std::ranges::all_of(color, [](double channel) { return channel >= 0 && channel <= 1; })) {
        return false;
    }
    return changeShCoefficient(0,
                               std::array{(float(r) - .5f) / gaussianShDc,
                                          (float(g) - .5f) / gaussianShDc,
                                          (float(b) - .5f) / gaussianShDc});
}

bool GaussianEditor::setShCoefficient(int index, double r, double g, double b) {
    const std::array values{r, g, b};
    if (index <= 0 || !std::ranges::all_of(values, [](double value) {
            return std::abs(value) <= StaticScene::coordinateLimit;
        })) {
        return false;
    }
    return changeShCoefficient(index, std::array{float(r), float(g), float(b)});
}

bool GaussianEditor::resetShCoefficient(int index) { return changeShCoefficient(index, std::nullopt); }

bool GaussianEditor::changeShCoefficient(int index, std::optional<std::array<float, 3>> value) {
    const auto degree = viewport_.shDegree();
    if (drag_ || !selectionIsCurrent() || index < 0 || unsigned(index) >= (degree + 1) * (degree + 1)) {
        return false;
    }
    const auto before = viewport_.transforms(viewport_.editScope());
    std::map<const GaussianShOverrides*, std::shared_ptr<const GaussianShOverrides>> revisions;
    return commitTransform(
        before, revise(before, selected_, [&](GaussianTransform& edit) {
            const auto prior = edit.harmonics;
            const auto known = revisions.find(prior.get());
            if (known != revisions.end()) {
                edit.harmonics = known->second;
                return;
            }
            auto values = prior ? *prior : GaussianShOverrides{};
            const auto which = unsigned(index);
            const auto found = std::ranges::lower_bound(values, which, {}, &GaussianShCoefficient::index);
            const bool present = found != values.end() && found->index == which;
            if (value && (!present || found->value != *value)) {
                if (present) {
                    found->value = *value;
                } else {
                    values.insert(found, {which, *value});
                }
                edit.harmonics = std::make_shared<GaussianShOverrides>(std::move(values));
            } else if (!value && present) {
                values.erase(found);
                edit.harmonics =
                    values.empty() ? nullptr : std::make_shared<GaussianShOverrides>(std::move(values));
            }
            revisions.emplace(prior.get(), edit.harmonics);
        }));
}

bool GaussianEditor::changeOpacity(std::optional<float> opacity) {
    if (drag_ || !selectionIsCurrent()) {
        return false;
    }
    const auto before = viewport_.transforms(viewport_.editScope());
    return commitTransform(before,
                           revise(before, selected_, [opacity](auto& edit) { edit.opacity = opacity; }));
}

bool GaussianEditor::hideSelection() { return suppressSelection(GaussianVisibility::Hidden); }

bool GaussianEditor::deleteSelection() { return suppressSelection(GaussianVisibility::Deleted); }

bool GaussianEditor::invertSelection() {
    if (drag_ || busy() || !viewport_.hasScene()) {
        return false;
    }
    const auto state = frame();
    const auto* spatial = state.fdu4d ? &state.fdu4d->spatial : state.scene.get();
    if (!spatial) {
        return false;
    }
    const auto scope = viewport_.editScope();
    const auto edits = viewport_.edits(scope);
    std::vector<std::size_t> inverted;
    const auto total = spatial->count();
    inverted.reserve(std::min(total, gaussianEditPointLimit));
    const auto& crop = edits.crop;
    const auto& transforms = edits.transforms;
    const bool sequentialIds = !(state.fdu4d && state.fdu4d->pageSource);
    std::size_t selIdx = 0;
    std::size_t cropIdx = 0;
    auto transformIt = transforms ? transforms->begin() : GaussianTransforms::const_iterator{};
    const auto transformEnd = transforms ? transforms->end() : GaussianTransforms::const_iterator{};
    for (std::size_t i = 0; i < total; ++i) {
        std::size_t id = 0;
        if (!sequentialIds) {
            constexpr auto capacity = FduPageSource::pageGaussians;
            id = state.fdu4d->sourcePages[i / capacity] * capacity + i % capacity;
        } else {
            id = sampledGaussian(i, spatial->sourceCount(), total);
        }
        if (sequentialIds) {
            while (selIdx < selected_.size() && selected_[selIdx] < id) {
                ++selIdx;
            }
            if (selIdx < selected_.size() && selected_[selIdx] == id) {
                continue;
            }
            if (crop) {
                while (cropIdx < crop->size() && (*crop)[cropIdx] < id) {
                    ++cropIdx;
                }
                if (cropIdx >= crop->size() || (*crop)[cropIdx] != id) {
                    continue;
                }
            }
            if (transforms) {
                while (transformIt != transformEnd && transformIt->first < id) {
                    ++transformIt;
                }
                if (transformIt != transformEnd && transformIt->first == id &&
                    transformIt->second.visibility != GaussianVisibility::Visible) {
                    continue;
                }
            }
        } else {
            if (std::ranges::binary_search(selected_, id)) {
                continue;
            }
            if (crop && !std::ranges::binary_search(*crop, id)) {
                continue;
            }
            if (transforms) {
                if (const auto found = transforms->find(id);
                    found != transformEnd && found->second.visibility != GaussianVisibility::Visible) {
                    continue;
                }
            }
        }
        if (inverted.size() >= gaussianEditPointLimit) {
            error_ = QStringLiteral("反选结果超出选区上限");
            Q_EMIT changed();
            return false;
        }
        inverted.push_back(id);
    }
    std::ranges::sort(inverted);
    inverted.erase(std::ranges::unique(inverted).begin(), inverted.end());
    selected_ = std::move(inverted);
    selectionScope_ = scope;
    error_.clear();
    updateCentroid();
    updateMarkers();
    Q_EMIT changed();
    return true;
}

bool GaussianEditor::suppressSelection(GaussianVisibility visibility) {
    if (drag_ || !selectionIsCurrent()) {
        return false;
    }
    const auto before = viewport_.transforms(viewport_.editScope());
    return commitTransform(before, revise(before, selected_, [visibility](auto& edit) {
                               if (edit.visibility != GaussianVisibility::Deleted) {
                                   edit.visibility = visibility;
                               }
                           }));
}

bool GaussianEditor::canRestoreVisibility() const {
    const auto edits = viewport_.transforms(viewport_.editScope());
    return edits && std::ranges::any_of(*edits, [](const auto& entry) {
               return entry.second.visibility != GaussianVisibility::Visible;
           });
}

bool GaussianEditor::restoreVisibility() {
    if (drag_ || busy()) {
        return false;
    }
    const auto scope = viewport_.editScope();
    const auto before = viewport_.transforms(scope);
    if (!before) {
        return false;
    }
    std::vector<std::size_t> suppressed;
    for (const auto& [id, edit] : *before) {
        if (edit.visibility != GaussianVisibility::Visible) {
            suppressed.push_back(id);
        }
    }
    return commitEdit(scope, before, revise(before, suppressed, [](auto& edit) {
                          edit.visibility = GaussianVisibility::Visible;
                      }));
}

bool GaussianEditor::cropToSelection() {
    if (drag_ || !selectionIsCurrent()) {
        return false;
    }
    const auto scope = viewport_.editScope();
    const auto before = viewport_.edits(scope);
    auto keep = std::make_shared<GaussianCrop>();
    if (before.crop) {
        std::ranges::set_intersection(*before.crop, selected_, std::back_inserter(*keep));
    } else {
        *keep = selected_;
    }
    if (before.transforms) {
        std::erase_if(*keep, [&](std::size_t id) {
            const auto found = before.transforms->find(id);
            return found != before.transforms->end() &&
                   found->second.visibility != GaussianVisibility::Visible;
        });
    }
    if (keep->empty() || (before.crop && *before.crop == *keep)) {
        return false;
    }
    auto after = before;
    after.crop = std::move(keep);
    return commitLayer(scope, before, std::move(after));
}

bool GaussianEditor::clearCrop() {
    const auto scope = viewport_.editScope();
    const auto before = viewport_.edits(scope);
    if (drag_ || busy() || !before.crop) {
        return false;
    }
    auto after = before;
    after.crop.reset();
    return commitLayer(scope, before, std::move(after));
}

bool GaussianEditor::transformSelection(GaussianTransform delta, bool aroundCentroid) {
    if (drag_ || !selectionIsCurrent() || !delta.valid() || delta == GaussianTransform{}) {
        return false;
    }
    if (aroundCentroid) {
        const auto center = (centroid_ && centroidVersion_ == viewport_.sceneVersion())
                                ? centroid_
                                : gaussianSelectionCentroid(frame(), selected_);
        if (!center) {
            return false;
        }
        delta = aroundPoint(delta, *center);
    }
    const auto before = viewport_.transforms(viewport_.editScope());
    return commitTransform(before, transformed(before, delta));
}

std::shared_ptr<const GaussianTransforms> GaussianEditor::transformed(
    const std::shared_ptr<const GaussianTransforms>& before,
    const GaussianTransform& delta,
    bool* unchanged) {
    return revise(
        before,
        selected_,
        [&delta](auto& edit) {
            edit.offset = delta.point(edit.offset);
            if (delta.rotation != GaussianQuaternion{1, 0, 0, 0}) {
                edit.rotation = multiplyGaussianRotations(delta.rotation, edit.rotation);
                const auto [w, x, y, z] = edit.rotation;
                const auto unit = QQuaternion(w, x, y, z).normalized();
                edit.rotation = {unit.scalar(), unit.x(), unit.y(), unit.z()};
            }
            edit.logScale += delta.logScale;
        },
        unchanged);
}

template <class Mutate>
std::shared_ptr<const GaussianTransforms> GaussianEditor::revise(
    const std::shared_ptr<const GaussianTransforms>& before,
    std::span<const std::size_t> indices,
    Mutate mutate,
    bool* unchanged) {
    if (unchanged) {
        *unchanged = false;
    }
    if (indices.empty()) {
        return {};
    }
    auto after =
        before ? std::make_shared<GaussianTransforms>(*before) : std::make_shared<GaussianTransforms>();
    bool anyChanged = false;
    for (const auto id : indices) {
        auto& edit = (*after)[id];
        const auto previous = edit;
        mutate(edit);
        anyChanged |= edit != previous;
        if (!edit.valid()) {
            return {};
        }
        if (edit == GaussianTransform{}) {
            after->erase(id);
        }
    }
    if (!anyChanged) {
        if (unchanged) {
            *unchanged = true;
        }
        return {};
    }
    const auto scope = viewport_.editScope();
    const auto crop = viewport_.edits(scope).crop;
    return checkEditBudget(scope, after->size() + (crop ? crop->size() : 0)) ? after : nullptr;
}

bool GaussianEditor::checkEditBudget(std::optional<double> scope, std::size_t count) {
    if (const auto document = viewport_.content().edits) {
        for (const auto& [otherScope, layer] : *document) {
            if (scope != otherScope) {
                count += layer.size();
            }
        }
    }
    if (count > gaussianEditPointLimit) {
        error_ = QStringLiteral("编辑超出预算");
        Q_EMIT changed();
        return false;
    }
    return true;
}

bool GaussianEditor::commitTransform(std::shared_ptr<const GaussianTransforms> before,
                                     std::shared_ptr<const GaussianTransforms> after) {
    return commitEdit(viewport_.editScope(), std::move(before), std::move(after));
}

bool GaussianEditor::commitEdit(std::optional<double> scope,
                                std::shared_ptr<const GaussianTransforms> before,
                                std::shared_ptr<const GaussianTransforms> after) {
    if (!after) {
        return false;
    }
    const auto crop = viewport_.edits(scope).crop;
    return commitLayer(scope, {std::move(before), crop}, {std::move(after), crop});
}

bool GaussianEditor::commitLayer(std::optional<double> scope,
                                 GaussianEditLayer before,
                                 GaussianEditLayer after) {
    if (!checkEditBudget(scope, after.size())) {
        return false;
    }
    undo_.push_back({scope, before, after});
    std::size_t historyPoints = 0;
    auto oldest = undo_.size();
    while (oldest && undo_.size() - oldest < historyLimit) {
        const auto& change = undo_[oldest - 1];
        historyPoints += change.before.size() + change.after.size();
        if (historyPoints > historyPointLimit) {
            break;
        }
        --oldest;
    }
    undo_.erase(undo_.begin(), undo_.begin() + std::ptrdiff_t(oldest));
    redo_.clear();
    viewport_.setEdits(scope, std::move(after));
    publish();
    return true;
}

void GaussianEditor::undo() {
    cancelDrag();
    if (undo_.empty()) {
        return;
    }
    const auto scope = undo_.back().scope;
    viewport_.setEdits(scope, undo_.back().before);
    redo_.push_back(std::move(undo_.back()));
    undo_.pop_back();
    publish();
    if (scope && scope != viewport_.editScope()) {
        Q_EMIT editScopeActivated(*scope);
    }
}

void GaussianEditor::redo() {
    cancelDrag();
    if (redo_.empty()) {
        return;
    }
    const auto scope = redo_.back().scope;
    viewport_.setEdits(scope, redo_.back().after);
    undo_.push_back(std::move(redo_.back()));
    redo_.pop_back();
    publish();
    if (scope && scope != viewport_.editScope()) {
        Q_EMIT editScopeActivated(*scope);
    }
}

bool GaussianEditor::beginDrag(int kind, QPointF location) {
    if (drag_ || !selectionIsCurrent() || kind < moveHandle || kind > scaleHandle || !finitePoint(location)) {
        return false;
    }
    const auto state = frame();
    const auto center = gaussianSelectionCentroid(state, selected_);
    const auto anchor = center ? gaussianViewportPosition(state, *center) : std::nullopt;
    if (!anchor) {
        return false;
    }
    const auto offset = location - QPointF((*anchor)[0], (*anchor)[1]);
    if (kind != moveHandle && std::hypot(offset.x() * width_, offset.y() * height_) < 1.) {
        return false;
    }
    drag_ = Drag{.kind = kind,
                 .sceneVersion = state.sceneVersion,
                 .start = location,
                 .anchor = {(*anchor)[0], (*anchor)[1]},
                 .camera = cameraView(state.camera, state.width, state.height),
                 .width = state.width,
                 .height = state.height,
                 .centroid = *center,
                 .before = viewport_.transforms(viewport_.editScope()),
                 .after = {},
                 .delta = {}};
    Q_EMIT changed();
    return true;
}

void GaussianEditor::updateDrag(QPointF location) {
    if (!drag_) {
        return;
    }
    if (drag_->sceneVersion != viewport_.sceneVersion() || !finitePoint(location)) {
        cancelDrag();
        return;
    }
    const auto& drag = *drag_;
    const auto pixels = [&drag](QPointF point) {
        return QPointF(point.x() * drag.width, point.y() * drag.height);
    };
    GaussianTransform delta;
    if (drag.kind == moveHandle) {
        const auto& camera = drag.camera;
        float depth = 1;
        if (camera.projection == CameraProjection::Perspective) {
            depth = 0;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                depth += (drag.centroid[axis] - camera.eye[axis]) * camera.forward[axis];
            }
        }
        const auto movement = pixels(location - drag.start);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            delta.offset[axis] = depth * float(movement.x() / camera.intrinsics[0] * camera.right[axis] +
                                               movement.y() / camera.intrinsics[1] * camera.down[axis]);
        }
    } else {
        const auto a = pixels(drag.start - drag.anchor);
        const auto b = pixels(location - drag.anchor);
        if (drag.kind == rotateHandle) {
            const auto [x, y, z] = drag.camera.forward;
            const auto angle = std::atan2(a.x() * b.y() - a.y() * b.x(), QPointF::dotProduct(a, b));
            const auto rotation =
                QQuaternion::fromAxisAndAngle(x, y, z, float(angle * 180. / std::acos(-1.)));
            delta.rotation = {rotation.scalar(), rotation.x(), rotation.y(), rotation.z()};
        } else {
            const auto ratio = std::hypot(b.x(), b.y()) / std::hypot(a.x(), a.y());
            delta.logScale = float(std::log(std::clamp(ratio, 1. / 32., 32.)));
        }
        delta = aroundPoint(delta, drag.centroid);
    }
    if (delta == drag.delta) {
        return;
    }
    bool unchanged = false;
    auto next = delta == GaussianTransform{} ? nullptr : transformed(drag.before, delta, &unchanged);
    if (!delta.valid() || (!next && !unchanged && delta != GaussianTransform{})) {
        cancelDrag();
        return;
    }
    if (unchanged) {
        next = drag.before;
    }
    drag_->delta = delta;
    drag_->after = next;
    viewport_.setPreviewTransforms(std::move(next));
    updateMarkers();
    Q_EMIT changed();
    Q_EMIT renderRequested();
}

void GaussianEditor::finishDrag(QPointF location) {
    updateDrag(location);
    if (!drag_) {
        return;
    }
    auto drag = std::exchange(drag_, std::nullopt);
    viewport_.setPreviewTransforms({});
    if (!commitTransform(std::move(drag->before), std::move(drag->after))) {
        updateMarkers();
        Q_EMIT changed();
        Q_EMIT renderRequested();
    }
}

void GaussianEditor::cancelDrag() {
    if (drag_) {
        drag_.reset();
        viewport_.setPreviewTransforms({});
        updateMarkers();
        Q_EMIT changed();
        Q_EMIT renderRequested();
    }
}

void GaussianEditor::publish() {
    cancelPending();
    error_.clear();
    if (viewport_.selectionScope() != selectionScope_) {
        clear();
    } else {
        updateCentroid();
        updateMarkers();
        Q_EMIT changed();
    }
    Q_EMIT renderRequested();
}

void GaussianEditor::observeFrame(const FrameStats& stats) {
    if (stats.sceneVersion != viewport_.sceneVersion() || !stats.viewportWidth || !stats.viewportHeight) {
        return;
    }
    const auto scope = viewport_.editScope();
    const bool editScopeChanged = scope != std::exchange(observedEditScope_, scope);
    if (selectionScope_ && viewport_.selectionScope() != selectionScope_) {
        clear();
    }
    if (drag_ && (drag_->sceneVersion != viewport_.sceneVersion() || drag_->width != stats.viewportWidth ||
                  drag_->height != stats.viewportHeight)) {
        cancelDrag();
    }
    width_ = stats.viewportWidth;
    height_ = stats.viewportHeight;
    if (!selected_.empty()) {
        const auto previous = markers_;
        const auto previousPivot = pivot_;
        const auto previousBounds = selectionBounds_;
        if (centroidVersion_ != stats.sceneVersion) {
            updateCentroid();
        }
        updateMarkers();
        if (editScopeChanged || markers_ != previous || pivot_ != previousPivot ||
            selectionBounds_ != previousBounds) {
            Q_EMIT changed();
        }
    } else if (editScopeChanged) {
        Q_EMIT changed();
    }
}

void GaussianEditor::select(QPointF first, QPointF last, int change, double clickRadius) {
    if (drag_ || !viewport_.hasScene() || !width_ || !height_ || change < replaceSelection ||
        change > reduceSelection || !std::isfinite(first.x()) || !std::isfinite(first.y()) ||
        !std::isfinite(last.x()) || !std::isfinite(last.y()) || !std::isfinite(clickRadius)) {
        return;
    }
    const auto selectionScope = viewport_.selectionScope();
    if (selectionScope_ != selectionScope) {
        clear();
    }
    cancelPending();
    pending_.emplace();
    const auto request = request_;
    const auto stop = pending_->get_token();
    const auto state = frame();
    const auto sampledFrame = viewport_.editScope();
    selectionScope_ = selectionScope;
    const auto pixel = [this](QPointF p) {
        return std::array{float(p.x() * width_), float(p.y() * height_)};
    };
    const SelectionRectangle rectangle{pixel(first), pixel(last)};
    const float radius = float(std::max(0., clickRadius) * std::min(width_, height_));
    const QPointer<GaussianEditor> receiver(this);
    auto* completions = &completions_;
    error_.clear();
    const bool accepted = worker_.tryPost(
        [receiver, completions, state, rectangle, radius, request, sampledFrame, change, stop] {
            GaussianSelection result;
            QString error;
            try {
                result = radius > 0 ? pickGaussianCenter(state, rectangle.last, radius, stop)
                                    : selectGaussianCenters(state, rectangle, maximumSelection, stop);
            } catch (const std::exception& exception) {
                error = QString::fromUtf8(exception.what());
            }
            if (stop.stop_requested()) {
                return;
            }
            completions->tryPost(
                [receiver, request, sampledFrame, change, result = std::move(result), error]() mutable {
                    if (receiver) {
                        receiver->finish(request, sampledFrame, std::move(result), change, error);
                    }
                });
        },
        sizeof(state) + sizeof(rectangle));
    if (!accepted) {
        pending_.reset();
        error_ = QStringLiteral("选择任务繁忙，请重试");
    }
    Q_EMIT changed();
}

bool GaussianEditor::applySelection(std::vector<std::size_t> hits, int change) {
    if (change == replaceSelection) {
        selected_ = std::move(hits);
        return true;
    }
    std::vector<std::size_t> updated;
    if (change == extendSelection) {
        std::ranges::set_union(selected_, hits, std::back_inserter(updated));
    } else {
        std::ranges::set_difference(selected_, hits, std::back_inserter(updated));
    }
    if (updated.size() > maximumSelection) {
        return false;
    }
    selected_ = std::move(updated);
    return true;
}

void GaussianEditor::finish(std::uint64_t request,
                            std::optional<double> sampledFrame,
                            GaussianSelection result,
                            int change,
                            QString error) {
    if (request != request_) {
        return;
    }
    pending_.reset();
    if (viewport_.editScope() != sampledFrame) {
        if (viewport_.selectionScope() != selectionScope_) {
            clear();
        } else {
            Q_EMIT changed();
        }
        return;
    }
    error_ = std::move(error);
    if (error_.isEmpty() && result.status != SelectionStatus::Cancelled &&
        (result.status == SelectionStatus::LimitExceeded ||
         !applySelection(std::move(result.sourceIndices), change))) {
        error_ = QStringLiteral("选区超出预算，请缩小范围");
    }
    updateCentroid();
    updateMarkers();
    Q_EMIT changed();
}

void GaussianEditor::updateMarkers() {
    markers_.clear();
    const auto state = frame();
    for (const auto& point : gaussianSelectionMarkers(state, selected_, maximumMarkers)) {
        markers_.append(QPointF(point[0], point[1]));
    }
    const auto pivot =
        centroid_ ? gaussianViewportPosition(state, drag_ ? drag_->delta.point(*centroid_) : *centroid_)
                  : std::nullopt;
    pivot_ = pivot ? QPointF((*pivot)[0], (*pivot)[1]) : QPointF(-1, -1);
}

void GaussianEditor::updateCentroid() {
    const auto state = frame();
    centroidVersion_ = state.sceneVersion;
    const auto geometry = gaussianSelectionGeometry(state, selected_);
    centroid_ = geometry ? std::optional(geometry->centroid) : std::nullopt;
    selectionBounds_ = geometry ? std::optional(geometry->bounds) : std::nullopt;
}
}
