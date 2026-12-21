#pragma once

#include <QString>

namespace installer {
inline constexpr auto imageName = "SOTR-Native-Installer-x86_64.AppImage";
QString install(const QString& root, const QString& payload, const QString& appImage);
}
