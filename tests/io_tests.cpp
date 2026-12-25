#include <io_executor.hpp>
#include <gui_executor.hpp>
#include <asset_reader.hpp>
#include <orbelio/core/model_decoder.hpp>
#include <orbelio/core/scene_loader.hpp>
#include "fdu_fixture.hpp"
#include <QCoreApplication>
#include <QThread>
#include <atomic>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QSemaphore>
#include <QScopeGuard>
#include <deque>
#include <QDir>
#include <QDataStream>

namespace {
constexpr std::size_t maxQueuedTasks = 4;
constexpr std::size_t ioByteBudget = 8192;
constexpr std::size_t taskReservationBytes = 4096;
constexpr std::size_t fullBudgetReservationBytes = ioByteBudget;
constexpr std::size_t overflowReservationBytes = 1;
constexpr int postedTasks = 20;

void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

void post(orbelio::QtIoExecutor& io, std::function<void()> task, std::size_t bytes, const char* message) {
    require(io.tryPost(std::move(task), bytes), message);
}

void recordWorkerThread(std::set<Qt::HANDLE>& threads, std::mutex& mutex, std::atomic_int& completed) {
    std::lock_guard lock(mutex);
    threads.insert(QThread::currentThreadId());
    ++completed;
}

void checkSingleWorkerReuse(orbelio::QtIoExecutor& io) {
    std::atomic_int completed{0};
    std::set<Qt::HANDLE> threads;
    std::mutex mutex;
    for (int i = 0; i < postedTasks; ++i) {
        post(
            io,
            [&] { recordWorkerThread(threads, mutex, completed); },
            taskReservationBytes,
            "Valid task rejected");
        io.drain();
    }
    require(completed == postedTasks, "Tasks did not all run");
    require(threads.size() == 1, "IO must reuse exactly one worker");
    require(*threads.begin() != QThread::currentThreadId(), "IO unexpectedly ran on GUI thread");
}

// The gating task holds the whole byte budget, so the next reservation cannot be admitted.
void checkBackpressure(orbelio::QtIoExecutor& io) {
    std::promise<void> entered;
    std::promise<void> unblock;
    auto gate = unblock.get_future().share();
    post(
        io,
        [&] {
            entered.set_value();
            gate.wait();
        },
        fullBudgetReservationBytes,
        "Blocking test task rejected");
    entered.get_future().wait();
    const bool overBudget = io.tryPost([] {}, overflowReservationBytes);
    unblock.set_value();
    io.drain();
    require(!overBudget, "Byte budget did not apply backpressure");
}

void checkExceptionAccounting(orbelio::QtIoExecutor& io) {
    post(
        io,
        [] { throw std::runtime_error("intentional test failure"); },
        taskReservationBytes,
        "Exception task rejected");
    io.drain();
    require(io.pendingTasks() == 0, "Exception leaked pending task accounting");
}

void checkStopRejects(orbelio::QtIoExecutor& io) {
    io.stop();
    require(!io.tryPost([] {}), "Stopped executor accepted a task");
}

class ManualCompletions final : public orbelio::IExecutor {
public:
    std::deque<Task> tasks;

