#include "app_model.hpp"
#include "camera_tools.hpp"
#include "control_server.hpp"
#include "vulkan_host.hpp"
#include "window_close_guard.hpp"
#include "window_placement.hpp"
#include <viewport_item.hpp>
#include <asset_reader.hpp>
#include <gui_executor.hpp>
#include <io_executor.hpp>
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickView>
#include <QScreen>
#include <QThread>
#include <QSettings>
#include <QTimer>
#include <QDebug>
#include <algorithm>
#include <iostream>
#include <limits>
#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#elif defined(Q_OS_UNIX)
#include <unistd.h>
#endif

namespace {
constexpr int preferredWindowWidth = 1200;
constexpr int minimumWindowWidth = 800;
constexpr int preferredWindowHeight = 760;
constexpr int minimumWindowHeight = 500;
constexpr int screenMarginWidth = 80;
constexpr int screenMarginHeight = 100;

struct Options {
    bool validation = false;
    bool instantCamera = false;
    bool localInspection = false;
    bool localCameraControl = false;
    bool localViewportControl = false;
    QString localSceneRoot;
    QString localOutputRoot;
    bool automaticGpuPreview = false;
    std::size_t requestedGpuPreviewBytes = 0;
    orbelio::ModelLimits limits{};
    orbelio::RenderSettings renderSettings;
    QString modelPath = QStringLiteral(":/samples/guitar/guitar.compressed.ply");
};

std::uint32_t gaussianOption(const QCommandLineParser& parser, const char* name, std::uint32_t fallback) {
    if (!parser.isSet(name)) {
        return fallback;
    }
    bool valid = false;
    const auto value = parser.value(name).toUInt(&valid);
    if (!valid || value > orbelio::ModelLimits{}.maxGaussians) {
        throw std::invalid_argument(std::string(name) + " must be between 0 and 8000000");
    }
    return value;
}

orbelio::RenderSettings renderSettings(const QCommandLineParser& parser) {
    const QSettings stored("Orbelio", "Viewer");
    const auto limit = std::uint32_t(orbelio::ModelLimits{}.maxGaussians);
    return {gaussianOption(
                parser, "splat-budget", std::min(stored.value("render/maxGaussians", 0).toUInt(), limit)),
            gaussianOption(parser,
                           "upload-gaussians-per-frame",
                           std::min(stored.value("render/uploadGaussiansPerFrame", 262144).toUInt(), limit))};
}

std::size_t budgetOption(const QCommandLineParser& parser, const char* name, std::size_t fallback) {
    if (!parser.isSet(name)) {
        return fallback;
    }
    bool valid = false;
    const auto value = parser.value(name).toULongLong(&valid);
    constexpr auto maximumBudgetMiB = 65536;
    if (!valid || !value || value > maximumBudgetMiB) {
        throw std::invalid_argument(std::string(name) + " must be between 1 and 65536 MiB");
    }
    return static_cast<std::size_t>(value) * orbelio::ModelLimits::mebibyte;
}

std::optional<orbelio::HostMemorySample> hostMemory() {
#ifdef Q_OS_WIN
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) && status.ullTotalPhys) {
        const auto maximum = std::numeric_limits<std::size_t>::max();
        return orbelio::HostMemorySample{
            std::size_t(std::min<unsigned long long>(status.ullTotalPhys, maximum)),
            std::size_t(std::min<unsigned long long>(status.ullAvailPhys, maximum)),
            std::size_t(std::min<unsigned long long>(status.ullAvailPageFile, maximum))};
    }
#elif defined(_SC_AVPHYS_PAGES) && defined(_SC_PHYS_PAGES)
    const auto pages = sysconf(_SC_AVPHYS_PAGES);
    const auto total = sysconf(_SC_PHYS_PAGES);
    const auto pageSize = sysconf(_SC_PAGESIZE);
    if (pages >= 0 && total > 0 && pageSize > 0) {
        const auto maximum = std::numeric_limits<std::size_t>::max();
        const auto page = std::size_t(pageSize);
        return orbelio::HostMemorySample{std::min(std::size_t(total), maximum / page) * page,
                                         std::min(std::size_t(pages), maximum / page) * page};
    }
#endif
    return {};
}

std::size_t availableMemoryBytes() {
    const auto memory = hostMemory();
    return memory ? orbelio::cpuApplicationBytes(*memory) : std::numeric_limits<std::size_t>::max();
}

