#pragma once

#include "model_zip.hpp"
#include <orbelio/core/camera.hpp>
#include <orbelio/core/frame_sequence.hpp>

namespace orbelio::detail {
struct DecodeContext;
bool isDynamicGaussianArchive(const ZipDirectory& directory);
FrameSequence readDynamicGaussianArchive(IAssetStream& input,
                                         const ZipDirectory& directory,
                                         std::string_view asset,
                                         DecodeContext& context);
CameraState dynamicGaussianOpeningCamera();
}
