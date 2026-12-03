#pragma once

#include "asset_reader.hpp"
#include "static_scene.hpp"
#include <string>
#include <vector>

namespace orbelio {
struct SequenceFrame {
    double timestampSeconds = 0;
    std::string asset;
};

class IndexedFrameSource {
public:
    virtual ~IndexedFrameSource() = default;
    virtual std::string_view asset() const = 0;
    virtual StaticScene read(IAssetStream& input,
                             const ModelLimits& limits,
                             const MemoryBudget& resident,
                             std::size_t index) const = 0;
};

struct FrameSequence {
    MemoryBudget::Reservation memory;
    std::vector<SequenceFrame> frames;
    std::shared_ptr<const IndexedFrameSource> source;
    double endTimeSeconds = 0;
    std::size_t trackedGaussians = 0;

    std::string_view assetAt(std::size_t index) const {
        return source ? source->asset() : frames.at(index).asset;
    }

    std::size_t frameAt(double time) const;
    double clampTime(double time) const;
    double advance(double time, double seconds, bool loop) const;
};

}
