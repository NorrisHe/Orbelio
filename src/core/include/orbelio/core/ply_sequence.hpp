#pragma once

#include "frame_sequence.hpp"

namespace orbelio {
using PlySequence = FrameSequence;

bool isPlySequence(std::span<const std::byte> bytes, std::string_view asset);
PlySequence decodePlySequence(std::span<const std::byte> bytes,
                              std::string_view asset,
                              const MemoryBudget& resident);
}
