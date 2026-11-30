#pragma once

#include <orbelio/core/executor.hpp>
#include <orbelio/core/gaussian_selection.hpp>
#include <orbelio/core/viewport_state.hpp>
#include <QObject>
#include <QPointF>
#include <QVariantList>

namespace orbelio {
class GaussianEditor final : public QObject {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QVariantList markers READ markers NOTIFY changed)
public:
    GaussianEditor(ViewportState& viewport, IExecutor& worker, IExecutor& completions);
    ~GaussianEditor() override;

    int count() const { return int(selected_.size()); }

    bool busy() const { return pending_.has_value(); }

    QString error() const { return error_; }

    QVariantList markers() const { return markers_; }

    Q_INVOKABLE void select(QPointF first, QPointF last, int change, double clickRadius);
    Q_INVOKABLE void clear();
    void observeFrame(const FrameStats& frame);

Q_SIGNALS:
    void changed();

private:
    void finish(std::uint64_t request, GaussianSelection result, int change, QString error);
    void updateMarkers();
    bool applySelection(std::vector<std::size_t> hits, int change);
    void cancelPending();
    FrameState frame() const;

    ViewportState& viewport_;
    IExecutor& worker_;
    IExecutor& completions_;
    std::optional<std::stop_source> pending_;
    std::uint64_t request_ = 0;
    std::optional<double> plyFrameTime_;
    std::vector<std::size_t> selected_;
    QVariantList markers_;
    QString error_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
};
}
