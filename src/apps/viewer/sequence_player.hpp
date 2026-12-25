#pragma once

#include <orbelio/core/scene_loader.hpp>
#include <orbelio/core/viewport_state.hpp>
#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QString>
#include <map>
#include <optional>
#include <orbelio/core/performance.hpp>
#include <QVariantMap>

namespace orbelio {
class SequencePlayer final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY changed)
    Q_PROPERTY(bool playing READ playing WRITE setPlaying NOTIFY changed)
    Q_PROPERTY(bool looping READ looping WRITE setLooping NOTIFY changed)
    Q_PROPERTY(double playbackRate READ playbackRate WRITE setPlaybackRate NOTIFY changed)
    Q_PROPERTY(bool hasLoopRange READ hasLoopRange NOTIFY changed)
    Q_PROPERTY(double loopStartTime READ loopStartTime NOTIFY changed)
    Q_PROPERTY(double loopEndTime READ loopEndTime NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(double requestedTime READ requestedTime NOTIFY changed)
    Q_PROPERTY(double frameTime READ frameTime NOTIFY changed)
    Q_PROPERTY(double startTime READ startTime NOTIFY changed)
    Q_PROPERTY(double endTime READ endTime NOTIFY changed)
    Q_PROPERTY(int frameIndex READ frameIndex NOTIFY changed)
    Q_PROPERTY(int frameCount READ frameCount NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QVariantList cachedRanges READ cachedRanges NOTIFY changed)
    Q_PROPERTY(QVariantMap statistics READ statistics NOTIFY changed)
public:
    enum class FrameAcceptance { NotHandled, Committed, FailedConsumed };

    SequencePlayer(SceneLoader& loader,
                   ViewportState& viewport,
                   QObject* parent = nullptr,
                   SceneLoader::Now now = SceneLoader::Clock::now);
    ~SequencePlayer() override;

    bool active() const { return sequence_ || fdu4d_; }

    const FrameSequence* frameSequence() const { return sequence_.get(); }

    bool playing() const { return timer_.isActive(); }

    bool looping() const { return looping_; }

    double playbackRate() const { return playbackRate_; }

    bool hasLoopRange() const { return loopStartTime_.has_value() || loopEndTime_.has_value(); }

    double loopStartTime() const { return loopStartTime_.value_or(startTime()); }

    double loopEndTime() const { return loopEndTime_.value_or(endTime()); }

    bool busy() const {
        if (fdu4d_) {
            return suspended_ || pending_ || (fdu4d_->pageSource && read_ && !read_->prefetch) ||
                   requestedTime_ != displayedTime_;
        }
        return active() &&
               (suspended_ || pending_ || desiredIndex_ != displayedIndex_ || (read_ && !read_->prefetch));
    }

    double requestedTime() const { return requestedTime_; }

    std::uint64_t commandRevision() const { return commandRevision_; }

    double seekFrameTime(double time) const;

    double frameTime() const {
        return fdu4d_ ? displayedTime_ : sequence_ ? sequence_->frames[displayedIndex_].timestampSeconds : 0;
    }

    double startTime() const {
        return fdu4d_ ? fdu4d_->startTime : sequence_ ? sequence_->frames.front().timestampSeconds : 0;
    }

    double endTime() const { return fdu4d_ ? fdu4d_->endTime : sequence_ ? sequence_->endTimeSeconds : 0; }

    int frameIndex() const { return active() ? int(displayedIndex_) : -1; }

    int frameCount() const {
        return fdu4d_ ? fdu4d_->sampleCount() : sequence_ ? int(sequence_->frames.size()) : 0;
    }

    qulonglong cacheBytes() const { return cacheBytes_; }

    std::size_t discardableCacheBytes() const;

    qulonglong cacheHits() const { return cacheHits_; }

    qulonglong frameReads() const { return frameReads_; }

    QString error() const { return error_; }

    QVariantList cachedRanges() const { return cachedRanges_; }

    QVariantMap statistics() const;

    bool awaitingNewPreviewFrame() const {
        return acceptsPartialFrames() && read_ && !read_->prefetch && desiredIndex_ != displayedIndex_;
    }

    ViewportState::ContentSnapshot confirmedContent() const {
        return pending_ && !pending_->visible ? pending_->previous : viewport_.content();
    }

    QString frameAsset() const {
        return sequence_ ? QString::fromUtf8(sequence_->assetAt(displayedIndex_)) : QString{};
    }

    void activate(std::shared_ptr<const FrameSequence> sequence, std::shared_ptr<const StaticScene> first);
    void activateFdu4d(std::shared_ptr<const Fdu4dScene> scene);
    void suspend();
    void resume();
    void clear();
    void setPlaying(bool enabled);
    void setLooping(bool enabled);
    void setPlaybackRate(double rate);
    Q_INVOKABLE void cyclePlaybackRate();
    Q_INVOKABLE bool setLoopStart(double seconds);
    Q_INVOKABLE bool setLoopEnd(double seconds);
    Q_INVOKABLE void clearLoopRange();
    void previewBudgetChanged();
    void trimCache(std::size_t bytes);
    Q_INVOKABLE void seek(double seconds);
    Q_INVOKABLE void step(int delta);
    Q_INVOKABLE int frameIndexAt(double seconds) const;
    void advance(double seconds);
    FrameAcceptance acceptFrame(const FrameStats& frame, const QString& error);
Q_SIGNALS:
    void changed();
    void frameRequested();

private:
    struct CacheEntry {
        std::shared_ptr<const StaticScene> scene;
        std::uint64_t used = 0;
    };

    struct PendingFrame {
        std::size_t index = 0;
        std::uint64_t version = 0;
        double time = 0;
        ViewportState::ContentSnapshot previous;
        bool visible = false;
    };

    struct PendingRead {
        std::size_t index = 0;
        bool prefetch = false;
        std::stop_source stop;
        std::vector<std::size_t> pages;
    };

    struct SeekRequest {
        std::uint64_t id = 0;
        std::size_t index = 0;
        double time = 0;
        std::uint64_t version = 0;
        SceneLoader::Clock::time_point started;
        std::optional<double> firstVisibleMs;
    };

    void request(double seconds);
    void dispatch();
    bool advancePlyPreview();
    bool acceptsPartialFrames() const;
    void commitDisplayedFrame();
    void dispatchFdu();
    const std::vector<std::size_t>& selectedFduPages();
    bool dispatchFduPages();
    void prefetchFduPages();
    bool requestFduPages(std::vector<std::size_t> pages, bool prefetch);
    void finishFduRead(std::uint64_t generation, SceneLoadResult result);
    std::size_t fduCacheBytes() const;
    void prefetchNext();
    bool queueRead(std::size_t index, bool prefetch);
    void finishRead(std::uint64_t generation, SceneLoadResult result);
    void finishPrefetch(std::size_t index, SceneLoadResult result);
    void present(std::size_t index,
                 std::shared_ptr<const StaticScene> scene,
                 std::shared_ptr<const Fdu4dScene> fduPages = {});
    void cache(std::size_t index, std::shared_ptr<const StaticScene> scene);
    void makeReadHeadroom();
    void restorePendingFrame();
    void fail(QString error);
    void beginSeek(double time, std::size_t index, bool retry);
    void associateSeek();
    void observeSeek(const FrameStats& frame);
    void addLoadTimings(const SceneLoadTimings& timings);
    void cancelSeek();
    void evict(std::map<std::size_t, CacheEntry>::iterator entry);
    bool evictOldestUnused();
    void rebuildCachedRanges();
    SceneLoader& loader_;
    ViewportState& viewport_;
    std::shared_ptr<const FrameSequence> sequence_;
    std::shared_ptr<const Fdu4dScene> fdu4d_;
    std::shared_ptr<const Fdu4dScene> prefetchedFdu_;
    std::optional<double> fduSelectionTime_;
    std::optional<double> fduPrefetchAttemptedFor_;
    std::vector<std::size_t> fduSelectedPages_;
    std::uint64_t fduPageRequests_ = 0;
    std::uint64_t fduPrefetchHits_ = 0;
    std::uint64_t fduPrefetchInFlightHits_ = 0;
    std::uint64_t fduPrefetchReads_ = 0;
    std::uint64_t fduPrefetchCancellations_ = 0;
    RollingMetric fduPrefetchReadMs_;
    double displayedTime_ = 0;
    std::map<std::size_t, CacheEntry> cache_;
    std::optional<PendingFrame> pending_;
    std::size_t displayedIndex_ = 0;
    std::size_t desiredIndex_ = 0;
    std::size_t cacheBytes_ = 0;
    std::uint64_t cacheHits_ = 0;
    std::uint64_t frameReads_ = 0;
    std::uint64_t prefetchedFrames_ = 0;
    std::uint64_t useSerial_ = 0;
    std::uint64_t generation_ = 0;
    double requestedTime_ = 0;
    std::uint64_t commandRevision_ = 1;
    std::optional<PendingRead> read_;
    bool suspended_ = false;
    bool looping_ = false;
    double playbackRate_ = 1.0;
    std::optional<double> loopStartTime_;
    std::optional<double> loopEndTime_;
    QString error_;
    QTimer timer_;
    QElapsedTimer clock_;
    SceneLoader::Now now_;
    std::optional<SeekRequest> seek_;
    std::uint64_t requestSerial_ = 0;
    std::uint64_t seekRequests_ = 0;
    std::uint64_t supersededSeeks_ = 0;
    std::uint64_t failedSeeks_ = 0;
    std::uint64_t noOpSeeks_ = 0;
    std::uint64_t cancelledSeeks_ = 0;
    std::uint64_t supersededPreviewFrames_ = 0;
    std::uint64_t cacheLookups_ = 0;
    std::uint64_t cacheEvictions_ = 0;
    RollingMetric firstVisibleMs_;
    RollingMetric previewFirstVisibleMs_;
    RollingMetric targetReadyMs_;
    std::map<std::string, RollingMetric, std::less<>> loadMetrics_;
    QVariantList cachedRanges_;
    QVariantMap lastCompletedSeek_;
};
}
