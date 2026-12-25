#include "sequence_player.hpp"
#include <QPointer>
#include <QSignalBlocker>
#include <algorithm>
#include <cmath>

namespace orbelio {
namespace {
constexpr int playbackTickMilliseconds = 16;
constexpr double millisecondsPerSecond = 1000.;
}

SequencePlayer::SequencePlayer(SceneLoader& loader,
                               ViewportState& viewport,
                               QObject* parent,
                               SceneLoader::Now now)
    : QObject(parent), loader_(loader), viewport_(viewport), now_(std::move(now)) {
    timer_.setInterval(playbackTickMilliseconds);
    timer_.setTimerType(Qt::PreciseTimer);
    connect(&timer_, &QTimer::timeout, this, [this] { advance(clock_.restart() / millisecondsPerSecond); });
}

SequencePlayer::~SequencePlayer() {
    if (read_) {
        read_->stop.request_stop();
    }
}

void SequencePlayer::suspend() {
    timer_.stop();
    suspended_ = true;
    ++generation_;
    if (read_) {
        read_->stop.request_stop();
    }
    prefetchedFdu_.reset();
    fduPrefetchAttemptedFor_.reset();
    cancelSeek();
    restorePendingFrame();
    Q_EMIT changed();
}

void SequencePlayer::resume() {
    suspended_ = false;
    desiredIndex_ = displayedIndex_;
    requestedTime_ = frameTime();
    Q_EMIT changed();
}

void SequencePlayer::clear() {
    QSignalBlocker notifications(this);
    suspend();
    sequence_.reset();
    fdu4d_.reset();
    fduSelectionTime_.reset();
    fduSelectedPages_.clear();
    fduPageRequests_ = 0;
    fduPrefetchHits_ = 0;
    fduPrefetchInFlightHits_ = 0;
    fduPrefetchReads_ = 0;
    fduPrefetchCancellations_ = 0;
    fduPrefetchReadMs_ = RollingMetric{};
    displayedTime_ = 0;
    cache_.clear();
    cacheBytes_ = 0;
    cacheHits_ = 0;
    frameReads_ = 0;
    prefetchedFrames_ = 0;
    seekRequests_ = 0;
    supersededSeeks_ = 0;
    failedSeeks_ = 0;
    noOpSeeks_ = 0;
    cancelledSeeks_ = 0;
    supersededPreviewFrames_ = 0;
    cacheLookups_ = 0;
    cacheEvictions_ = 0;
    firstVisibleMs_ = RollingMetric{};
    previewFirstVisibleMs_ = RollingMetric{};
    targetReadyMs_ = RollingMetric{};
    loadMetrics_.clear();
    cachedRanges_.clear();
    lastCompletedSeek_.clear();
    requestedTime_ = 0;
    playbackRate_ = 1.0;
    loopStartTime_.reset();
    loopEndTime_.reset();
    error_.clear();
    suspended_ = false;
    notifications.unblock();
    Q_EMIT changed();
}

void SequencePlayer::activate(std::shared_ptr<const FrameSequence> sequence,
                              std::shared_ptr<const StaticScene> first) {
    QSignalBlocker notifications(this);
    clear();
    sequence_ = std::move(sequence);
    displayedIndex_ = 0;
    desiredIndex_ = 0;
    if (active()) {
        requestedTime_ = startTime();
        cache(0, std::move(first));
        frameReads_ = 1;
    }
    notifications.unblock();
    Q_EMIT changed();
}

void SequencePlayer::setLooping(bool enabled) {
    commandRevision_ += looping_ != enabled;
    looping_ = enabled;
    Q_EMIT changed();
}

void SequencePlayer::setPlaybackRate(double rate) {
    if (!std::isfinite(rate) || rate <= 0) {
        return;
    }
    const auto clamped = std::clamp(rate, 0.125, 8.0);
    if (playbackRate_ == clamped) {
        return;
    }
    playbackRate_ = clamped;
    Q_EMIT changed();
}

void SequencePlayer::cyclePlaybackRate() {
    constexpr std::array<double, 4> presets{0.25, 0.5, 1.0, 2.0};
    const auto next = std::ranges::find_if(presets, [this](double r) { return r > playbackRate_ + 1e-6; });
    setPlaybackRate(next == presets.end() ? presets.front() : *next);
}

bool SequencePlayer::setLoopStart(double seconds) {
    if (!active() || !std::isfinite(seconds)) {
        return false;
    }
    const auto clamped = std::clamp(seconds, startTime(), endTime());
    if (clamped >= endTime()) {
        return false;
    }
    if (loopEndTime_ && clamped >= *loopEndTime_) {
        loopEndTime_.reset();
    }
    loopStartTime_ = clamped;
    Q_EMIT changed();
    return true;
}

bool SequencePlayer::setLoopEnd(double seconds) {
    if (!active() || !std::isfinite(seconds)) {
        return false;
    }
    const auto clamped = std::clamp(seconds, startTime(), endTime());
    if (clamped <= loopStartTime()) {
        return false;
    }
    loopEndTime_ = clamped;
    Q_EMIT changed();
    return true;
}

void SequencePlayer::clearLoopRange() {
    if (!hasLoopRange()) {
        return;
    }
    loopStartTime_.reset();
    loopEndTime_.reset();
    Q_EMIT changed();
}

void SequencePlayer::activateFdu4d(std::shared_ptr<const Fdu4dScene> scene) {
    QSignalBlocker notifications(this);
    clear();
    fdu4d_ = std::move(scene);
    displayedIndex_ = 0;
    desiredIndex_ = 0;
    displayedTime_ = startTime();
    requestedTime_ = displayedTime_;
    notifications.unblock();
    Q_EMIT changed();
}

void SequencePlayer::setPlaying(bool enabled) {
    const bool wasPlaying = playing();
    if (enabled && active() && !suspended_ && error_.isEmpty()) {
        cancelSeek();
        if (requestedTime_ >= loopEndTime() || (hasLoopRange() && requestedTime_ < loopStartTime())) {
            request(loopStartTime());
        }
        if (active() && !suspended_ && error_.isEmpty()) {
            clock_.start();
            timer_.start();
            if (fdu4d_ && fdu4d_->pageSource) {
                dispatchFdu();
            } else if (sequence_ && sequence_->source) {
                prefetchNext();
            }
        }
    } else {
        timer_.stop();
    }
    commandRevision_ += wasPlaying != playing();
    Q_EMIT changed();
}

double SequencePlayer::seekFrameTime(double time) const {
    if (fdu4d_) {
        return fdu4d_->clampTime(time);
    }
    return sequence_ ? sequence_->frames[sequence_->frameAt(sequence_->clampTime(time))].timestampSeconds : 0;
}

void SequencePlayer::seek(double seconds) {
    setPlaying(false);
    if (active() && !suspended_ && std::isfinite(seconds)) {
        ++commandRevision_;
        const bool retry = !error_.isEmpty();
        error_.clear();
        const auto target = fdu4d_ ? fdu4d_->clampTime(seconds) : sequence_->clampTime(seconds);
        const auto index = fdu4d_ ? std::size_t(fdu4d_->sampleAt(target)) : sequence_->frameAt(target);
        beginSeek(fdu4d_ ? target : sequence_->frames[index].timestampSeconds, index, retry);
        if (retry && !pending_ &&
            (fdu4d_ ? target == displayedTime_ : ((!read_ || read_->prefetch) && index == displayedIndex_))) {
            requestedTime_ = target;
            desiredIndex_ = index;
            present(index, viewport_.content().scene);
            return;
        }
        request(target);
    }
}

void SequencePlayer::step(int delta) {
    setPlaying(false);
    if (!active() || suspended_ || delta == 0) {
        return;
    }
    const auto index = std::clamp(
        std::int64_t(desiredIndex_) + std::int64_t(delta), std::int64_t(0), std::int64_t(frameCount() - 1));
    seek(fdu4d_ ? fdu4d_->sampleTime(int(index)) : sequence_->frames[std::size_t(index)].timestampSeconds);
}

void SequencePlayer::advance(double seconds) {
    if (!playing() || !active() || !std::isfinite(seconds) || seconds < 0) {
        return;
    }
    const double scaled = seconds * playbackRate_;
    const double rangeStart = loopStartTime();
    const double rangeEnd = loopEndTime();
    if (hasLoopRange() && rangeEnd > rangeStart) {
        const double current = std::clamp(requestedTime_, rangeStart, rangeEnd);
        if (!looping_) {
            const double next = scaled >= rangeEnd - current ? rangeEnd : current + scaled;
            request(next);
            if (requestedTime_ >= rangeEnd) {
                setPlaying(false);
            }
            return;
        }
        const double duration = rangeEnd - rangeStart;
        const double delta = std::fmod(scaled, duration);
        const double remaining = rangeEnd - current;
        const double wrapped = delta >= remaining ? rangeStart + (delta - remaining) : current + delta;
        request(wrapped >= rangeEnd ? rangeStart : wrapped);
        return;
    }
    request(fdu4d_ ? fdu4d_->advance(requestedTime_, scaled, looping_)
                   : sequence_->advance(requestedTime_, scaled, looping_));
    if (!looping_ && requestedTime_ >= endTime()) {
        setPlaying(false);
    }
}

void SequencePlayer::request(double seconds) {
    requestedTime_ = seconds;
    desiredIndex_ = fdu4d_ ? std::size_t(fdu4d_->sampleAt(seconds)) : sequence_->frameAt(seconds);
    const bool seekPreview = sequence_ && viewport_.renderSettings().sequencePreview && !playing();
    if (sequence_ && read_ && desiredIndex_ != read_->index &&
        (seekPreview || (read_->prefetch && !pending_ && desiredIndex_ != displayedIndex_))) {
        read_->stop.request_stop();
    }
    dispatch();
    if (pending_ && sequence_ && sequence_->source) {
        prefetchNext();
    }
    Q_EMIT changed();
}

void SequencePlayer::dispatch() {
    if (fdu4d_) {
        dispatchFdu();
        return;
    }
    if (!active() || suspended_ || !error_.isEmpty() || (pending_ && !advancePlyPreview()) || read_ ||
        desiredIndex_ == displayedIndex_) {
        return;
    }
    auto hit = cache_.find(desiredIndex_);
    if (hit == cache_.end() && playing() && sequence_->source) {
        const auto later = cache_.upper_bound(desiredIndex_);
        if (later != cache_.begin()) {
            const auto ready = std::prev(later);
            const bool forward = desiredIndex_ > displayedIndex_;
            if (!forward || ready->first > displayedIndex_) {
                hit = ready;
            }
        }
    }
    ++cacheLookups_;
    if (hit != cache_.end()) {
        ++cacheHits_;
        hit->second.used = ++useSerial_;
        present(hit->first, hit->second.scene);
        return;
    }
    makeReadHeadroom();
    if (!queueRead(desiredIndex_, false)) {
        fail("Sequence IO queue is busy or stopped; seek again to retry");
    }
}

bool SequencePlayer::advancePlyPreview() {
    if (!viewport_.renderSettings().sequencePreview || pending_->index == desiredIndex_ ||
        (playing() && !pending_->visible)) {
        return false;
    }
    ++supersededPreviewFrames_;
    restorePendingFrame();
    return true;
}

void SequencePlayer::dispatchFdu() {
    if (suspended_ || !error_.isEmpty()) {
        return;
    }
    if (pending_) {
        const bool preview = viewport_.renderSettings().gpuPreviewBytes != 0;
        // Playback keeps one frame in flight until it produces pixels, even if the timer runs ahead.
        if (!preview || pending_->time == requestedTime_ || (playing() && !pending_->visible)) {
            return;
        }
    }
    if (fdu4d_->pageSource && !dispatchFduPages()) {
        return;
    }
    if (pending_ || requestedTime_ != displayedTime_) {
        present(desiredIndex_, {}, fdu4d_);
    }
}

const std::vector<std::size_t>& SequencePlayer::selectedFduPages() {
    const auto time = FduPageSource::selectionTime(requestedTime_);
    if (fduSelectionTime_ != time) {
        fduSelectionTime_ = time;
        fduSelectedPages_ = fdu4d_->pageSource->pagesAt(time, viewport_.renderSettings().gpuPreviewBytes);
    }
    return fduSelectedPages_;
}

bool SequencePlayer::dispatchFduPages() {
    const auto& pages = selectedFduPages();
    if (pages.empty()) {
        if (read_) {
            read_->stop.request_stop();
        }
        restorePendingFrame();
        fail("GPU preview budget cannot hold an FDU page");
        return false;
    }
    const bool alreadyResident = pages == fdu4d_->sourcePages;
    const bool pastPrefetchWindow = fduPrefetchAttemptedFor_ != fduSelectionTime_;
    if (read_ && read_->pages != pages &&
        (!playing() || (read_->prefetch && (!alreadyResident || pastPrefetchWindow)))) {
        read_->stop.request_stop();
    }
    if (alreadyResident) {
        if (pastPrefetchWindow) {
            prefetchedFdu_.reset();
        }
        prefetchFduPages();
        return true;
    }
    if (prefetchedFdu_ && prefetchedFdu_->sourcePages == pages) {
        ++fduPageRequests_;
        ++fduPrefetchHits_;
        present(desiredIndex_, {}, std::exchange(prefetchedFdu_, {}));
    } else if (!read_) {
        prefetchedFdu_.reset();
        if (pending_ && !playing()) {
            ++supersededPreviewFrames_;
            restorePendingFrame();
        }
        ++fduPageRequests_;
        if (!requestFduPages(pages, false)) {
            fail("FDU page IO queue is busy or stopped; seek again to retry");
        }
    }
    return false;
}

void SequencePlayer::prefetchFduPages() {
    if (!playing() || read_ || prefetchedFdu_ || fduPrefetchAttemptedFor_ == fduSelectionTime_) {
        return;
    }
    fduPrefetchAttemptedFor_ = fduSelectionTime_;
    auto next = *fduSelectionTime_ + FduPageSource::selectionIntervalSeconds;
    if (next > loopEndTime()) {
        if (!looping_) {
            return;
        }
        next = loopStartTime();
    }
    const auto& source = *fdu4d_->pageSource;
    auto pages = source.pagesAt(next, viewport_.renderSettings().gpuPreviewBytes);
    const auto bytes = pages.size() * source.maxDecodedBytesPerPage;
    if (!pages.empty() && pages != fduSelectedPages_ && bytes <= loader_.limits().sequenceCacheBytes &&
        bytes <= loader_.residentAvailableBytes()) {
        requestFduPages(std::move(pages), true);
    }
}

void SequencePlayer::previewBudgetChanged() {
    if (fdu4d_ && fdu4d_->pageSource && !suspended_) {
        if (read_) {
            read_->stop.request_stop();
        }
        prefetchedFdu_.reset();
        fduSelectionTime_.reset();
        fduPrefetchAttemptedFor_.reset();
        restorePendingFrame();
        if (error_.startsWith("GPU preview budget cannot hold")) {
            error_.clear();
        }
        dispatchFdu();
    }
}

bool SequencePlayer::requestFduPages(std::vector<std::size_t> pages, bool prefetch) {
    const auto generation = generation_;
    const QPointer<SequencePlayer> receiver(this);
    read_ = PendingRead{desiredIndex_, prefetch, {}, std::move(pages)};
    const auto accepted = loader_.loadFduPages(
        fdu4d_->pageSource,
        read_->pages,
        [receiver, generation](SceneLoadResult result) {
            if (receiver) {
                receiver->finishFduRead(generation, std::move(result));
            }
        },
        read_->stop.get_token());
    if (!accepted) {
        read_.reset();
    }
    return accepted;
}

void SequencePlayer::finishFduRead(std::uint64_t generation, SceneLoadResult result) {
    auto read = std::exchange(read_, std::nullopt);
    if (generation != generation_ || read->stop.stop_requested()) {
        if (generation == generation_ && read->prefetch) {
            ++fduPrefetchCancellations_;
        }
        result = {};
        dispatch();
        return;
    }
    ++frameReads_;
    addLoadTimings(result.timings);
    const bool current = read->pages == selectedFduPages();
    if (read->prefetch && result.fdu4d) {
        ++fduPrefetchReads_;
        fduPrefetchReadMs_.add(result.timings.readMs);
        if (current) {
            ++fduPageRequests_;
            ++fduPrefetchInFlightHits_;
        } else if (playing() && fduPrefetchAttemptedFor_ == fduSelectionTime_) {
            prefetchedFdu_ = std::move(result.fdu4d);
        }
    }
    if (!current || (read->prefetch && !result.fdu4d)) {
        result = {};
        dispatch();
        return;
    }
    if (!result.fdu4d) {
        restorePendingFrame();
        fail(QString::fromStdString(result.error));
        Q_EMIT frameRequested();
        return;
    }
    if (playing() && pending_ && !pending_->visible) {
        prefetchedFdu_ = std::move(result.fdu4d);
        dispatch();
        return;
    }
    present(desiredIndex_, {}, std::move(result.fdu4d));
}

void SequencePlayer::prefetchNext() {
    if (!sequence_ || !playing() || suspended_ || read_ || !error_.isEmpty()) {
        return;
    }
    if (!sequence_->source && (pending_ || cacheBytes_ >= loader_.limits().sequenceCacheBytes)) {
        return;
    }
    const auto current = pending_ ? pending_->index : displayedIndex_;
    auto next = pending_ ? std::max(current + 1, desiredIndex_) : current + 1;
    if (!pending_ && desiredIndex_ != current) {
        return;
    }
    const auto rangeEndIndex =
        hasLoopRange() ? sequence_->frameAt(loopEndTime()) : sequence_->frames.size() - 1;
    if (next > rangeEndIndex && looping_) {
        next = hasLoopRange() ? sequence_->frameAt(loopStartTime()) : 0;
    }
    if (next < sequence_->frames.size() && !cache_.contains(next)) {
        if (sequence_->source) {
            makeReadHeadroom();
        }
        queueRead(next, true);
    }
}

bool SequencePlayer::queueRead(std::size_t index, bool prefetch) {
    const auto generation = generation_;
    const QPointer<SequencePlayer> receiver(this);
    read_ = PendingRead{index, prefetch, {}, {}};
    const auto accepted = loader_.loadFrame(
        sequence_,
        index,
        [receiver, generation](SceneLoadResult result) {
            if (receiver) {
                receiver->finishRead(generation, std::move(result));
            }
        },
        read_->stop.get_token());
    if (!accepted) {
        read_.reset();
    }
    return accepted;
}

void SequencePlayer::makeReadHeadroom() {
    const auto& limits = loader_.limits();
    const auto headroom = std::min(limits.decodedBytes, limits.residentBytes / 2);
    while (loader_.residentAvailableBytes() < headroom && evictOldestUnused()) {
    }
}

void SequencePlayer::trimCache(std::size_t bytes) {
    if (fduCacheBytes() > bytes) {
        prefetchedFdu_.reset();
    }
    if (fdu4d_ && fdu4d_->pageSource && read_ && read_->prefetch &&
        read_->pages.size() * fdu4d_->pageSource->maxDecodedBytesPerPage > bytes) {
        read_->stop.request_stop();
    }
    while (cacheBytes_ > bytes && evictOldestUnused()) {
    }
}

std::size_t SequencePlayer::discardableCacheBytes() const {
    std::size_t bytes = 0;
    for (const auto& [index, cached] : cache_) {
        if (index != displayedIndex_ && cached.scene.use_count() == 1) {
            bytes += cached.scene->memory.bytes();
        }
    }
    return bytes + fduCacheBytes();
}

std::size_t SequencePlayer::fduCacheBytes() const {
    return prefetchedFdu_ ? prefetchedFdu_->spatial.memory.bytes() + prefetchedFdu_->temporalMemory.bytes()
                          : 0;
}

bool SequencePlayer::evictOldestUnused() {
    auto oldest = cache_.end();
    for (auto candidate = cache_.begin(); candidate != cache_.end(); ++candidate) {
        if (candidate->first != displayedIndex_ &&
            (oldest == cache_.end() || candidate->second.used < oldest->second.used)) {
            oldest = candidate;
        }
    }
    if (oldest == cache_.end()) {
        return false;
    }
    evict(oldest);
    return true;
}

void SequencePlayer::finishRead(std::uint64_t generation, SceneLoadResult result) {
    auto read = std::exchange(read_, std::nullopt);
    if (generation != generation_ || read->stop.stop_requested()) {
        result = {};
        dispatch();
        return;
    }
    const auto index = read->index;
    ++frameReads_;
    addLoadTimings(result.timings);
    if (result.scene && sequence_->trackedGaussians &&
        result.scene->sourceCount() != sequence_->trackedGaussians) {
        result.scene.reset();
        result.error = "Tracked frame does not match the declared source Gaussian count";
    }
    if (read->prefetch && (pending_ || desiredIndex_ != index || displayedIndex_ == index)) {
        finishPrefetch(index, std::move(result));
        return;
    }
    if (!result.scene) {
        fail(result.fdu4d ? "PLY Sequence requires static frames" : QString::fromStdString(result.error));
    } else if (result.scene->memory.bytes() > loader_.limits().sequenceCacheBytes) {
        fail("Sequence frame exceeds the configured cache budget");
    } else {
        // Complete this accepted frame before servicing a newer seek target.
        present(index, std::move(result.scene));
    }
}

void SequencePlayer::finishPrefetch(std::size_t index, SceneLoadResult result) {
    const bool stillUseful = pending_ ? index > pending_->index && index >= desiredIndex_
                                      : index == displayedIndex_ + 1 && desiredIndex_ == displayedIndex_;
    const auto capacity = loader_.limits().sequenceCacheBytes;
    const auto limit = sequence_->source ? capacity : capacity - cacheBytes_;
    if (playing() && (sequence_->source || stillUseful) && result.scene &&
        result.scene->memory.bytes() <= limit) {
        cache(index, std::move(result.scene));
        ++prefetchedFrames_;
    }
    result.scene.reset();
    result.fdu4d.reset();
    dispatch();
}

void SequencePlayer::present(std::size_t index,
                             std::shared_ptr<const StaticScene> scene,
                             std::shared_ptr<const Fdu4dScene> fduPages) {
    PendingFrame pending{};
    pending.index = index;
    pending.time = fdu4d_ ? requestedTime_ : sequence_->frames[index].timestampSeconds;
    pending.previous = confirmedContent();
    const auto previousVersion = viewport_.sceneVersion();
    if (fdu4d_) {
        if (pending_) {
            ++supersededPreviewFrames_;
        }
        viewport_.setFduPages(fduPages ? std::move(fduPages) : fdu4d_, pending.time);
    } else {
        viewport_.setSequenceFrame(std::move(scene), pending.time, sequence_->trackedGaussians != 0);
    }
    // Retrying unchanged content must bypass the renderer's failed-version guard.
    if (viewport_.sceneVersion() == previousVersion) {
        viewport_.restoreContent(viewport_.content());
    }
    pending.version = viewport_.sceneVersion();
    pending_ = std::move(pending);
    associateSeek();
    Q_EMIT changed();
    Q_EMIT frameRequested();
    if (!fdu4d_) {
        prefetchNext();
    }
}

void SequencePlayer::cache(std::size_t index, std::shared_ptr<const StaticScene> scene) {
    if (cache_.contains(index)) {
        cache_[index].used = ++useSerial_;
        return;
    }
    const auto bytes = scene->memory.bytes();
    const auto limit = loader_.limits().sequenceCacheBytes;
    if (bytes > limit) {
        return;
    }
    while (!cache_.empty() && cacheBytes_ > limit - bytes) {
        if (evictOldestUnused()) {
            continue;
        }
        const auto oldest =
            std::min_element(cache_.begin(), cache_.end(), [](const auto& first, const auto& second) {
                return first.second.used < second.second.used;
            });
        evict(oldest);
    }
    cache_[index] = {std::move(scene), ++useSerial_};
    cacheBytes_ += bytes;
    rebuildCachedRanges();
}

int SequencePlayer::frameIndexAt(double seconds) const {
    if (!active() || !std::isfinite(seconds)) {
        return -1;
    }
    if (fdu4d_) {
        return int(fdu4d_->sampleAt(fdu4d_->clampTime(seconds)));
    }
    return int(sequence_->frameAt(sequence_->clampTime(seconds)));
}

void SequencePlayer::rebuildCachedRanges() {
    cachedRanges_.clear();
    if (!sequence_ || sequence_->frames.empty() || cache_.empty()) {
        return;
    }
    const double start = startTime();
    const double span = endTime() - start;
    if (!(span > 0.) || !std::isfinite(span)) {
        cachedRanges_.append(QVariantMap{{"start", 0.}, {"end", 1.}});
        return;
    }
    const auto& frames = sequence_->frames;
    auto it = cache_.begin();
    while (it != cache_.end()) {
        const std::size_t first = it->first;
        std::size_t last = first;
        ++it;
        while (it != cache_.end() && it->first == last + 1) {
            last = it->first;
            ++it;
        }
        const double rangeStart = std::clamp((frames[first].timestampSeconds - start) / span, 0., 1.);
        const double endTimeValue = last + 1 < frames.size() ? frames[last + 1].timestampSeconds : endTime();
        const double rangeEnd = std::clamp((endTimeValue - start) / span, rangeStart, 1.);
        cachedRanges_.append(QVariantMap{{"start", rangeStart}, {"end", rangeEnd}});
    }
}

SequencePlayer::FrameAcceptance SequencePlayer::acceptFrame(const FrameStats& frame, const QString& error) {
    if (!active() || suspended_) {
        return FrameAcceptance::NotHandled;
    }
    if (!pending_) {
        if (!error.isEmpty() && frame.sceneVersion == viewport_.sceneVersion()) {
            fail(error);
            return FrameAcceptance::FailedConsumed;
        }
        return FrameAcceptance::NotHandled;
    }
    if (frame.sceneVersion != pending_->version) {
        return FrameAcceptance::NotHandled;
    }
    if (!error.isEmpty()) {
        restorePendingFrame();
        fail(error);
        Q_EMIT frameRequested();
        return FrameAcceptance::FailedConsumed;
    }
    observeSeek(frame);
    if ((frame.limitedGpuPreview || acceptsPartialFrames()) && frame.refining && frame.submittedGaussians &&
        !pending_->visible) {
        pending_->visible = true;
        commitDisplayedFrame();
        pending_->previous = viewport_.content();
        Q_EMIT changed();
        dispatch();
        return FrameAcceptance::Committed;
    }
    if (!frame.gaussianCount || frame.refining) {
        return FrameAcceptance::NotHandled;
    }
    commitDisplayedFrame();
    pending_.reset();
    Q_EMIT changed();
    dispatch();
    prefetchNext();
    return FrameAcceptance::Committed;
}

bool SequencePlayer::acceptsPartialFrames() const {
    return sequence_ && viewport_.renderSettings().sequencePreview;
}

void SequencePlayer::commitDisplayedFrame() {
    displayedIndex_ = pending_->index;
    if (fdu4d_) {
        displayedTime_ = pending_->time;
        fdu4d_ = viewport_.content().fdu4d;
    } else {
        cache(displayedIndex_, viewport_.content().scene);
    }
}

void SequencePlayer::restorePendingFrame() {
    if (!pending_) {
        return;
    }
    if (!pending_->visible) {
        viewport_.restoreContent(pending_->previous, true);
    }
    pending_.reset();
}

void SequencePlayer::fail(QString error) {
    if (seek_) {
        ++failedSeeks_;
        seek_.reset();
    }
    timer_.stop();
    error_ = std::move(error);
    desiredIndex_ = displayedIndex_;
    requestedTime_ = frameTime();
    Q_EMIT changed();
}

void SequencePlayer::evict(std::map<std::size_t, CacheEntry>::iterator entry) {
    cacheBytes_ -= entry->second.scene->memory.bytes();
    cache_.erase(entry);
    ++cacheEvictions_;
    rebuildCachedRanges();
}

void SequencePlayer::beginSeek(double time, std::size_t index, bool retry) {
    ++seekRequests_;
    ++requestSerial_;
    if (seek_) {
        ++supersededSeeks_;
    }
    seek_.reset();
    if (!retry && !pending_ && (!read_ || read_->prefetch || fdu4d_ || acceptsPartialFrames()) &&
        index == displayedIndex_ && (!fdu4d_ || time == displayedTime_)) {
        ++noOpSeeks_;
        return;
    }
    seek_ = SeekRequest{requestSerial_, index, time, 0, now_(), {}};
    associateSeek();
}

void SequencePlayer::associateSeek() {
    if (seek_ && pending_ && seek_->index == pending_->index && seek_->time == pending_->time) {
        seek_->version = pending_->version;
    }
}

void SequencePlayer::observeSeek(const FrameStats& frame) {
    if (!seek_ || !seek_->version || frame.sceneVersion != seek_->version || !frame.gaussianCount ||
        ((frame.limitedGpuPreview || acceptsPartialFrames()) && !frame.submittedGaussians)) {
        return;
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(now_() - seek_->started).count();
    if (!seek_->firstVisibleMs) {
        seek_->firstVisibleMs = elapsed;
        if (frame.limitedGpuPreview || acceptsPartialFrames()) {
            previewFirstVisibleMs_.add(elapsed);
        }
    }
    if (!frame.refining) {
        firstVisibleMs_.add(seek_->firstVisibleMs);
        targetReadyMs_.add(elapsed);
        lastCompletedSeek_ = {{"requestId", qulonglong(seek_->id)},
                              {"frameIndex", qulonglong(seek_->index)},
                              {"timestampSeconds", seek_->time},
                              {"sceneVersion", qulonglong(frame.sceneVersion)},
                              {"firstVisibleMs", *seek_->firstVisibleMs},
                              {"targetReadyMs", elapsed},
                              {"limitedGpuPreview", frame.limitedGpuPreview},
                              {"reducedPlyPreview", frame.reducedPlyPreview}};
        seek_.reset();
    }
}

void SequencePlayer::cancelSeek() {
    if (seek_) {
        ++cancelledSeeks_;
        seek_.reset();
    }
}

void SequencePlayer::addLoadTimings(const SceneLoadTimings& timings) {
    loadMetrics_.try_emplace("workerQueueMs").first->second.add(timings.workerQueueMs);
    loadMetrics_.try_emplace("readMs").first->second.add(timings.readMs);
    loadMetrics_.try_emplace("decodeMs").first->second.add(timings.decodeMs);
    loadMetrics_.try_emplace("completionQueueMs").first->second.add(timings.completionQueueMs);
    loadMetrics_.try_emplace("loadTotalMs").first->second.add(timings.totalMs);
}

QVariantMap SequencePlayer::statistics() const {
    const auto metric = [](const RollingMetric& samples) {
        const auto p50 = samples.percentile(.5);
        const auto p95 = samples.percentile(.95);
        return QVariantMap{{"samples", qulonglong(samples.count())},
                           {"p50", p50 ? QVariant(*p50) : QVariant{}},
                           {"p95", p95 ? QVariant(*p95) : QVariant{}}};
    };
    QVariantMap result{{"requestId", qulonglong(requestSerial_)},
                       {"requestVersion", qulonglong(seek_ ? seek_->version : 0)},
                       {"seekRequests", qulonglong(seekRequests_)},
                       {"supersededSeeks", qulonglong(supersededSeeks_)},
                       {"failedSeeks", qulonglong(failedSeeks_)},
                       {"noOpSeeks", qulonglong(noOpSeeks_)},
                       {"cancelledSeeks", qulonglong(cancelledSeeks_)},
                       {"supersededPreviewFrames", qulonglong(supersededPreviewFrames_)},
                       {"lastCompletedSeek", lastCompletedSeek_},
                       {"seekFirstVisibleMs", metric(firstVisibleMs_)},
                       {"previewSeekFirstVisibleMs", metric(previewFirstVisibleMs_)},
                       {"seekTargetReadyMs", metric(targetReadyMs_)}};
    if (sequence_ || (fdu4d_ && fdu4d_->pageSource)) {
        result["residentBytes"] = qulonglong(loader_.residentBytes());
        for (const auto& [name, samples] : loadMetrics_) {
            result[QString::fromStdString(name)] = metric(samples);
        }
    }
    if (fdu4d_ && fdu4d_->pageSource) {
        result["pagedFduReads"] = qulonglong(frameReads_);
        result["residentFduGaussians"] = qulonglong(fdu4d_->count());
        result["fduPageRequests"] = qulonglong(fduPageRequests_);
        result["fduPrefetchHits"] = qulonglong(fduPrefetchHits_);
        result["fduPrefetchInFlightHits"] = qulonglong(fduPrefetchInFlightHits_);
        result["fduPrefetchReads"] = qulonglong(fduPrefetchReads_);
        result["fduPrefetchCancellations"] = qulonglong(fduPrefetchCancellations_);
        result["fduPrefetchReadMs"] = metric(fduPrefetchReadMs_);
        result["cacheBytes"] = qulonglong(fduCacheBytes());
        result["cacheCapacityBytes"] = qulonglong(loader_.limits().sequenceCacheBytes);
        result["cacheHits"] = qulonglong(fduPrefetchHits_);
        result["cacheLookups"] = qulonglong(fduPageRequests_);
    }
    if (sequence_) {
        result["prefetchedFrames"] = qulonglong(prefetchedFrames_);
        result["cacheBytes"] = qulonglong(cacheBytes_);
        result["cacheCapacityBytes"] = qulonglong(loader_.limits().sequenceCacheBytes);
        result["cacheHits"] = qulonglong(cacheHits_);
        result["cacheLookups"] = qulonglong(cacheLookups_);
        result["cacheEvictions"] = qulonglong(cacheEvictions_);
        result["cacheHitRatio"] =
            cacheLookups_ ? QVariant(double(cacheHits_) / double(cacheLookups_)) : QVariant{};
    }
    return result;
}
}
