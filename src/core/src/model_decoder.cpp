#include "model_decode_internal.hpp"
#include <cctype>

namespace orbelio {
namespace {
using Reader = StaticScene (*)(std::span<const std::byte>, detail::DecodeContext&);
}

std::string detail::extensionOf(std::string_view filename) {
    const auto dot = filename.find_last_of('.');
    std::string extension(dot == std::string_view::npos ? "" : filename.substr(dot));
    for (auto& character : extension) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return extension;
}

detail::ModelFormat detail::modelFormat(std::span<const std::byte> bytes, std::string_view filename) {
    using F = ModelFormat;
    const std::string_view prefix(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (prefix.starts_with("FDU4")) {
        return F::Fdu4d;
    }
    if (prefix.starts_with("ply\n") || prefix.starts_with("ply\r")) {
        return F::Ply;
    }
    if (prefix.starts_with("NGSP") || prefix.starts_with("\x1f\x8b")) {
        return F::Spz;
    }
    if (prefix.starts_with("PK\x03\x04") || prefix.starts_with("PK\x05\x06")) {
        return F::Zip;
    }
    const auto extension = extensionOf(filename);
    if (extension == ".gsseq") {
        return F::Sequence;
    }
    if (extension == ".ksplat") {
        return F::Ksplat;
    }
    if (extension == ".splat") {
        return F::Splat;
    }
    const auto first = prefix.find_first_not_of(" \t\r\n");
    if (first != prefix.npos && prefix[first] == '{') {
        const auto key = prefix.find_first_not_of(" \t\r\n", first + 1);
        if (key != prefix.npos && (prefix[key] == '"' || prefix[key] == '}')) {
            return F::Json;
        }
    }
    constexpr std::pair<std::string_view, F> suffixes[] = {{".json", F::Json},
                                                           {".pth", F::Pytorch},
                                                           {".ply", F::Ply},
                                                           {".fdu4d", F::Fdu4d},
                                                           {".spz", F::Spz},
                                                           {".sog", F::Sog}};
    const auto match = std::ranges::find(suffixes, extension, &std::pair<std::string_view, F>::first);
    return match == std::end(suffixes) ? F::Unknown : match->second;
}

StaticScene decodeModel(std::span<const std::byte> bytes,
                        std::string_view filename,
                        const ModelLimits& limits) {
    return decodeModel(bytes, filename, limits, MemoryBudget(limits.residentBytes));
}

StaticScene decodeModel(std::span<const std::byte> bytes,
                        std::string_view filename,
                        const ModelLimits& limits,
                        const MemoryBudget& resident,
                        ModelAssetResolver resolver) {
    auto decoded = decodeScene(bytes, filename, limits, resident, std::move(resolver));
    detail::require(std::holds_alternative<StaticScene>(decoded), "Dynamic model requires decodeScene");
    return std::move(std::get<StaticScene>(decoded));
}

DecodedScene detail::decodeSceneWithContext(std::span<const std::byte> bytes,
                                            std::string_view filename,
                                            DecodeContext& context) {
    detail::require(!bytes.empty() && bytes.size() <= context.limits.inputBytes,
                    "Input exceeds model byte budget");
    using F = detail::ModelFormat;
    Reader reader = nullptr;
    switch (detail::modelFormat(bytes.first(std::min(bytes.size(), 64uz)), filename)) {
    case F::Fdu4d:
        return detail::readFdu4d(bytes, context);
    case F::Ply:
        reader = detail::readPly;
        break;
    case F::Sog:
    case F::Zip:
    case F::Json:
        reader = detail::readSog;
        break;
    case F::Spz:
        reader = detail::readSpz;
        break;
    case F::Ksplat:
        reader = detail::readKsplat;
        break;
    case F::Splat:
        reader = detail::readSplat;
        break;
    case F::Pytorch:
        throw std::runtime_error(detail::pytorchCheckpointMessage);
    default:
        break;
    }
    detail::require(reader != nullptr, "Unsupported model format (PLY, SOG, SPZ, SPLAT, KSPLAT, FDU4D)");
    auto scene = reader(bytes, context);
    detail::finishDecodedScene(scene);
    return scene;
}

DecodedScene decodeScene(std::span<const std::byte> bytes,
                         std::string_view filename,
                         const ModelLimits& limits,
                         const MemoryBudget& resident,
                         ModelAssetResolver resolver) {
    detail::DecodeContext context{limits, resident, std::move(resolver)};
    return detail::decodeSceneWithContext(bytes, filename, context);
}
}
