#pragma once

#include <QByteArray>
#include <QString>

class QNetworkAccessManager;

namespace installer {

int checkUpdate(const QString& root, const QByteArray& publicPem);
int applyUpdate(const QString& root, const QByteArray& publicPem);

namespace detail {
int checkUpdate(const QString& root, const QByteArray& publicPem, QNetworkAccessManager& network);
}

}
