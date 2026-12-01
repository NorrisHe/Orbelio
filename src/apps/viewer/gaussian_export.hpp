#pragma once

#include <orbelio/core/scene_loader.hpp>
#include <orbelio/core/types.hpp>
#include <QStringList>

namespace orbelio {
QString exportGaussianPly(const QString& destination,
                          const QStringList& sourcePaths,
                          const QString& plyFrame,
                          const FrameState& frame,
                          const SceneLoader::ExportReader& read,
                          std::stop_token stop);
}