orbelio::ModelLimits modelLimits(const QCommandLineParser& parser) {
    auto limits = orbelio::automaticCpuLimits(hostMemory());
    limits.inputBytes = budgetOption(parser, "input-budget-mib", limits.inputBytes);
    limits.residentBytes = budgetOption(parser, "cpu-budget-mib", limits.residentBytes);
    limits.decodedBytes = budgetOption(parser, "decode-budget-mib", limits.residentBytes);
    limits.gpuBytes = budgetOption(parser, "gpu-budget-mib", 0);
    const auto cacheHeadroom = std::min(limits.sequenceCacheBytes, limits.residentBytes / 2);
    limits.sequenceCacheBytes = budgetOption(parser, "sequence-cache-mib", cacheHeadroom);
    return limits;
}

Options parseOptions(QGuiApplication& app) {
    QCommandLineParser parser;
    parser.setApplicationDescription("Orbelio Gaussian Splatting viewer.");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({"validation", "Require the Khronos validation layer."});
    parser.addOption({"instant-camera", "Disable smooth camera transitions for scripted runs."});
    parser.addOption({"local-inspection", "Enable the same-user read-only local control pipe."});
    parser.addOption({"local-camera-control", "Enable the same-user local pipe with camera writes."});
    parser.addOption({"local-viewport-control",
                      "Enable the same-user local pipe with camera, rendering and timeline writes."});
    parser.addOption({"local-scene-root",
                      "Enable local viewport controls and authorize loading from this model directory.",
                      "directory"});
    parser.addOption({"local-output-root",
                      "Authorize local viewport artifacts and file outputs in this directory.",
                      "directory"});
    parser.addOption({"model", "Gaussian model path (default: bundled PlayCanvas guitar).", "path"});
    parser.addOption(
        {"input-budget-mib", "Input pool limit in MiB (default: available system memory).", "MiB"});
    parser.addOption(
        {"decode-budget-mib", "Decode/workspace limit in MiB (default: available system memory).", "MiB"});
    parser.addOption({"cpu-budget-mib", "CPU scene limit in MiB (default: available system memory).", "MiB"});
    parser.addOption({"gpu-budget-mib", "GPU allocation limit in MiB (default: driver budget).", "MiB"});
    parser.addOption({"gpu-preview", "Adjust dynamic preview residency to system and GPU memory pressure."});
    parser.addOption({"gpu-preview-mib", "GPU model residency limit for dynamic preview in MiB.", "MiB"});
    parser.addOption({"sequence-preview", "Advance PLY sequences after the first visible batch."});
    parser.addOption(
        {"sequence-cache-mib", "Sequence cache limit in MiB (default: based on available memory).", "MiB"});
    parser.addOption(
        {"splat-budget", "Maximum Gaussians submitted per frame; 0 keeps full quality.", "count"});
    parser.addOption({"upload-gaussians-per-frame", "GPU upload batch; 0 uploads all.", "count"});
    parser.process(app);
    Options options{};
    options.validation = parser.isSet("validation");
    options.instantCamera = parser.isSet("instant-camera");
    options.localInspection = parser.isSet("local-inspection");
    options.localCameraControl = parser.isSet("local-camera-control");
    options.localViewportControl = parser.isSet("local-viewport-control");
    options.localSceneRoot = parser.value("local-scene-root");
    options.localOutputRoot = parser.value("local-output-root");
    if (parser.isSet("local-output-root") && options.localOutputRoot.isEmpty()) {
        throw std::invalid_argument("Local artifact control requires a directory");
    }
    if (parser.isSet("local-scene-root") && options.localSceneRoot.isEmpty()) {
        throw std::invalid_argument("Local model control requires a directory");
    }
    options.limits = modelLimits(parser);
    options.renderSettings = renderSettings(parser);
    options.renderSettings.gpuPreviewBytes = budgetOption(parser, "gpu-preview-mib", 0);
    options.requestedGpuPreviewBytes = options.renderSettings.gpuPreviewBytes;
    options.automaticGpuPreview = parser.isSet("gpu-preview") && !options.renderSettings.gpuPreviewBytes;
    options.renderSettings.sequencePreview = parser.isSet("sequence-preview");
    options.limits.gpuPreviewBytes = options.renderSettings.gpuPreviewBytes;
    options.limits.plySequencePreview = options.renderSettings.sequencePreview;
    if (parser.isSet("model")) {
        options.modelPath = parser.value("model");
    }
    return options;
}

void configureApplication(QGuiApplication& app) {
    app.setApplicationName("Orbelio");
    app.setApplicationVersion("0.1.0");
    QThread::currentThread()->setObjectName("Orbelio.GUI");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QQuickStyle::setStyle("Basic");
    qmlRegisterType<orbelio::ViewportItem>("Orbelio.Native", 1, 0, "Viewport");
    qmlRegisterUncreatableType<orbelio::ViewportBridge>(
        "Orbelio.Native", 1, 0, "ViewportBridge", "Created by the application.");
}

void attachWindow(QQuickView& view, orbelio::VulkanHost& host) {
    view.setTitle("Orbelio");
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    host.attach(view);
}

