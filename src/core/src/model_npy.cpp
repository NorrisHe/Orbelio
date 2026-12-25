#include "model_npy.hpp"
#include "model_decode_internal.hpp"
#include <charconv>
#include <cmath>
#include <limits>

namespace orbelio::detail {
namespace {
class HeaderParser {
public:
    explicit HeaderParser(std::string_view text) : text_(text) {}

    bool consume(std::string_view prefix) {
        const auto start = text_.find_first_not_of(" \t\r\n");
        text_.remove_prefix(start == text_.npos ? text_.size() : start);
        if (!text_.starts_with(prefix)) {
            return false;
        }
        text_.remove_prefix(prefix.size());
        return true;
    }

    void expect(std::string_view token) { require(consume(token), "Invalid NumPy array header"); }

    std::string_view quoted() {
        const auto quote = consume("'") ? "'" : "\"";
        if (*quote == '"') {
            expect(quote);
        }
        const auto end = text_.find(quote);
        require(end != text_.npos, "Unterminated NumPy array string");
        const auto result = text_.substr(0, end);
        text_.remove_prefix(end + 1);
        return result;
    }

    std::vector<std::size_t> shape() {
        expect("(");
        std::vector<std::size_t> result;
        while (!consume(")")) {
            consume("");
            std::size_t value = 0;
            const auto [end, error] = std::from_chars(text_.data(), text_.data() + text_.size(), value);
            require(error == std::errc{} && value != 0 && result.size() < 3, "Invalid NumPy array shape");
            text_.remove_prefix(end - text_.data());
            result.push_back(value);
            if (!consume(",")) {
                expect(")");
                break;
            }
        }
        require(!result.empty(), "NumPy Gaussian array cannot be scalar");
        return result;
    }

    bool atEnd() { return consume("") && text_.empty(); }

private:
    std::string_view text_;
};

struct ArrayHeader {
    std::string_view descriptor;
    std::vector<std::size_t> shape;
};

ArrayHeader fields(std::string_view text) {
    HeaderParser parser(text);
    ArrayHeader result{};
    bool hasDescriptor = false;
    bool hasOrder = false;
    bool fortranOrder = false;
    parser.expect("{");
    while (!parser.consume("}")) {
        const auto name = parser.quoted();
        parser.expect(":");
        if (name == "descr" && !hasDescriptor) {
            result.descriptor = parser.quoted();
            hasDescriptor = true;
        } else if (name == "shape" && result.shape.empty()) {
            result.shape = parser.shape();
        } else if (name == "fortran_order" && !hasOrder) {
            if (parser.consume("False")) {
                fortranOrder = false;
            } else if (parser.consume("True")) {
                fortranOrder = true;
            } else {
                throw std::runtime_error("Invalid NumPy array fortran_order");
            }
            hasOrder = true;
        } else {
            throw std::runtime_error("Unexpected or duplicate NumPy array header field");
        }
        if (!parser.consume(",")) {
            parser.expect("}");
            break;
        }
    }
    require(hasDescriptor && hasOrder && !result.shape.empty() &&
                (!fortranOrder || result.shape.size() == 1) && parser.atEnd(),
            "Invalid NumPy array header fields");
    return result;
}
}

NpyArray::NpyArray(IAssetStream& input,
                   const ZipDirectory& directory,
                   const ZipMember& member,
                   DecodeContext& context)
    : member_(member, zipPayload(input, directory, member)) {
    std::array<std::byte, 12> data{};
    member_.read(input, context.resident, 0, std::span(data).first(10));
    require(std::string_view(reinterpret_cast<const char*>(data.data()), 6) == "\x93NUMPY",
            "Invalid NumPy array magic");
    const Bytes prefix(data);
    const auto version = prefix.u8(6);
    require(version >= 1 && version <= 3 && prefix.u8(7) == 0, "Unsupported NumPy array version");
    const auto start = version == 1 ? 10uz : data.size();
    if (version >= 2) {
        member_.read(input, context.resident, 10, std::span(data).subspan(10, 2));
    }
    const auto length = version == 1 ? prefix.u16(8) : prefix.u32(8);
    require(length <= headerByteLimit, "NumPy array header exceeds the metadata budget");
    WorkingBytes header(context, length);
    member_.read(input, context.resident, start, header.data);
    auto parsed = fields({reinterpret_cast<const char*>(header.data.data()), header.data.size()});
    const auto type = parsed.descriptor;
    require(type.size() == 3 && (type[0] == '<' || type[0] == '>' || type[0] == '=') && type[1] == 'f' &&
                (type[2] == '4' || type[2] == '8'),
            "NumPy Gaussian arrays require float32 or float64");
    little_ = type[0] == '<' || (type[0] == '=' && std::endian::native == std::endian::little);
    elementBytes_ = static_cast<std::size_t>(type[2] - '0');
    dataOffset_ = start + length;
    count_ = 1;
    shape_ = std::move(parsed.shape);
    for (const auto extent : shape_) {
        count_ = checkedProduct(count_, extent);
    }
    require(checkedProduct(count_, elementBytes_) == member_.size() - dataOffset_,
            "Invalid NumPy array length");
}

void NpyArray::read(IAssetStream& input,
                    DecodeContext& context,
                    std::size_t first,
                    std::span<float> values) const {
    require(first <= count_ && values.size() <= count_ - first, "NumPy access exceeds its array");
    const auto offset = dataOffset_ + first * elementBytes_;
    if (elementBytes_ == sizeof(float) && little_ == (std::endian::native == std::endian::little)) {
        member_.read(input, context.resident, offset, std::as_writable_bytes(values));
        return;
    }
    constexpr std::size_t chunkElements = 8192uz;
    const auto chunkCount = std::min(values.size(), chunkElements);
    WorkingBytes bytes(context, checkedProduct(chunkCount, elementBytes_));
    std::size_t written = 0;
    while (written < values.size()) {
        const auto step = std::min(chunkCount, values.size() - written);
        const auto slice = std::span(bytes.data).first(step * elementBytes_);
        member_.read(input, context.resident, offset + written * elementBytes_, slice);
        const Bytes payload(slice);
        for (std::size_t index = 0; index < step; ++index) {
            const auto at = index * elementBytes_;
            if (elementBytes_ == sizeof(float)) {
                values[written + index] = payload.read<float>(at, little_);
            } else {
                const auto value = payload.read<double>(at, little_);
                require(std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max(),
                        "Nonfinite/out-of-range float64 Gaussian parameter");
                values[written + index] = static_cast<float>(value);
            }
        }
        written += step;
    }
}
}
