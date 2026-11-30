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
constexpr quint32 version = 1;
constexpr quint32 pointLimit = gaussianEditPointLimit;
constexpr qint64 maximumFileBytes = 28 + 40 * qint64(pointLimit);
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
    if (fileMagic != magic || fileVersion != version || stamp(path) != source || groups > pointLimit ||
        groups > (sequence ? sequence->frames.size() : 1)) {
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
        if (!count || count > remaining ||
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
        remaining -= count;
        auto translations = std::make_shared<GaussianTranslations>();
        for (quint32 point = 0; point < count; ++point) {
            quint32 id = 0;
            std::array<float, 3> offset{};
            input >> id >> offset[0] >> offset[1] >> offset[2];
            if (input.status() != QDataStream::Ok || (!sequence && id >= sourceCount) ||
                (!translations->empty() && id <= translations->rbegin()->first) ||
                !std::ranges::all_of(offset, [](float value) { return std::isfinite(value); })) {
                return invalid;
            }
            translations->emplace_hint(translations->end(), id, offset);
        }
        if (!result->emplace(scope, std::move(translations)).second) {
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
        for (const auto& [scope, translations] : *document) {
            if (translations->size() > remaining) {
                return QStringLiteral("编辑文件超出容量");
            }
            remaining -= quint32(translations->size());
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
            output << index << identity.bytes << identity.modifiedMs << quint32(translations->size());
            for (const auto& [id, offset] : *translations) {
                output << quint32(id) << offset[0] << offset[1] << offset[2];
            }
        }
    }
    if (output.status() != QDataStream::Ok || file.pos() > maximumFileBytes || !file.commit()) {
        return QStringLiteral("写入编辑文件失败");
    }
    return {};
}
}
