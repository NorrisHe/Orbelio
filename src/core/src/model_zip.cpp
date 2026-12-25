#include "model_zip.hpp"
#include "model_decode_internal.hpp"
#include <zlib.h>

namespace orbelio::detail {
namespace {
constexpr std::uint32_t directoryEndMagic = 0x06054b50;
constexpr std::uint32_t largeEndMagic = 0x06064b50;
constexpr std::uint32_t largeLocatorMagic = 0x07064b50;
constexpr std::uint32_t memberMagic = 0x02014b50;
constexpr std::uint32_t localMagic = 0x04034b50;
constexpr auto directoryEndBytes = 22uz;
constexpr auto largeLocatorBytes = 20uz;
constexpr auto largeEndBytes = 56uz;
constexpr auto memberHeaderBytes = 46uz;
constexpr auto localHeaderBytes = 30uz;
constexpr auto maximumComment = 65535uz;
constexpr auto maximumDirectory = 4uz * ModelLimits::mebibyte;
constexpr auto maximumMembers = 16384uz;

std::size_t address(std::uint64_t value) {
    require(std::in_range<std::size_t>(value), "ZIP offset exceeds the address space");
    return static_cast<std::size_t>(value);
}

struct DirectoryExtent {
    std::size_t entries = 0;
    std::size_t size = 0;
    std::size_t offset = 0;
};

DirectoryExtent largeExtent(IAssetStream& input, std::size_t end) {
    require(end >= largeLocatorBytes, "Missing ZIP64 locator");
    const auto locatorOffset = end - largeLocatorBytes;
    std::array<std::byte, largeLocatorBytes> locatorData{};
    readAt(input, locatorOffset, locatorData);
    const Bytes locator(locatorData);
    require(locator.u32(0) == largeLocatorMagic && locator.u32(4) == 0 && locator.u32(16) == 1,
            "Invalid or multi-volume ZIP64 archive");
    const auto endOffset = address(locator.u64(8));
    require(endOffset <= locatorOffset && largeEndBytes <= locatorOffset - endOffset,
            "ZIP64 directory footer overlaps its locator");
    std::array<std::byte, largeEndBytes> endData{};
    readAt(input, endOffset, endData);
    const Bytes fields(endData);
    require(fields.u32(0) == largeEndMagic && fields.u32(16) == 0 && fields.u32(20) == 0 &&
                fields.u64(24) == fields.u64(32),
            "Invalid or multi-volume ZIP64 directory");
    const DirectoryExtent result{address(fields.u64(32)), address(fields.u64(40)), address(fields.u64(48))};
    require(result.offset <= endOffset && result.size <= endOffset - result.offset,
            "ZIP64 directory exceeds its archive footer");
    return result;
}

DirectoryExtent directoryExtent(IAssetStream& input) {
    require(input.size() >= directoryEndBytes, "Truncated ZIP archive");
    const auto size = std::min(input.size(), directoryEndBytes + maximumComment);
    const auto start = input.size() - size;
    std::vector<std::byte> data(size);
    readAt(input, start, data);
    const Bytes tail(data);
    auto index = size - directoryEndBytes;
    while (tail.u32(index) != directoryEndMagic || tail.u16(index + 20) != size - index - directoryEndBytes) {
        require(index != 0, "Missing ZIP directory footer");
        --index;
    }
    const Bytes end(tail.slice(index, directoryEndBytes));
    const auto eocdOffset = start + index;
    if (end.u16(4) == UINT16_MAX || end.u16(6) == UINT16_MAX || end.u16(8) == UINT16_MAX ||
        end.u16(10) == UINT16_MAX || end.u32(12) == UINT32_MAX || end.u32(16) == UINT32_MAX) {
        return largeExtent(input, eocdOffset);
    }
    require(end.u16(4) == 0 && end.u16(6) == 0 && end.u16(8) == end.u16(10),
            "Multi-volume ZIP is unsupported");
    const DirectoryExtent result{end.u16(10), end.u32(12), end.u32(16)};
    require(result.offset <= eocdOffset && result.size <= eocdOffset - result.offset,
            "ZIP directory exceeds its archive footer");
    return result;
}

std::span<const std::byte> largeMemberFields(std::span<const std::byte> extra) {
    while (!extra.empty()) {
        const Bytes fields(extra);
        const auto body = fields.slice(4, fields.u16(2));
        if (fields.u16(0) == 1) {
            return body;
        }
        extra = extra.subspan(4 + body.size());
    }
    throw std::runtime_error("Missing ZIP64 member fields");
}

void applyLargeFields(ZipMember& member, std::uint16_t diskStart, std::span<const std::byte> extra) {
    if (member.expanded != UINT32_MAX && member.compressed != UINT32_MAX &&
        member.localHeader != UINT32_MAX && diskStart != UINT16_MAX) {
        return;
    }
    const Bytes values(largeMemberFields(extra));
    std::size_t index = 0;
    for (auto* number : {&member.expanded, &member.compressed, &member.localHeader}) {
        if (*number == UINT32_MAX) {
            *number = address(values.u64(index));
            index += sizeof(std::uint64_t);
        }
    }
    if (diskStart == UINT16_MAX) {
        require(values.u32(index) == 0, "Multi-volume ZIP64 member is unsupported");
    }
}

ZipMember readMember(std::span<const std::byte>& directory) {
    const Bytes fields(directory);
    const auto diskStart = fields.u16(34);
    require(fields.u32(0) == memberMagic && (diskStart == 0 || diskStart == UINT16_MAX),
            "Invalid ZIP member record");
    const auto nameSize = fields.u16(28);
    const auto name = fields.slice(memberHeaderBytes, nameSize);
    const auto extraSize = fields.u16(30);
    const auto extra = fields.slice(memberHeaderBytes + nameSize, extraSize);
    const auto length = memberHeaderBytes + nameSize + extraSize + fields.u16(32);
    fields.slice(0, length);
    directory = directory.subspan(length);
    ZipMember member{
        .name = {reinterpret_cast<const char*>(name.data()), name.size()},
        .localHeader = fields.u32(42),
        .compressed = fields.u32(20),
        .expanded = fields.u32(24),
        .crc = fields.u32(16),
        .method = fields.u16(10),
        .flags = fields.u16(8),
    };
    applyLargeFields(member, diskStart, extra);
    return member;
}
}

void readAt(IAssetStream& input, std::size_t offset, std::span<std::byte> destination) {
    require(offset <= input.size() && destination.size() <= input.size() - offset && input.seek(offset),
            "Cannot seek to model data");
    input.read(destination);
}

const ZipMember* ZipDirectory::find(std::string_view name) const {
    const auto element = std::ranges::lower_bound(members, name, {}, &ZipMember::name);
    return element != members.end() && element->name == name ? &*element : nullptr;
}

ZipDirectory indexZip(IAssetStream& input) {
    const auto extent = directoryExtent(input);
    require(extent.size <= maximumDirectory && extent.entries <= maximumMembers &&
                extent.entries <= extent.size / memberHeaderBytes,
            "ZIP directory exceeds the model metadata budget");
    std::vector<std::byte> data(extent.size);
    readAt(input, extent.offset, data);
    ZipDirectory result{.members = {}, .offset = extent.offset, .fileSize = input.size()};
    result.members.reserve(extent.entries);
    std::span<const std::byte> remaining(data);
    for (std::size_t index = 0; index < extent.entries; ++index) {
        result.members.push_back(readMember(remaining));
    }
    require(remaining.empty(), "Unexpected ZIP directory data");
    std::ranges::sort(result.members, {}, &ZipMember::name);
    require(std::ranges::adjacent_find(result.members, {}, &ZipMember::name) == result.members.end(),
            "Duplicate ZIP member name");
    return result;
}

std::size_t zipPayload(IAssetStream& input, const ZipDirectory& directory, const ZipMember& member) {
    require((member.method == 0 || member.method == 8) && !(member.flags & 1),
            "Unsupported ZIP compression or encryption");
    require(member.method != 0 || member.compressed == member.expanded, "Invalid stored ZIP member length");
    require(member.localHeader < directory.offset &&
                directory.offset - member.localHeader >= localHeaderBytes,
            "ZIP member overlaps its directory");
    std::array<std::byte, localHeaderBytes> data{};
    readAt(input, member.localHeader, data);
    const Bytes header(data);
    require(header.u32(0) == localMagic && header.u16(6) == member.flags && header.u16(8) == member.method &&
                header.u16(26) == member.name.size(),
            "ZIP member local header disagrees with its directory");
    const auto nameOffset = member.localHeader + data.size();
    const auto suffix = header.u16(26) + std::size_t(header.u16(28));
    require(suffix <= directory.offset - nameOffset, "Truncated ZIP member local header");
    std::string name(member.name.size(), '\0');
    readAt(input, nameOffset, std::as_writable_bytes(std::span(name)));
    require(name == member.name, "ZIP member name disagrees with its local header");
    const auto offset = nameOffset + suffix;
    require(member.compressed <= directory.offset - offset, "Truncated ZIP member payload");
    return offset;
}

namespace {
constexpr auto codecBlockBytes = 64uz * 1024;
constexpr auto seekIntervalBytes = 16uz * ModelLimits::mebibyte;
constexpr auto codecStateBytes = 48uz * 1024;

struct InflateState {
    z_stream stream{};
    std::size_t compressed = 0;
    std::size_t expanded = 0;
    uLong crc = crc32(0, Z_NULL, 0);
    bool ended = false;
    MemoryBudget::Reservation memory;

