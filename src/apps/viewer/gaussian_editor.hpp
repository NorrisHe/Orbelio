#pragma once

#include <orbelio/core/executor.hpp>
#include <orbelio/core/gaussian_selection.hpp>
#include <orbelio/core/viewport_state.hpp>
#include <orbelio/core/scene_loader.hpp>
#include <QObject>
#include <QPointF>
#include <QTimer>
#include <QVariantMap>
#include <QStringList>
#include <QVariantList>

namespace orbelio {
class GaussianEditor final : public QObject {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QVariantList markers READ markers NOTIFY changed)
    Q_PROPERTY(QVariantList selectionBoxEdges READ selectionBoxEdges NOTIFY changed)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY changed)
    Q_PROPERTY(QPointF pivot READ pivot NOTIFY changed)
    Q_PROPERTY(bool dragging READ dragging NOTIFY changed)
    Q_PROPERTY(int dragAxis READ dragAxis NOTIFY changed)
    Q_PROPERTY(bool dragSnapping READ dragSnapping NOTIFY changed)
    Q_PROPERTY(QString dragReadout READ dragReadout NOTIFY changed)
    Q_PROPERTY(QVariantMap dragHud READ dragHud NOTIFY changed)
    Q_PROPERTY(bool canRestoreVisibility READ canRestoreVisibility NOTIFY changed)
    Q_PROPERTY(bool cropped READ cropped NOTIFY changed)
    Q_PROPERTY(QVariantMap selectionBounds READ selectionBounds NOTIFY changed)
    Q_PROPERTY(bool exporting READ exporting NOTIFY exportChanged)
    Q_PROPERTY(QString exportStatus READ exportStatus NOTIFY exportChanged)
public:
    GaussianEditor(ViewportState& viewport, IExecutor& worker, IExecutor& completions);
    ~GaussianEditor() override;

    int count() const { return int(selected_.size()); }

    bool busy() const { return pending_.has_value(); }

    QString error() const { return error_; }

    QVariantList markers() const { return markers_; }

    QVariantList selectionBoxEdges() const { return selectionBoxEdges_; }

    bool canUndo() const { return !undo_.empty(); }

    bool canRedo() const { return !redo_.empty(); }

    QPointF pivot() const { return pivot_; }

    bool dragging() const { return drag_.has_value(); }

    int dragAxis() const { return drag_ ? drag_->axis : -1; }

    bool dragSnapping() const { return drag_ ? drag_->snapping : false; }

    QString dragReadout() const;
    QVariantMap dragHud() const;

    bool canRestoreVisibility() const;

    bool cropped() const { return bool(viewport_.edits(viewport_.editScope()).crop); }

    QVariantMap selectionBounds() const;

    bool exporting() const { return exportOperation_.has_value(); }

    QString exportStatus() const { return exportStatus_; }

    void exportPly(QString destination,
                   QStringList sourcePaths,
                   QString plyFrame,
                   SceneLoader::ExportReader read);

    Q_INVOKABLE void select(QPointF first, QPointF last, int change, double clickRadius);
    Q_INVOKABLE void selectLasso(const QVariantList& points, int change);
    Q_INVOKABLE void clear();
    Q_INVOKABLE bool selectAll();
    Q_INVOKABLE bool invertSelection();
    Q_INVOKABLE bool translate(double x, double y, double z);
    Q_INVOKABLE bool rotate(double x, double y, double z);
    Q_INVOKABLE bool scale(double factor);
    Q_INVOKABLE bool setOpacity(double opacity);
    Q_INVOKABLE bool resetOpacity();
    Q_INVOKABLE bool setBaseColor(double r, double g, double b);
    Q_INVOKABLE bool setShCoefficient(int index, double r, double g, double b);
    Q_INVOKABLE bool resetShCoefficient(int index);
    Q_INVOKABLE bool hideSelection();
    Q_INVOKABLE bool deleteSelection();
    Q_INVOKABLE bool restoreVisibility();
    Q_INVOKABLE bool cropToSelection();
    Q_INVOKABLE bool clearCrop();
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE bool beginDrag(int kind, QPointF location, int axis = -1);
    Q_INVOKABLE void updateDrag(QPointF location);
    Q_INVOKABLE void setDragAxis(int axis);
    Q_INVOKABLE void toggleDragAxis(int axis);
    Q_INVOKABLE void setDragSnap(bool enabled);
    Q_INVOKABLE void finishDrag(QPointF location);
    Q_INVOKABLE void cancelDrag();
    Q_INVOKABLE void previewOpacity(double opacity);
    Q_INVOKABLE void clearAttributePreview();
    void reset();
    void observeFrame(const FrameStats& frame);
    using Content = ViewportState::ContentSnapshot;

    struct BoundsMeasurement {
        Content content;
        std::optional<CenterBounds> bounds;
    };

    void measureBounds(const Content& content);
    const BoundsMeasurement* measuredBounds(const Content& content) const;
    static bool needsBoundsMeasurement(const Content& content);

