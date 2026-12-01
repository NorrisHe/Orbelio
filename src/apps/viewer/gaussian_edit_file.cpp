#include "gaussian_edit_file.hpp"
#include <QDataStream>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <algorithm>
#include <cmath>
#include <limits>

namespace orbelio {
namespace {
constexpr quint32 magic = 0x4f524245;
constexpr quint32 version = 5;
constexpr quint32 pointLimit = gaussianEditPointLimit;
constexpr qint64 maximumFileBytes =
    28 + (71 + gaussianShCoefficientCount * (1 + 3 * sizeof(float))) * qint64(pointLimit);
constexpr quint32 assetScope = std::numeric_limits<quint32>::max();

struct FileStamp {
    qint64 bytes;
    qint64 modifiedMs;

    bool operator==(const FileStamp&) const = default;
};

std::optional<FileStamp> stamp(const QString& path) {
    const QFileInfo info(path);
    if (!info.isFile() || !info.lastModified().isValid()) {
        return {};
    }
    return FileStamp{info.size(), info.lastModified().toMSecsSinceEpoch()};
}

FileStamp readStamp(QDataStream& input) {
    FileStamp value{};
    input >> value.bytes >> value.modifiedMs;
    return value;
}

QString editPath(const QString& path) {
    const auto canonical = QFileInfo(path).canonicalFilePath();
    return (canonical.isEmpty() ? path : canonical) + ".orbelio-edits";
}

QString framePath(const SequenceFrame& frame) {
    return QString::fromUtf8(frame.asset.data(), qsizetype(frame.asset.size()));
}

void configure(QDataStream& stream) {
    stream.setVersion(QDataStream::Qt_6_0);
    stream.setFloatingPointPrecision(QDataStream::SinglePrecision);
}
}

GaussianEditFile loadGaussianEdits(const QString& path,
                                   const PlySequence* sequence,
                                   std::size_t sourceCount) {
    QFile file(editPath(path));
    if (!file.exists()) {
        return {};
    }
    const GaussianEditFile invalid{{}, QStringLiteral("无法恢复编辑，编辑文件无效或源模型已更改")};
    if (QFileInfo(file).isSymLink() || !file.open(QIODevice::ReadOnly) || file.size() > maximumFileBytes) {
        return invalid;
    }
    QDataStream input(&file);
    configure(input);
    quint32 fileMagic = 0;
    quint32 fileVersion = 0;
    quint32 groups = 0;
    input >> fileMagic >> fileVersion;
    const auto source = readStamp(input);
    input >> groups;
    if (fileMagic != magic || fileVersion < 1 || fileVersion > version || stamp(path) != source ||
        groups > pointLimit || groups > (sequence ? sequence->frames.size() : 1)) {
        return invalid;
    }
    auto result = std::make_shared<GaussianEditDocument>();
    quint32 remaining = pointLimit;
    for (quint32 group = 0; group < groups; ++group) {
        quint32 frame = 0;
        quint32 count = 0;
        input >> frame;
        const auto frameStamp = readStamp(input);
        input >> count;
        quint32 cropCount = 0;
        if (fileVersion >= 4) {
            input >> cropCount;
        }
        if ((!count && !cropCount) || count > remaining || cropCount > remaining - count ||
            (sequence ? frame >= sequence->frames.size() : frame != assetScope)) {
            return invalid;
        }
        std::optional<double> scope;
        if (sequence) {
            const auto& entry = sequence->frames[frame];
            if (stamp(framePath(entry)) != frameStamp) {
                return invalid;
            }
            scope = entry.timestampSeconds;
        }
        remaining -= count + cropCount;
        auto transforms = std::make_shared<GaussianTransforms>();
        std::shared_ptr<const GaussianShOverrides> priorHarmonics;
        for (quint32 point = 0; point < count; ++point) {
            quint32 id = 0;
            GaussianTransform edit;
            input >> id >> edit.offset[0] >> edit.offset[1] >> edit.offset[2];
            if (fileVersion >= 2) {
                input >> edit.rotation[0] >> edit.rotation[1] >> edit.rotation[2] >> edit.rotation[3] >>
                    edit.logScale;
            }
            if (fileVersion >= 3) {
                quint8 visibility = 0;
                quint8 hasOpacity = 0;
                float opacity = 0;
                input >> visibility >> hasOpacity >> opacity;
                if (hasOpacity > 1) {
                    return invalid;
                }
                edit.visibility = GaussianVisibility(visibility);
                if (hasOpacity) {
                    edit.opacity = opacity;
                }
            }
            if (fileVersion >= 5) {
                quint8 entries = 0;
                input >> entries;
                if (entries > gaussianShCoefficientCount) {
                    return invalid;
                }
                GaussianShOverrides values;
                values.reserve(entries);
                for (quint8 coefficient = 0; coefficient < entries; ++coefficient) {
                    quint8 index = 0;
                    std::array<float, 3> channels{};
                    input >> index >> channels[0] >> channels[1] >> channels[2];
                    if (index >= gaussianShCoefficientCount ||
                        (!values.empty() && values.back().index >= index) ||
                        !std::ranges::all_of(channels, [](float value) {
                            return std::abs(value) <= StaticScene::coordinateLimit;
                        })) {
                        return invalid;
                    }
                    values.push_back({index, channels});
                }
                if (entries) {
                    if (!priorHarmonics || *priorHarmonics != values) {
                        priorHarmonics = std::make_shared<GaussianShOverrides>(std::move(values));
                    }
                    edit.harmonics = priorHarmonics;
                }
            }
            if (input.status() != QDataStream::Ok || (!sequence && id >= sourceCount) ||
                (!transforms->empty() && id <= transforms->rbegin()->first) || !edit.valid()) {
                return invalid;
            }
            transforms->emplace_hint(transforms->end(), id, edit);
        }
        auto crop = std::make_shared<GaussianCrop>();
        crop->reserve(cropCount);
        for (quint32 point = 0; point < cropCount; ++point) {
            quint32 id = 0;
            input >> id;
            if (input.status() != QDataStream::Ok || (!sequence && id >= sourceCount) ||
                (!crop->empty() && id <= crop->back())) {
                return invalid;
            }
            crop->push_back(id);
        }
        if (!result
                 ->emplace(scope,
                           GaussianEditLayer{count ? std::move(transforms) : nullptr,
                                             cropCount ? std::move(crop) : nullptr})
                 .second) {
            return invalid;
        }
    }
    if (input.status() != QDataStream::Ok || !input.atEnd()) {
        return invalid;
    }
    return {result->empty() ? nullptr : std::move(result), {}};
}

QString saveGaussianEdits(const QString& path,
                          const PlySequence* sequence,
                          const GaussianEditDocument* document) {
    const auto source = stamp(path);
    if (!source) {
        return QStringLiteral("源模型不可用");
    }
    QSaveFile file(editPath(path));
    if (QFileInfo(file.fileName()).isSymLink()) {
        return QStringLiteral("编辑文件不能是符号链接");
    }
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        return file.errorString();
    }
    QDataStream output(&file);
    configure(output);
    output << magic << version << source->bytes << source->modifiedMs
           << quint32(document ? document->size() : 0);
    quint32 remaining = pointLimit;
    if (document) {
        for (const auto& [scope, layer] : *document) {
            if (layer.size() > remaining) {
                return QStringLiteral("编辑文件超出容量");
            }
            remaining -= quint32(layer.size());
            auto index = assetScope;
            auto identity = *source;
            if (sequence && scope) {
                const auto frame = sequence->frameAt(*scope);
                const auto& entry = sequence->frames[frame];
                const auto current = stamp(framePath(entry));
                if (!current || entry.timestampSeconds != *scope) {
                    return QStringLiteral("编辑的 PLY 帧不可用");
                }
                identity = *current;
                index = quint32(frame);
            } else if (sequence || scope) {
                return QStringLiteral("编辑范围与源模型不匹配");
            }
            output << index << identity.bytes << identity.modifiedMs
                   << quint32(layer.transforms ? layer.transforms->size() : 0)
                   << quint32(layer.crop ? layer.crop->size() : 0);
            if (layer.transforms) {
                for (const auto& [id, edit] : *layer.transforms) {
                    output << quint32(id) << edit.offset[0] << edit.offset[1] << edit.offset[2]
                           << edit.rotation[0] << edit.rotation[1] << edit.rotation[2] << edit.rotation[3]
                           << edit.logScale;
                    output << quint8(edit.visibility) << quint8(edit.opacity.has_value())
                           << edit.opacity.value_or(0.f);
                    output << quint8(edit.harmonics ? edit.harmonics->size() : 0);
                    if (edit.harmonics) {
                        for (const auto& [index, value] : *edit.harmonics) {
                            output << quint8(index) << value[0] << value[1] << value[2];
                        }
                    }
                }
            }
            if (layer.crop) {
                for (const auto id : *layer.crop) {
                    output << quint32(id);
                }
            }
        }
    }
    if (output.status() != QDataStream::Ok || file.pos() > maximumFileBytes || !file.commit()) {
        return QStringLiteral("写入编辑文件失败");
    }
    return {};
}
}