    explicit InflateState(const MemoryBudget& resident) : memory(resident.reserve(codecStateBytes)) {
        require(inflateInit2(&stream, -MAX_WBITS) == Z_OK, "Cannot initialize ZIP deflate");
    }

    InflateState(InflateState& source, const MemoryBudget& resident)
        : compressed(source.compressed - source.stream.avail_in), expanded(source.expanded), crc(source.crc),
          ended(source.ended), memory(resident.reserve(codecStateBytes)) {
        require(inflateCopy(&stream, &source.stream) == Z_OK, "Cannot copy ZIP deflate state");
        stream.next_in = Z_NULL;
        stream.avail_in = 0;
        stream.next_out = Z_NULL;
        stream.avail_out = 0;
    }

    void releaseIoBuffers() {
        compressed -= stream.avail_in;
        stream.next_in = Z_NULL;
        stream.avail_in = 0;
        stream.next_out = Z_NULL;
        stream.avail_out = 0;
    }

    ~InflateState() { inflateEnd(&stream); }

    InflateState(const InflateState&) = delete;
    InflateState& operator=(const InflateState&) = delete;
};

class InflateReader {
public:
    InflateReader(IAssetStream& input, const ZipMember& member, std::size_t offset, InflateState& state)
        : input_(input), member_(member), offset_(offset), state_(state) {}