Q_SIGNALS:
    void changed();
    void renderRequested();
    void boundsChanged();
    void exportChanged();
    void editScopeActivated(double timestamp);

private:
    void finish(std::uint64_t request,
                std::optional<double> sampledFrame,
                GaussianSelection result,
                int change,
                QString error);
    void updateMarkers();
    bool applySelection(std::vector<std::size_t> hits, int change);
    void cancelPending();
    FrameState frame() const;
    bool selectionIsCurrent() const;
    bool transformSelection(GaussianTransform delta, bool aroundCentroid);
    bool changeOpacity(std::optional<float> opacity);
    bool changeShCoefficient(int index, std::optional<std::array<float, 3>> value);
    bool suppressSelection(GaussianVisibility visibility);
    template <class Mutate>
    std::shared_ptr<const GaussianTransforms> revise(const std::shared_ptr<const GaussianTransforms>& before,
                                                     std::span<const std::size_t> indices,
                                                     Mutate mutate,
                                                     bool* unchanged = nullptr);
    std::shared_ptr<const GaussianTransforms> transformed(
        const std::shared_ptr<const GaussianTransforms>& before,
        const GaussianTransform& delta,
        bool* unchanged = nullptr);
    bool commitTransform(std::shared_ptr<const GaussianTransforms> before,
                         std::shared_ptr<const GaussianTransforms> after);
    bool commitEdit(std::optional<double> scope,
                    std::shared_ptr<const GaussianTransforms> before,
                    std::shared_ptr<const GaussianTransforms> after);
    void updateCentroid();
    void startBoundsMeasurement();

    bool commitLayer(std::optional<double> scope, GaussianEditLayer before, GaussianEditLayer after);
    bool checkEditBudget(std::optional<double> scope, std::size_t count);

    struct TransformChange {
        std::optional<double> scope;
        GaussianEditLayer before;
        GaussianEditLayer after;
    };

    struct Drag {
        int kind = 0;
        int axis = -1;
        bool snapping = false;
        std::uint64_t sceneVersion = 0;
        QPointF start;
        QPointF lastLocation;
        QPointF anchor;
        CameraView camera;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        float sceneRadius = 1.f;
        std::array<float, 3> centroid{};
        float minBaseLogScale = 0.f;
        float maxBaseLogScale = 0.f;
        std::shared_ptr<const std::vector<std::size_t>> selectedIds;
        std::shared_ptr<const GaussianTransforms> before;
        GaussianTransform delta;
        std::array<float, 3> displayTranslation{};
        float displayAngleDegrees = 0.f;
        float displayScaleFactor = 1.f;
    };

    void recomputeDrag();
    void publish();

    ViewportState& viewport_;
    IExecutor& worker_;
    IExecutor& completions_;
    std::optional<std::stop_source> pending_;
    std::uint64_t request_ = 0;
    std::optional<double> selectionScope_;
    std::optional<double> observedEditScope_;
    std::vector<std::size_t> selected_;
    std::vector<TransformChange> undo_;
    std::vector<TransformChange> redo_;
    QVariantList markers_;
    QVariantList selectionBoxEdges_;
    QPointF pivot_{-1, -1};
    std::optional<std::array<float, 3>> centroid_;
    std::optional<CenterBounds> selectionBounds_;
    std::uint64_t centroidVersion_ = 0;
    std::optional<Drag> drag_;
    bool attributePreviewActive_ = false;
    std::uint64_t previewSerial_ = 0;
    QString error_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    QTimer boundsTimer_;
    std::optional<std::stop_source> boundsWork_;
    std::optional<Content> boundsInFlight_;
    std::optional<Content> desiredBounds_;
    std::optional<BoundsMeasurement> sceneBounds_;
    std::optional<std::stop_source> exportOperation_;
    QString exportStatus_;
};
}
