#include "model_npy.hpp"
#include "model_decode_internal.hpp"
#include <charconv>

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
    bool hasOrder = false;
    parser.expect("{");
    while (!parser.consume("}")) {
        const auto name = parser.quoted();
        parser.expect(":");
        if (name == "descr" && result.descriptor.empty()) {
            result.descriptor = parser.quoted();
        } else if (name == "shape" && result.shape.empty()) {
            result.shape = parser.shape();
        } else if (name == "fortran_order" && !hasOrder) {
            parser.expect("False");
            hasOrder = true;
        } else {
            throw std::runtime_error("Unexpected or duplicate NumPy array header field");
        }
        if (!parser.consume(",")) {
            parser.expect("}");
            break;
        }
    }
    require(hasOrder && !result.shape.empty() && parser.atEnd(), "Invalid NumPy array header fields");
    return result;
}
}

NpyArray::NpyArray(IAssetStream& input,
                   const ZipDirectory& directory,
                   const ZipMember& member,
                   DecodeContext& context)
    : member_(member, zipPayload(input, directory, member)) {
    std::array<std::byte, 12> data{};
    member_.read(input, context.resident, 0, data);
    require(std::string_view(reinterpret_cast<const char*>(data.data()), 6) == "\x93NUMPY",
            "Invalid NumPy array magic");
    const Bytes prefix(data);
    const auto version = prefix.u8(6);
    require(version >= 1 && version <= 3 && prefix.u8(7) == 0, "Unsupported NumPy array version");
    const auto start = version == 1 ? 10uz : data.size();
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
    WorkingBytes bytes(context, checkedProduct(values.size(), elementBytes_));
    member_.read(input, context.resident, offset, bytes.data);
    const Bytes payload(bytes.data);
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto at = index * elementBytes_;
        values[index] = elementBytes_ == sizeof(float)
                            ? payload.read<float>(at, little_)
                            : static_cast<float>(payload.read<double>(at, little_));
    }
}
}
