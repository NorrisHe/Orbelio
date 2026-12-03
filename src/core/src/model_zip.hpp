#pragma once

#include <orbelio/core/asset_reader.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace orbelio::detail {
struct ZipMember {
    std::string name;
    std::size_t localHeader = 0;
    std::size_t compressed = 0;
    std::size_t expanded = 0;
    std::uint32_t crc = 0;
    std::uint16_t method = 0;
    std::uint16_t flags = 0;
};

struct ZipDirectory {
    std::vector<ZipMember> members;
    std::size_t offset = 0;
    std::size_t fileSize = 0;
    const ZipMember* find(std::string_view name) const;
};

void readAt(IAssetStream& input, std::size_t offset, std::span<std::byte> destination);
ZipDirectory indexZip(IAssetStream& input);
std::size_t zipPayload(IAssetStream& input, const ZipDirectory& directory, const ZipMember& member);

class ZipArrayStream {
public:
    ZipArrayStream(ZipMember member, std::size_t offset);
    ~ZipArrayStream();

    std::size_t size() const { return member_.expanded; }

    void read(IAssetStream& input,
              const MemoryBudget& resident,
              std::size_t offset,
              std::span<std::byte> destination) const;

private:
    struct Index;
    ZipMember member_;
    std::size_t offset_;
    mutable std::mutex mutex_;
    mutable std::unique_ptr<Index> index_;
};
}