    bool tryPost(Task task, std::size_t) override {
        tasks.push_back(std::move(task));
        return true;
    }
};

QByteArray tinyGaussian() {
    QByteArray result;
    QDataStream stream(&result, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
    for (const auto value : {0.f, 0.f, 0.f, 1.f, 1.f, 1.f}) {
        stream << value;
    }
    stream.writeRawData("\xff\xff\xff\xff\xff\x80\x80\x80", 8);
    return result;
}

void checkQueuedSceneReadsKeepSeparateMemoryBudgets(orbelio::QtIoExecutor& io) {
    constexpr std::size_t residentBudget = 100;
    QTemporaryFile asset(QDir::tempPath() + "/orbelio-io-XXXXXX.splat");
    require(asset.open() && asset.write(tinyGaussian()) == tinyGaussian().size(),
            "Could not write IO fixture");
    asset.close();
    orbelio::QtAssetReader reader;
    orbelio::BytePool pool(ioByteBudget);
    ManualCompletions completions;
    orbelio::ModelLimits limits{};
    limits.inputBytes = ioByteBudget;
    limits.residentBytes = residentBudget;
    orbelio::SceneLoader loader(io, completions, reader, pool, limits);
    std::vector<orbelio::SceneLoadResult> results;
    QSemaphore gate;
    const auto unblock = qScopeGuard([&] {
        gate.release();
        io.drain();
    });
    post(io, [&] { gate.acquire(); }, 0, "Could not hold IO worker");
    const auto path = asset.fileName().toUtf8().toStdString();
    const auto completion = [&](auto result) { results.push_back(std::move(result)); };
    const bool first = loader.load(path, completion);
    const bool second = loader.load(path, completion);
    gate.release();
    io.drain();
    require(first && second, "A queued read reserved the whole future input budget and rejected replacement");
    require(completions.tasks.size() == 2 && loader.residentBytes() <= residentBudget &&
                pool.stats().activeBytes == 0 && pool.stats().peakBytes <= ioByteBudget,
            "Queued reads exceeded resident/input budgets or retained an input lease");
    for (auto& task : completions.tasks) {
        task();
    }
    require(results.size() == 2, "Queued reads did not both complete");
    if (!results[0].scene || results[1].scene || results[1].error.empty()) {
        throw std::runtime_error("Queued results violated resident budget: first=" + results[0].error +
                                 "; second=" + results[1].error);
    }
    completions.tasks.clear();
    results.clear();
    require(loader.residentBytes() == 0, "Consumed queued results retained resident memory");
}

void checkStreamedFduScene(orbelio::QtIoExecutor& io) {
    constexpr std::size_t count = 130;
    constexpr std::size_t headerBytes = 64;
    auto bytes = fdu_fixture::model();
    const auto row = bytes.substr(headerBytes);
    bytes.resize(headerBytes);
    std::string encodedCount;
    fdu_fixture::append(encodedCount, std::uint64_t(count));
    bytes.replace(16, encodedCount.size(), encodedCount);
    for (std::size_t i = 0; i < count; ++i) {
        bytes += row;
    }

    QTemporaryFile asset(QDir::tempPath() + "/orbelio-io-XXXXXX.FDU4D");
    require(asset.open() && asset.write(bytes.data(), bytes.size()) == qsizetype(bytes.size()),
            "Could not write streamed FDU fixture");
    asset.close();
    orbelio::QtAssetReader reader;
    orbelio::BytePool pool(ioByteBudget);
    ManualCompletions completions;
    orbelio::ModelLimits limits{};
    limits.inputBytes = ioByteBudget;
    orbelio::SceneLoader loader(io, completions, reader, pool, limits);
    auto load = [&] {
        orbelio::SceneLoadResult result;
        require(loader.load(asset.fileName().toUtf8().toStdString(),
                            [&](auto loaded) { result = std::move(loaded); }),
                "Could not queue streamed model");
        io.drain();
        require(completions.tasks.size() == 1, "Missing streamed model completion");
        completions.tasks.front()();
        completions.tasks.clear();
        return result;
    };
    auto result = load();
    require(bytes.size() > ioByteBudget && result.fdu4d && result.fdu4d->count() == count &&
                result.fdu4d->times.back() == .25f && pool.stats().peakBytes == ioByteBudget &&
                pool.stats().activeBytes == 0 && pool.stats().allocations == 1,
            "FDU file did not decode completely through one reused input block");
    result.fdu4d.reset();

    QFile corrupt(asset.fileName());
    std::string invalid;
    fdu_fixture::append(invalid, std::numeric_limits<float>::quiet_NaN());
    require(corrupt.open(QIODevice::ReadWrite) && corrupt.seek(corrupt.size() - qsizetype(invalid.size())) &&
                corrupt.write(invalid.data(), invalid.size()) == qsizetype(invalid.size()),
            "Could not corrupt the last streamed record");
    corrupt.close();
    result = load();
    require(!result.fdu4d && !result.error.empty() && !loader.residentBytes() && !pool.stats().activeBytes,
            "Failed streamed decode retained a scene or input lease");
}

void checkFduPageReload(orbelio::QtIoExecutor& io) {
    const auto bytes = fdu_fixture::pagedModel();
    const auto size = qsizetype(bytes.size());
    QTemporaryFile asset(QDir::tempPath() + "/orbelio-paged-XXXXXX.fdu4d");
    require(asset.open() && asset.write(bytes.data(), size) == size, "Could not write paged FDU fixture");
    asset.close();
    orbelio::QtAssetReader reader;
    orbelio::BytePool pool(ioByteBudget);
    ManualCompletions completions;
    orbelio::ModelLimits limits{};
    limits.inputBytes = ioByteBudget;
    limits.decodedBytes = 6 * limits.mebibyte;
    limits.residentBytes = 18 * limits.mebibyte;
    limits.gpuPreviewBytes = 5 * limits.mebibyte;
    orbelio::SceneLoader loader(io, completions, reader, pool, limits);
    auto load = [&](auto enqueue) {
        orbelio::SceneLoadResult result;
        require(enqueue([&](auto loaded) { result = std::move(loaded); }), "Could not queue FDU pages");
        io.drain();
        require(completions.tasks.size() == 1, "Missing FDU page completion");
        completions.tasks.front()();
        completions.tasks.clear();
        return result;
    };
    auto first = load([&](auto done) { return loader.load(asset.fileName().toStdString(), done); });
    require(first.fdu4d && first.fdu4d->pageSource && first.fdu4d->sourcePages == std::vector{0uz} &&
                first.fdu4d->spatial.positions.back() == 0.f && first.fdu4d->spatial.positions.front() == 1.f,
            "The initial FDU decode did not select the first page");
    const auto reload = [&](auto done) {
        return loader.loadFduPages(first.fdu4d->pageSource, first.fdu4d->pageSource->pagesAt(1.), done);
    };
    auto last = load(reload);
    require(last.fdu4d && last.fdu4d->sourcePages == std::vector{1uz} &&
                last.fdu4d->sourceCount() == 2 * last.fdu4d->count() &&
                last.fdu4d->spatial.positions.front() == 2.f,
            "A seek did not read the second FDU page at its file offset");
    QFile file(asset.fileName());
    require(file.open(QIODevice::ReadWrite) && file.resize(file.size() - 1), "Could not truncate paged FDU");
    file.close();
    const auto failed = load(reload);
    require(!failed.fdu4d && failed.error.find("source changed") != std::string::npos &&
                loader.residentPeakBytes() <= limits.residentBytes &&
                pool.stats().peakBytes <= limits.inputBytes,
            "Changed FDU file was accepted or paging exceeded the CPU or input cap");
    first = {};
    last = {};
    require(!loader.residentBytes() && !pool.stats().activeBytes, "FDU pages retained CPU allocations");
}

QByteArray binaryPly(int count, QDataStream::ByteOrder order) {
    const auto* encoding = order == QDataStream::LittleEndian ? "binary_little_endian" : "binary_big_endian";
    QByteArray bytes =
        QByteArray("ply\nformat ") + encoding + " 1.0\nelement vertex " + QByteArray::number(count) + "\n";
    for (const auto* name : {"x",
                             "y",
                             "z",
                             "rot_0",
                             "rot_1",
                             "rot_2",
                             "rot_3",
                             "scale_0",
                             "scale_1",
                             "scale_2",
                             "opacity",
                             "f_dc_0",
                             "f_dc_1",
                             "f_dc_2"}) {
        bytes += QByteArray("property float ") + name + "\n";
    }
    bytes += "end_header\n";
    QDataStream stream(&bytes, QIODevice::Append);
    stream.setByteOrder(order);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
    for (int i = 0; i < count; ++i) {
        for (const auto value :
             {float(i), 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, -2.f, -2.f, -2.f, 2.f, 0.f, 0.f, 0.f}) {
            stream << value;
        }
    }
    return bytes;
}

void writeFixture(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
            "Could not write PLY fixture");
}

void checkStreamedPlySequence(orbelio::QtIoExecutor& io) {
    constexpr std::size_t inputBytes = 4096;
    QTemporaryDir dir;
    require(dir.isValid(), "Could not create PLY fixture directory");
    writeFixture(dir.filePath("first.ply"), binaryPly(80, QDataStream::LittleEndian));
    auto second = binaryPly(125, QDataStream::BigEndian);
    writeFixture(dir.filePath("next.ply"), second);
    writeFixture(
        dir.filePath("scene.gsseq"),
        R"({"schema":"orbelio.ply-sequence","version":1,"endTimeSeconds":2,"frames":[{"path":"first.ply","timestampSeconds":0},{"path":"next.ply","timestampSeconds":1}]})");

    orbelio::QtAssetReader reader;
    orbelio::BytePool pool(inputBytes);
    ManualCompletions completions;
    orbelio::ModelLimits limits{};
    limits.inputBytes = inputBytes;
    orbelio::SceneLoader loader(io, completions, reader, pool, limits);
    auto load = [&](const std::string& path) {
        orbelio::SceneLoadResult result;
        require(loader.load(path, [&](auto loaded) { result = std::move(loaded); }), "Could not queue PLY");
        io.drain();
        require(completions.tasks.size() == 1, "Missing PLY completion");
        completions.tasks.front()();
        completions.tasks.clear();
        return result;
    };
    auto first = load(dir.filePath("scene.gsseq").toUtf8().toStdString());
    if (!first.error.empty()) {
        throw std::runtime_error(first.error);
    }
    require(first.sequence && first.scene && first.scene->count() == 80 && first.scene->positions[237] == 79,
            "Manifest did not stream the first binary PLY through the input budget");
    const auto next = first.sequence->frames[1].asset;
    auto frame = load(next);
    require(frame.scene && frame.scene->count() == 125 && frame.scene->positions[372] == 124 &&
                pool.stats().peakBytes <= inputBytes && !pool.stats().activeBytes,
            "Later frame failed across block boundaries or exceeded the input budget");
    frame.scene.reset();
    second.chop(1);
    writeFixture(dir.filePath("next.ply"), second);
    const auto truncated = load(next);
    require(!truncated.scene && !truncated.error.empty() && !pool.stats().activeBytes,
            "Truncated frame retained input or published partial content");
    first = {};
    require(!loader.residentBytes(), "PLY results retained resident memory");
}

void checkSplatDequantization() {
    const auto valid = tinyGaussian();
    const auto scene = orbelio::decodeModel(
        std::as_bytes(std::span(valid.data(), std::size_t(valid.size()))), "unit.splat", {});
    require(scene.count() == 1 && std::abs(scene.rotations[0] - 1.f) < 1e-6f &&
                std::abs(scene.rotations[1]) < 1e-6f && std::abs(scene.rotations[2]) < 1e-6f &&
                std::abs(scene.rotations[3]) < 1e-6f,
            "SPLAT identity quaternion did not dequantize around 128");
    QByteArray zeroQuat = valid;
    zeroQuat[28] = char(0x80);
    zeroQuat[29] = char(0x80);
    zeroQuat[30] = char(0x80);
    zeroQuat[31] = char(0x80);
    bool rejected = false;
    try {
        (void)orbelio::decodeModel(
            std::as_bytes(std::span(zeroQuat.data(), std::size_t(zeroQuat.size()))), "zero.splat", {});
    } catch (const std::exception&) {
        rejected = true;
    }
    require(rejected, "SPLAT all-zero quaternion (128,128,128,128) was not rejected");
}

void checkIoExecutorLifetimeAndValidation(orbelio::QtIoExecutor& io) {
    bool rejectedZero = false;
    try {
        orbelio::QtIoExecutor invalid(1, 1024, 0);
    } catch (const std::invalid_argument&) {
        rejectedZero = true;
    }
    require(rejectedZero, "QtIoExecutor accepted non-positive workerCount");

    auto resource = std::make_shared<int>(42);
    std::weak_ptr<int> weak = resource;
    post(
        io,
        [held = std::move(resource)] { (void)*held; },
        taskReservationBytes,
        "Lifetime test task rejected");
    io.drain();
    require(weak.expired(), "Task captured resource outlived QtIoExecutor::drain()");
}

void checkGuiExecutorExceptionIsolation() {
    orbelio::QtGuiExecutor gui;
    require(!gui.tryPost({}), "QtGuiExecutor accepted empty task");
    bool ranAfter = false;
    require(gui.tryPost([] { throw std::runtime_error("intentional gui test error"); }),
            "QtGuiExecutor rejected throwing task");
    require(gui.tryPost([&] { ranAfter = true; }), "QtGuiExecutor rejected follow-up task");
    QCoreApplication::processEvents();
    require(ranAfter, "Exception in QtGuiExecutor prevented subsequent completions");
}

void checkAssetReaderSafety() {
    QTemporaryDir dir;
    require(dir.isValid(), "Could not create asset reader test dir");
    const auto modelPath = dir.filePath("model.json");
    writeFixture(modelPath, "{}");
    require(QDir(dir.path()).mkdir("subdir"), "Could not create test subdir");

    const auto previousName = QThread::currentThread()->objectName();
    QThread::currentThread()->setObjectName("Test.Thread");
    const auto restoreName = qScopeGuard([&] { QThread::currentThread()->setObjectName(previousName); });
    orbelio::QtAssetReader reader;
    orbelio::BytePool pool(ioByteBudget);
    const auto stream = reader.openStream(modelPath.toUtf8().toStdString());
    require(stream && QThread::currentThread()->objectName() == "Test.Thread",
            "QtAssetReader::openStream mutated calling thread name");

    auto expectRelatedFail = [&](std::string_view relative, const char* reason) {
        bool failed = false;
        try {
            (void)reader.readRelated(modelPath.toUtf8().toStdString(), relative, pool, ioByteBudget);
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed, reason);
    };
    expectRelatedFail(std::string_view("a\0b.webp", 8), "readRelated allowed embedded NUL");
    expectRelatedFail("subdir", "readRelated allowed opening a directory");
    expectRelatedFail("../escape.webp", "readRelated allowed parent traversal");
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        orbelio::QtIoExecutor io(maxQueuedTasks, ioByteBudget);
        checkSingleWorkerReuse(io);
        checkBackpressure(io);
        checkExceptionAccounting(io);
        checkIoExecutorLifetimeAndValidation(io);
        checkGuiExecutorExceptionIsolation();
        checkAssetReaderSafety();
        checkSplatDequantization();
        checkQueuedSceneReadsKeepSeparateMemoryBudgets(io);
        checkStreamedFduScene(io);
        checkFduPageReload(io);
        checkStreamedPlySequence(io);
        checkStopRejects(io);
        std::cout << "Single-worker reuse, backpressure, exception accounting and stop: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
