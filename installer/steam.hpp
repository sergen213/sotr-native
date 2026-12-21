#pragma once
#include <QStringList>

namespace installer {
bool isNativeGame(const QString& root);
QStringList findGames();
}
