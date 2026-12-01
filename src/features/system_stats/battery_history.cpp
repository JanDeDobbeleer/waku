#include "features/system_stats/battery_history.h"

#include <QVariantList>
#include <QXmlStreamReader>
#include <algorithm>
#include <array>

namespace waku::system_stats {

QVariantMap parseBatteryHistory(const QByteArray& xml, const QDateTime& now) {
  struct Hour {
    double level = -1;
    double sampleAt = -1;
    bool measured = false;
    double used = 0;
    double active = 0;
    double plugged = 0;
  };
  std::array<Hour, 24> hours{};
  const qint64 nowSeconds = now.toSecsSinceEpoch();
  const qint64 start = nowSeconds - 24 * 3600;

  QXmlStreamReader reader(xml);
  bool inRecentUsage = false;
  bool hasSample = false;
  while (!reader.atEnd()) {
    reader.readNext();
    if (reader.isStartElement() && reader.name() == QStringLiteral("RecentUsage")) {
      inRecentUsage = true;
      continue;
    }
    if (reader.isEndElement() && reader.name() == QStringLiteral("RecentUsage")) {
      inRecentUsage = false;
      continue;
    }
    if (!inRecentUsage || !reader.isStartElement() || reader.name() != QStringLiteral("UsageEntry"))
      continue;

    const auto attrs = reader.attributes();
    const QDateTime timestamp =
        QDateTime::fromString(attrs.value(QStringLiteral("Timestamp")).toString(), Qt::ISODate);
    bool durationOk = false;
    const qulonglong ticks = attrs.value(QStringLiteral("Duration")).toULongLong(&durationOk);
    bool capacityOk = false;
    const double capacity = attrs.value(QStringLiteral("ChargeCapacity")).toDouble(&capacityOk);
    bool fullOk = false;
    const double full = attrs.value(QStringLiteral("FullChargeCapacity")).toDouble(&fullOk);
    bool dischargeOk = false;
    const double discharge = attrs.value(QStringLiteral("Discharge")).toDouble(&dischargeOk);
    const bool ac = attrs.value(QStringLiteral("Ac")) == QStringLiteral("1");
    const bool acKnown = ac || attrs.value(QStringLiteral("Ac")) == QStringLiteral("0");
    const bool active = attrs.value(QStringLiteral("EntryType")) == QStringLiteral("Active");
    if (!timestamp.isValid()) continue;
    const qint64 at = timestamp.toSecsSinceEpoch();
    if (at >= start && at <= nowSeconds && capacityOk && fullOk && full > 0) {
      const auto index = static_cast<std::size_t>((at - start) / 3600);
      if (index < hours.size()) {
        if (at >= hours[index].sampleAt) {
          hours[index].level = std::clamp(capacity / full, 0.0, 1.0);
          hours[index].sampleAt = at;
          hours[index].measured = true;
        }
        hasSample = true;
      }
    }
    if (!durationOk || ticks > 7ULL * 24 * 3600 * 10000000) continue;
    const double duration = static_cast<double>(ticks) / 10000000.0;
    if (duration <= 0) continue;
    const double end = std::min(static_cast<double>(nowSeconds), at + duration);
    for (std::size_t i = 0; i < hours.size(); ++i) {
      const double hourStart = static_cast<double>(start + static_cast<qint64>(i) * 3600);
      const double overlap = std::max(
          0.0, std::min(end, hourStart + 3600) - std::max(static_cast<double>(at), hourStart));
      if (overlap <= 0) continue;
      if (active) hours[i].active += overlap;
      if (ac) hours[i].plugged += overlap;
      if (acKnown && !ac && dischargeOk && discharge > 0 && fullOk && full > 0)
        hours[i].used += discharge / full * overlap / duration * 100;
      const double sampleAt = std::min(end, hourStart + 3600);
      if (acKnown && !ac && capacityOk && dischargeOk && discharge >= 0 && fullOk && full > 0 &&
          sampleAt > hours[i].sampleAt) {
        hours[i].level =
            std::clamp((capacity - discharge * (sampleAt - at) / duration) / full, 0.0, 1.0);
        hours[i].sampleAt = sampleAt;
        hours[i].measured = false;
        hasSample = true;
      }
    }
  }
  if (reader.hasError() || !hasSample) return {};

  QVariantList columns;
  double active = 0;
  double used = 0;
  for (const Hour& hour : hours) {
    columns << QVariantMap{{QStringLiteral("level"), hour.level},
                           {QStringLiteral("measured"), hour.measured},
                           {QStringLiteral("plugged"), std::min(3600.0, hour.plugged)}};
    active += hour.active;
    used += hour.used;
  }
  return {{QStringLiteral("columns"), columns},
          {QStringLiteral("activeSeconds"), active},
          {QStringLiteral("usedPercent"), used}};
}

}  // namespace waku::system_stats
