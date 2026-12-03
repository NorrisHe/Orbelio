#pragma once

#include <orbelio/core/ply_sequence.hpp>
#include <orbelio/core/types.hpp>
#include <QString>

namespace orbelio {
struct GaussianEditFile {
    std::shared_ptr<const GaussianEditDocument> document;
    QString error;
};

GaussianEditFile loadGaussianEdits(const QString& path,
                                   const FrameSequence* sequence,
                                   std::size_t sourceCount);
QString saveGaussianEdits(const QString& path,
                          const FrameSequence* sequence,
                          const GaussianEditDocument* document);
}
