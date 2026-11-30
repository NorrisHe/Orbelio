#pragma once

#include <orbelio/core/camera.hpp>
#include <QString>

namespace orbelio {
std::optional<CameraState> savedOpeningCamera(const QString& modelPath);
std::optional<CameraState> authoredOpeningCamera(const QString& modelPath);
bool setSavedOpeningCamera(const QString& modelPath, const std::optional<CameraState>& camera);
}
