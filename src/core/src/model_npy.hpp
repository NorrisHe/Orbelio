#pragma once

#include "model_zip.hpp"
#include <span>

namespace orbelio::detail {
struct DecodeContext;

class NpyArray {
public:
    NpyArray(IAssetStream& input,
             const ZipDirectory& directory,
             const ZipMember& member,
             DecodeContext& context);

    std::span<const std::size_t> shape() const { return shape_; }

    void read(IAssetStream& input, DecodeContext& context, std::size_t first, std::span<float> values) const;

private:
    ZipArrayStream member_;
    std::size_t dataOffset_ = 0;
    std::size_t count_ = 0;
    std::size_t elementBytes_ = 0;
    bool little_ = true;
    std::vector<std::size_t> shape_;
};
}
