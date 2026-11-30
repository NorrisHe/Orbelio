#include "gaussian_editor.hpp"
#include <QPointer>
#include <QQuaternion>
#include <algorithm>
#include <cmath>
#include <iterator>

namespace orbelio {
namespace {
constexpr std::size_t maximumSelection = gaussianEditPointLimit;
constexpr std::size_t maximumMarkers = 128;
constexpr std::size_t historyLimit = 20;
constexpr std::size_t historyPointLimit = 4 * maximumSelection;
constexpr int replaceSelection = 0;
constexpr int extendSelection = 1;
constexpr int reduceSelection = 2;
}

GaussianEditor::GaussianEditor(ViewportState& viewport, IExecutor& worker, IExecutor& completions)
    : viewport_(viewport), worker_(worker), completions_(completions) {}

GaussianEditor::~GaussianEditor() { cancelPending(); }

FrameState GaussianEditor::frame() const { return viewport_.frame(0, width_, height_); }

void GaussianEditor::cancelPending() {
    if (pending_) {
        pending_->request_stop();
        pending_.reset();
    }
    ++request_;
}

void GaussianEditor::clear() {
    cancelPending();
    plyFrameTime_.reset();
    selected_.clear();
    markers_.clear();
    error_.clear();
    Q_EMIT changed();
}

void GaussianEditor::reset() {
    undo_.clear();
    redo_.clear();
    clear();
}

bool GaussianEditor::selectionIsCurrent() const {
    return viewport_.hasScene() && !selected_.empty() && !busy() && viewport_.editScope() == plyFrameTime_;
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

bool GaussianEditor::transformSelection(GaussianTransform delta, bool aroundCentroid) {
    if (!selectionIsCurrent() || !delta.valid() || delta == GaussianTransform{}) {
        return false;
    }
    if (aroundCentroid) {
        const auto center = gaussianSelectionCentroid(frame(), selected_);
        if (!center) {
            return false;
        }
        const auto moved = delta.vector(*center);
        for (std::size_t axis = 0; axis < moved.size(); ++axis) {
            delta.offset[axis] = (*center)[axis] - moved[axis];
        }
    }
    const auto before = viewport_.transforms(plyFrameTime_);
    auto after =
        before ? std::make_shared<GaussianTransforms>(*before) : std::make_shared<GaussianTransforms>();
    for (const auto id : selected_) {
        auto& edit = (*after)[id];
        edit.offset = delta.point(edit.offset);
        if (delta.rotation != GaussianQuaternion{1, 0, 0, 0}) {
            edit.rotation = multiplyGaussianRotations(delta.rotation, edit.rotation);
            const auto [w, x, y, z] = edit.rotation;
            const auto unit = QQuaternion(w, x, y, z).normalized();
            edit.rotation = {unit.scalar(), unit.x(), unit.y(), unit.z()};
        }
        edit.logScale += delta.logScale;
        if (!edit.valid()) {
            return false;
        }
        if (edit == GaussianTransform{}) {
            after->erase(id);
        }
    }
    auto documentPointCount = after->size();
    if (const auto document = viewport_.content().edits) {
        for (const auto& [scope, transforms] : *document) {
            if (scope != plyFrameTime_) {
                documentPointCount += transforms->size();
            }
        }
    }
    if (documentPointCount > gaussianEditPointLimit) {
        error_ = QStringLiteral("编辑超出预算");
        Q_EMIT changed();
        return false;
    }
    undo_.push_back({plyFrameTime_, before, after});
    std::size_t historyPoints = 0;
    auto oldest = undo_.size();
    while (oldest && undo_.size() - oldest < historyLimit) {
        const auto& change = undo_[oldest - 1];
        historyPoints += (change.before ? change.before->size() : 0) + change.after->size();
        if (historyPoints > historyPointLimit) {
            break;
        }
        --oldest;
    }
    undo_.erase(undo_.begin(), undo_.begin() + std::ptrdiff_t(oldest));
    redo_.clear();
    viewport_.setTransforms(plyFrameTime_, after);
    publish();
    return true;
}

void GaussianEditor::undo() {
    if (undo_.empty()) {
        return;
    }
    const auto& change = undo_.back();
    viewport_.setTransforms(change.scope, change.before);
    redo_.push_back(std::move(undo_.back()));
    undo_.pop_back();
    publish();
}

void GaussianEditor::redo() {
    if (redo_.empty()) {
        return;
    }
    const auto& change = redo_.back();
    viewport_.setTransforms(change.scope, change.after);
    undo_.push_back(std::move(redo_.back()));
    redo_.pop_back();
    publish();
}

void GaussianEditor::publish() {
    cancelPending();
    error_.clear();
    if (viewport_.editScope() != plyFrameTime_) {
        clear();
    } else {
        updateMarkers();
        Q_EMIT changed();
    }
    Q_EMIT renderRequested();
}

void GaussianEditor::observeFrame(const FrameStats& stats) {
    if (stats.sceneVersion != viewport_.sceneVersion() || !stats.viewportWidth || !stats.viewportHeight) {
        return;
    }
    const auto content = viewport_.content();
    if (content.scene && content.sequenceTime && plyFrameTime_ && content.sequenceTime != plyFrameTime_) {
        clear();
    }
    width_ = stats.viewportWidth;
    height_ = stats.viewportHeight;
    if (!selected_.empty()) {
        const auto previous = markers_;
        updateMarkers();
        if (markers_ != previous) {
            Q_EMIT changed();
        }
    }
}

void GaussianEditor::select(QPointF first, QPointF last, int change, double clickRadius) {
    if (!viewport_.hasScene() || !width_ || !height_ || change < replaceSelection ||
        change > reduceSelection || !std::isfinite(first.x()) || !std::isfinite(first.y()) ||
        !std::isfinite(last.x()) || !std::isfinite(last.y()) || !std::isfinite(clickRadius)) {
        return;
    }
    cancelPending();
    pending_.emplace();
    const auto request = request_;
    const auto stop = pending_->get_token();
    const auto state = frame();
    const auto content = viewport_.content();
    plyFrameTime_ = content.scene ? content.sequenceTime : std::nullopt;
    const auto pixel = [this](QPointF p) {
        return std::array{float(p.x() * width_), float(p.y() * height_)};
    };
    const SelectionRectangle rectangle{pixel(first), pixel(last)};
    const float radius = float(std::max(0., clickRadius) * std::min(width_, height_));
    const QPointer<GaussianEditor> receiver(this);
    auto* completions = &completions_;
    error_.clear();
    const bool accepted = worker_.tryPost(
        [receiver, completions, state, rectangle, radius, request, change, stop] {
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
            completions->tryPost([receiver, request, change, result = std::move(result), error]() mutable {
                if (receiver) {
                    receiver->finish(request, std::move(result), change, error);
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

void GaussianEditor::finish(std::uint64_t request, GaussianSelection result, int change, QString error) {
    if (request != request_) {
        return;
    }
    pending_.reset();
    const auto content = viewport_.content();
    if (content.scene && content.sequenceTime != plyFrameTime_) {
        clear();
        return;
    }
    error_ = std::move(error);
    if (error_.isEmpty() && result.status != SelectionStatus::Cancelled &&
        (result.status == SelectionStatus::LimitExceeded ||
         !applySelection(std::move(result.sourceIndices), change))) {
        error_ = QStringLiteral("选区超出预算，请缩小范围");
    }
    updateMarkers();
    Q_EMIT changed();
}

void GaussianEditor::updateMarkers() {
    markers_.clear();
    for (const auto& point : gaussianSelectionMarkers(frame(), selected_, maximumMarkers)) {
        markers_.append(QPointF(point[0], point[1]));
    }
}
}