void connectViewport(orbelio::AppModel& model, orbelio::ViewportBridge& bridge) {
    QObject::connect(
        &model, &orbelio::AppModel::frameRequested, &bridge, &orbelio::ViewportBridge::requestFrame);
    QObject::connect(
        &bridge, &orbelio::ViewportBridge::frameCompleted, &model, &orbelio::AppModel::acceptFrame);
    QObject::connect(
        &model, &orbelio::AppModel::sceneChanged, &bridge, &orbelio::ViewportBridge::refreshCamera);
}

QSize windowSize(const QQuickView& view) {
    const auto available = view.screen()->availableGeometry().size();
    return {std::clamp(available.width() - screenMarginWidth, minimumWindowWidth, preferredWindowWidth),
            std::clamp(available.height() - screenMarginHeight, minimumWindowHeight, preferredWindowHeight)};
}

void showWindow(QQuickView& view,
                orbelio::AppModel& model,
                orbelio::ViewportBridge& bridge,
                const QString& path,
                orbelio::CameraTools& cameraTools,
                orbelio::WindowCloseGuard& closeGuard) {
    const auto size = windowSize(view);
    view.resize(size);
    view.rootContext()->setContextProperty("appModel", &model);
    view.rootContext()->setContextProperty("viewportBridge", &bridge);
    view.rootContext()->setContextProperty("cameraTools", &cameraTools);
    view.rootContext()->setContextProperty("windowCloseGuard", &closeGuard);
    view.setSource(QUrl("qrc:/qt/qml/Orbelio/Main.qml"));
    if (view.status() == QQuickView::Error) {
        throw std::runtime_error("Could not load Main.qml");
    }
    view.resize(size);
    view.show();
    orbelio::centerWindow(view);
    model.loadModel(path);
}

void releaseWindow(QQuickView& view) {
    // Detach the QML object before its context model is destroyed.
    view.setSource(QUrl());
    view.hide();
    view.releaseResources();
}

void recordMemoryCeilings(orbelio::AppModel& model,
                          std::optional<orbelio::HostMemorySample> ram,
                          orbelio::GpuMemorySample gpu,
                          const Options& options,
                          std::size_t preview) {
    orbelio::MemoryCeilings cpu{};
    cpu.application = options.limits.residentBytes + options.limits.inputBytes;
    if (ram) {
        cpu.usable = orbelio::hostWorkingHeadroom(*ram);
        cpu.application = std::min(*cpu.application, orbelio::cpuApplicationBytes(*ram));
    }
    orbelio::MemoryCeilings graphics{orbelio::gpuUsableBytes(gpu, ram), {}};
    if (preview) {
        graphics.application = preview == 1 ? 0 : preview;
    }
    model.setMemoryCeilings(cpu, graphics);
}

std::size_t effectiveGpuPreview(const Options& options,
                                orbelio::GpuMemorySample gpu,
                                std::optional<orbelio::HostMemorySample> ram) {
    if (!options.automaticGpuPreview && !options.requestedGpuPreviewBytes) {
        return 0;
    }
    // Zero switches preview off. A one-byte ceiling keeps it on while no model can be admitted.
    return std::max(1uz,
                    orbelio::automaticGpuPreviewBytes(
                        gpu, ram, options.limits.gpuBytes, options.requestedGpuPreviewBytes));
}

void watchResources(orbelio::AppModel& model, const orbelio::VulkanHost& host, const Options& options) {
    constexpr auto intervalMs = 2000;
    auto* timer = new QTimer(&model);
    orbelio::AdaptivePreviewBudget budget;
    budget.observe(options.limits.gpuPreviewBytes);
    QObject::connect(
        timer,
        &QTimer::timeout,
        &model,
        [&model, &host, options, budget, lastPreview = options.limits.gpuPreviewBytes]() mutable {
            const auto ram = hostMemory();
            if (ram) {
                const auto cacheHeadroom = orbelio::hostAllocationHeadroom(*ram) / 4;
                if (cacheHeadroom < options.limits.sequenceCacheBytes / 4 * 3) {
                    model.trimMemory(cacheHeadroom);
                }
            }
            const auto gpu = host.memorySample();
            const auto effective = budget.observe(effectiveGpuPreview(options, gpu, ram));
            if (effective != lastPreview) {
                const auto state = model.sequencePlayer().error().isEmpty() ? model.loadState() : "Error";
                qInfo("GPU preview budget %zu bytes (%s), model %s",
                      effective,
                      effective < lastPreview ? "pressure" : "recovery",
                      qPrintable(state));
                lastPreview = effective;
                model.setGpuPreviewBytes(effective);
            }
            recordMemoryCeilings(model, ram, gpu, options, effective);
        });
    timer->start(intervalMs);
}

