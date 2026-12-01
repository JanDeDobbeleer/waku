#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QVariantMap>

namespace waku::system_stats {

QVariantMap parseBatteryHistory(const QByteArray& xml, const QDateTime& now);

}  // namespace waku::system_stats