    void read(std::span<std::byte> destination) {
        while (!destination.empty()) {
            const auto limit = std::min(destination.size(), codecBlockBytes);
            const auto written = decode(destination.first(limit));
            require(written != 0, "Truncated ZIP deflate payload");
            destination = destination.subspan(written);
        }
    }

    void skip(std::size_t count) {
        if (!count) {
            return;
        }
        std::vector<std::byte> discard(std::min(count, codecBlockBytes));
        while (count) {
            const auto size = std::min(count, discard.size());
            read(std::span(discard).first(size));
            count -= size;
        }
    }

    void verifyEnd() {
        std::array<std::byte, 1> extra{};
        if (!state_.ended) {
            require(decode(extra) == 0, "ZIP member expands beyond its declared length");
        }
        require(state_.ended && state_.crc == member_.crc &&
                    state_.compressed - state_.stream.avail_in == member_.compressed,
                "ZIP deflate member length or CRC mismatch");
    }

private:
    void refill() {
        if (state_.stream.avail_in || state_.compressed == member_.compressed) {
            return;
        }
        const auto size = std::min(compressed_.size(), member_.compressed - state_.compressed);
        readAt(input_, offset_ + state_.compressed, std::span(compressed_).first(size));
        state_.compressed += size;
        state_.stream.next_in = reinterpret_cast<Bytef*>(compressed_.data());
        state_.stream.avail_in = static_cast<uInt>(size);
    }

