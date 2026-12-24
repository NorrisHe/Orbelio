#include "gaussian_export.hpp"
#include <QFileInfo>
#include <QSaveFile>
#include <QtEndian>
#include <algorithm>
#include <bit>

namespace orbelio {
namespace {
constexpr auto vertexCountWidth = 10;
constexpr auto outputBlockBytes = 1 << 20;
constexpr auto baseFields = 14uz;
constexpr auto maxRestFloats = 45uz;

class PlyOutput {
public:
    explicit PlyOutput(const QString& path) : file_(path) { file_.setDirectWriteFallback(false); }

    bool open(const StaticScene& source, std::optional<double> time) {
        if (!file_.open(QIODevice::WriteOnly)) {
            return false;
        }
        QByteArray header = "ply\nformat binary_little_endian 1.0\n";
        if (source.antialiased) {
            header += "comment antialiased 1\n";
        }
        if (source.usesPrecomputedRgb) {
            header += "comment orbelio precomputed_rgb\n";
        }
        if (time) {
            header += "comment Orbelio FDU snapshot seconds " + QByteArray::number(*time, 'g', 17) + '\n';
        }
        header += "element vertex ";
        vertexOffset_ = header.size();
        header += QByteArray(vertexCountWidth, '0') + '\n';
        for (const auto* field : {"x",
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
            header += QByteArray("property float ") + field + '\n';
        }
        for (std::size_t i = 0; i < source.shRestCoefficients() * 3; ++i) {
            header += "property float f_rest_" + QByteArray::number(i) + '\n';
        }
        header += "end_header\n";
        chunk_.reserve(outputBlockBytes);
        return file_.write(header) == header.size();
    }

    bool append(std::span<const float> row) {
        std::array<quint32, baseFields + maxRestFloats> words;
        for (std::size_t i = 0; i < row.size(); ++i) {
            words[i] = qToLittleEndian(std::bit_cast<quint32>(row[i]));
        }
        chunk_.append(reinterpret_cast<const char*>(words.data()), qsizetype(row.size_bytes()));
        ++count_;
        return chunk_.size() < outputBlockBytes || flush();
    }

    QString finish() {
        if (!count_) {
            return QStringLiteral("裁剪及删除后没有可导出的高斯");
        }
        const auto count = QByteArray::number(count_).rightJustified(vertexCountWidth, '0');
        if (!flush() || !file_.seek(vertexOffset_) || file_.write(count) != count.size() || !file_.commit()) {
            return error();
        }
        return {};
    }

    QString error() const { return QStringLiteral("写入 PLY 失败：") + file_.errorString(); }

private:
    bool flush() {
        if (file_.write(chunk_) != chunk_.size()) {
            return false;
        }
        chunk_.clear();
        return true;
    }

    QSaveFile file_;
    QByteArray chunk_;
    qint64 vertexOffset_ = 0;
    quint64 count_ = 0;
};

QString appendScene(PlyOutput& output,
                    const StaticScene& source,
                    const Fdu4dScene* dynamic,
                    const FrameState& frame,
                    std::size_t firstId,
                    std::stop_token stop) {
    const auto rest = source.shRestCoefficients();
    const auto endId = firstId + source.count();
    auto cropIt =
        frame.crop ? std::ranges::lower_bound(*frame.crop, firstId) : GaussianCrop::const_iterator{};
    const auto cropEnd = frame.crop ? frame.crop->end() : GaussianCrop::const_iterator{};
    auto transformIt =
        frame.transforms ? frame.transforms->lower_bound(firstId) : GaussianTransforms::const_iterator{};
    const auto transformEnd =
        frame.transforms ? frame.transforms->end() : GaussianTransforms::const_iterator{};
    std::size_t visited = 0;
    for (std::size_t index = 0; index < source.count();) {
        if (frame.crop) {
            if (cropIt == cropEnd || *cropIt >= endId) {
                break;
            }
            index = *cropIt - firstId;
            ++cropIt;
        }
        if (visited++ % 4096 == 0 && stop.stop_requested()) {
            return QStringLiteral("导出已取消");
        }
        const auto id = firstId + index;
        const GaussianTransform* edit = nullptr;
        if (frame.transforms) {
            while (transformIt != transformEnd && transformIt->first < id) {
                ++transformIt;
            }
            if (transformIt != transformEnd && transformIt->first == id) {
                edit = &transformIt->second;
                if (edit->visibility == GaussianVisibility::Deleted) {
                    if (!frame.crop) {
                        ++index;
                    }
                    continue;
                }
            }
        }
        std::array<float, baseFields + maxRestFloats> row{};
        const auto position = std::span(row).first<3>();
        const auto dc = std::span(row).subspan<11, 3>();
        std::array<float, maxRestFloats> harmonics{};
        auto restValues = std::span(harmonics).first(rest * 3);
        float alpha = edit ? edit->opacityLogit(source.opacityLogits[index]) : source.opacityLogits[index];
        if (dynamic) {
            alpha = evaluateFduGaussian(*dynamic,
                                        index,
                                        frame.timestampSeconds,
                                        alpha,
                                        position,
                                        dc,
                                        restValues,
                                        edit ? edit->harmonics.get() : nullptr);
        } else {
            std::copy_n(source.positions.begin() + index * 3, 3, position.begin());
            std::copy_n(source.sh0.begin() + index * 3, 3, dc.begin());
            if (rest) {
                std::copy_n(source.shRest.begin() + index * rest * 3, rest * 3, restValues.begin());
            }
            applyGaussianShOverrides(edit ? edit->harmonics.get() : nullptr, dc, restValues);
        }
        GaussianQuaternion rotation;
        std::copy_n(source.rotations.begin() + index * 4, 4, rotation.begin());
        if (edit) {
            const auto moved = edit->point({position[0], position[1], position[2]});
            std::ranges::copy(moved, position.begin());
            rotation = multiplyGaussianRotations(edit->rotation, rotation);
        }
        std::ranges::copy(rotation, row.begin() + 3);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            row[7 + axis] = source.logScales[index * 3 + axis] + (edit ? edit->logScale : 0);
        }
        row[10] = alpha;
        for (std::size_t coefficient = 0; coefficient < rest; ++coefficient) {
            for (std::size_t channel = 0; channel < 3; ++channel) {
                row[baseFields + channel * rest + coefficient] = restValues[coefficient * 3 + channel];
            }
        }
        const auto values = std::span(row).first(baseFields + rest * 3);
        if (!std::ranges::all_of(
                values, [](float value) { return std::abs(value) <= StaticScene::coordinateLimit; }) ||
            !std::ranges::all_of(values.subspan<7, 3>(),
                                 [](float value) { return std::abs(value) <= StaticScene::logScaleLimit; })) {
            return QStringLiteral("编辑后的属性超出可重开的 PLY 数值范围");
        }
        if (!output.append(values)) {
            return output.error();
        }
        if (!frame.crop) {
            ++index;
        }
    }
    return {};
}

bool conflictsWithSource(const QFileInfo& destination, const QStringList& sourcePaths) {
    if (destination.isSymLink()) {
        return true;
    }
    const auto resolved = [](const QFileInfo& info) {
        const auto canonical = info.canonicalFilePath();
        return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
    };
    const auto target = resolved(destination);
#ifdef Q_OS_WIN
    constexpr auto casing = Qt::CaseInsensitive;
#else
    constexpr auto casing = Qt::CaseSensitive;
#endif
    return std::ranges::any_of(sourcePaths, [&](const QString& source) {
        return target.compare(resolved(QFileInfo(source)), casing) == 0;
    });
}
}

QString exportGaussianPly(const QString& destination,
                          const QStringList& sourcePaths,
                          const QString& plyFrame,
                          const FrameState& frame,
                          const SceneLoader::ExportReader& read,
                          std::stop_token stop) {
    const QFileInfo file(destination);
    if (file.suffix().compare("ply", Qt::CaseInsensitive) != 0 || conflictsWithSource(file, sourcePaths)) {
        return QStringLiteral("请选择与源文件不同的 PLY 路径");
    }
    const auto dynamic = frame.fdu4d;
    auto spatial = frame.scene;
    if (spatial && spatial->count() != spatial->sourceCount()) {
        const auto resolved = read(plyFrame.toStdString(), {}, 0, stop);
        if (!resolved.scene || resolved.scene->count() != spatial->sourceCount()) {
            return QStringLiteral("无法读取完整源 PLY：") + QString::fromStdString(resolved.error);
        }
        spatial = resolved.scene;
    }
    const auto* layout = dynamic ? &dynamic->spatial : spatial.get();
    if (!layout) {
        return QStringLiteral("没有可导出的模型");
    }
    PlyOutput output(destination);
    if (!output.open(*layout, dynamic ? std::optional(frame.timestampSeconds) : std::nullopt)) {
        return output.error();
    }
    if (dynamic && dynamic->pageSource) {
        constexpr auto pageSize = FduPageSource::pageGaussians;
        const auto pages = (dynamic->sourceCount() + pageSize - 1) / pageSize;
        for (std::size_t page = 0; page < pages; ++page) {
            const auto first = page * pageSize;
            if (frame.crop) {
                const auto kept = std::ranges::lower_bound(*frame.crop, first);
                if (kept == frame.crop->end() || *kept >= first + pageSize) {
                    continue;
                }
            }
            const auto decoded = read({}, dynamic->pageSource, page, stop);
            if (!decoded.fdu4d) {
                return QStringLiteral("无法读取 FDU 源页：") + QString::fromStdString(decoded.error);
            }
            if (const auto error =
                    appendScene(output, decoded.fdu4d->spatial, decoded.fdu4d.get(), frame, first, stop);
                !error.isEmpty()) {
                return error;
            }
        }
    } else if (const auto error = appendScene(output, *layout, dynamic.get(), frame, 0, stop);
               !error.isEmpty()) {
        return error;
    }
    return stop.stop_requested() ? QStringLiteral("导出已取消") : output.finish();
}
}