int runViewer(QGuiApplication& app, Options options) {
    // Declaration order guarantees: Window -> Model/IO -> Device -> Instance.
    orbelio::VulkanHost host(options.validation);
    auto preparedView = std::make_unique<QQuickView>();
    attachWindow(*preparedView, host);
    const auto ram = hostMemory();
    const auto gpu = host.memorySample();
    options.limits.gpuPreviewBytes = effectiveGpuPreview(options, gpu, ram);
    options.renderSettings.gpuPreviewBytes = options.limits.gpuPreviewBytes;
    const auto workers = orbelio::ioConcurrency(QThread::idealThreadCount(), options.limits.inputBytes, ram);
    qInfo("Resource limits CPU=%zu input=%zu decode=%zu cache=%zu GPU-preview=%zu (%s, %s), IO workers=%d",
          options.limits.residentBytes,
          options.limits.inputBytes,
          options.limits.decodedBytes,
          options.limits.sequenceCacheBytes,
          options.limits.gpuPreviewBytes,
          gpu.sharesHostMemory ? "shared GPU memory" : "separate GPU memory",
          gpu.localAvailable ? "driver budget" : "heap fallback",
          workers);
    orbelio::BytePool cpuPool{
        options.limits.inputBytes, orbelio::IAssetStream::blockBytes, availableMemoryBytes};
    orbelio::QtAssetReader reader;
    orbelio::QtGuiExecutor completions;
    orbelio::QtIoExecutor ioExecutor(16, options.limits.inputBytes, workers);
    orbelio::SceneLoader loader(ioExecutor,
                                completions,
                                reader,
                                cpuPool,
                                options.limits,
                                orbelio::SceneLoader::Clock::now,
                                availableMemoryBytes);
    orbelio::ViewportState viewport;
    viewport.setRenderSettings(options.renderSettings);
    orbelio::AppModel model(loader, viewport, cpuPool);
    model.installGaussianEditor(ioExecutor, completions);
    model.setGpuName(host.deviceName());
    recordMemoryCeilings(model, ram, gpu, options, options.limits.gpuPreviewBytes);
    QObject::connect(&model, &orbelio::AppModel::renderSettingsChanged, &model, [&viewport] {
        QSettings stored("Orbelio", "Viewer");
        stored.setValue("render/maxGaussians", viewport.renderSettings().maxGaussians);
        stored.setValue("render/uploadGaussiansPerFrame", viewport.renderSettings().uploadGaussiansPerFrame);
    });
    // The bridge must outlive the window's render-thread shutdown.
    std::unique_ptr<orbelio::ViewportBridge> bridge;
    std::unique_ptr<orbelio::CameraTools> cameraTools;
    auto view = std::move(preparedView);
    bridge = std::make_unique<orbelio::ViewportBridge>(
        viewport,
        std::make_shared<orbelio::VulkanRendererFactory>(
            host.context(),
            options.limits.gpuBytes,
            (QCoreApplication::applicationDirPath() + "/shaders").toStdString()));
    bridge->setCameraTransitionsEnabled(!options.instantCamera);
    cameraTools = std::make_unique<orbelio::CameraTools>(viewport, *bridge, ioExecutor, completions);
    orbelio::WindowCloseGuard closeGuard(*view, model);
    QObject::connect(
        &model, &orbelio::AppModel::sceneCommitted, cameraTools.get(), &orbelio::CameraTools::sceneChanged);
    connectViewport(model, *bridge);
    std::unique_ptr<orbelio::ControlServer> inspection;
    if (options.localInspection || options.localCameraControl || options.localViewportControl ||
        !options.localSceneRoot.isEmpty() || !options.localOutputRoot.isEmpty()) {
        inspection = std::make_unique<orbelio::ControlServer>(
            model,
            viewport,
            *bridge,
            ioExecutor,
            completions,
            orbelio::ControlServer::Permissions{.cameraWrites = options.localCameraControl,
                                                .renderWrites = options.localViewportControl ||
                                                                !options.localSceneRoot.isEmpty(),
                                                .sceneRoot = options.localSceneRoot,
                                                .outputRoot = options.localOutputRoot});
        qInfo("Orbelio local inspection pipe: %s", qPrintable(inspection->endpoint()));
    }
    showWindow(*view, model, *bridge, options.modelPath, *cameraTools, closeGuard);
    watchResources(model, host, options);
    const int result = app.exec();
    releaseWindow(*view);
    return result;
}
}

int main(int argc, char** argv) {
    qputenv("QSG_RENDER_LOOP", "threaded");
    QGuiApplication app(argc, argv);
    configureApplication(app);
    try {
        const auto options = parseOptions(app);
        return runViewer(app, options);
    } catch (const std::exception& error) {
        std::cerr << "Orbelio startup failed: " << error.what() << '\n';
        return 1;
    }
}