    std::size_t decode(std::span<std::byte> destination) {
        auto& stream = state_.stream;
        stream.next_out = reinterpret_cast<Bytef*>(destination.data());
        stream.avail_out = static_cast<uInt>(destination.size());
        while (stream.avail_out && !state_.ended) {
            refill();
            const auto beforeInput = stream.avail_in;
            const auto beforeOutput = stream.avail_out;
            const auto code = inflate(&stream, Z_NO_FLUSH);
            state_.ended = code == Z_STREAM_END;
            require(state_.ended || (code == Z_OK &&
                                     (beforeInput != stream.avail_in || beforeOutput != stream.avail_out)),
                    "Invalid ZIP deflate payload");
        }
        const auto size = destination.size() - stream.avail_out;
        state_.expanded += size;
        state_.crc =
            crc32(state_.crc, reinterpret_cast<const Bytef*>(destination.data()), static_cast<uInt>(size));
        return size;
    }

    IAssetStream& input_;
    const ZipMember& member_;
    std::size_t offset_;
    InflateState& state_;
    std::array<std::byte, codecBlockBytes> compressed_;
};
}

struct ZipArrayStream::Index {
    std::vector<std::unique_ptr<InflateState>> checkpoints;
    std::unique_ptr<InflateState> last;
};

ZipArrayStream::ZipArrayStream(ZipMember member, std::size_t offset)
    : member_(std::move(member)), offset_(offset) {}

ZipArrayStream::~ZipArrayStream() = default;

void ZipArrayStream::read(IAssetStream& input,
                          const MemoryBudget& resident,
                          std::size_t offset,
                          std::span<std::byte> destination) const {
    require(offset <= member_.expanded && destination.size() <= member_.expanded - offset,
            "NPY read exceeds the archive member");
    if (member_.method == 0) {
        readAt(input, offset_ + offset, destination);
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (!index_) {
        auto index = std::make_unique<Index>();
        index->checkpoints.push_back(std::make_unique<InflateState>(resident));
        index_ = std::move(index);
    }
    auto& checkpoints = index_->checkpoints;
    auto* start = checkpoints[std::min(offset / seekIntervalBytes, checkpoints.size() - 1)].get();
    std::unique_ptr<InflateState> state;
    if (index_->last && index_->last->expanded <= offset && index_->last->expanded >= start->expanded) {
        state = std::exchange(index_->last, nullptr);
    } else {
        state = std::make_unique<InflateState>(*start, resident);
    }
    InflateReader decoder(input, member_, offset_, *state);
    while (checkpoints.size() <= offset / seekIntervalBytes) {
        decoder.skip(checkpoints.size() * seekIntervalBytes - state->expanded);
        checkpoints.push_back(std::make_unique<InflateState>(*state, resident));
    }
    decoder.skip(offset - state->expanded);
    while (!destination.empty()) {
        const auto next = checkpoints.size() * seekIntervalBytes;
        const auto count = std::min(destination.size(), next - state->expanded);
        decoder.read(destination.first(count));
        destination = destination.subspan(count);
        if (state->expanded == next) {
            checkpoints.push_back(std::make_unique<InflateState>(*state, resident));
        }
    }
    if (state->expanded == member_.expanded) {
        decoder.verifyEnd();
    }
    state->releaseIoBuffers();
    index_->last = std::move(state);
}
}
