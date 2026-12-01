#include <gtest/gtest.h>

#include "features/system_stats/battery_history.h"

namespace waku::system_stats {

TEST(BatteryHistory, AggregatesMeasurementsAndSplitsSessionsAcrossHours) {
  const QByteArray xml = R"(
<BatteryReport xmlns="http://schemas.microsoft.com/battery/2012"><RecentUsage>
<UsageEntry Timestamp="2026-01-02T10:30:00Z" Duration="72000000000" Ac="0"
 EntryType="Active" ChargeCapacity="80000" FullChargeCapacity="100000" Discharge="10000"/>
<UsageEntry Timestamp="2026-01-02T12:30:00Z" Duration="18000000000" Ac="1"
 EntryType="Active" ChargeCapacity="70000" FullChargeCapacity="100000" Discharge="0"/>
</RecentUsage></BatteryReport>)";
  const QDateTime now = QDateTime::fromString(QStringLiteral("2026-01-02T13:00:00Z"), Qt::ISODate);
  const QVariantMap result = parseBatteryHistory(xml, now);
  const QVariantList columns = result.value(QStringLiteral("columns")).toList();
  ASSERT_EQ(columns.size(), 24);
  EXPECT_NEAR(columns[21].toMap().value(QStringLiteral("level")).toDouble(), 0.775, 0.00001);
  EXPECT_NEAR(columns[22].toMap().value(QStringLiteral("level")).toDouble(), 0.725, 0.00001);
  EXPECT_DOUBLE_EQ(columns[23].toMap().value(QStringLiteral("level")).toDouble(), 0.7);
  EXPECT_DOUBLE_EQ(columns[23].toMap().value(QStringLiteral("plugged")).toDouble(), 1800);
  EXPECT_DOUBLE_EQ(result.value(QStringLiteral("activeSeconds")).toDouble(), 9000);
  EXPECT_DOUBLE_EQ(result.value(QStringLiteral("usedPercent")).toDouble(), 10);
}

TEST(BatteryHistory, RejectsInvalidAndEmptyReports) {
  const auto now = QDateTime::currentDateTimeUtc();
  EXPECT_TRUE(parseBatteryHistory("<RecentUsage>", now).isEmpty());
  EXPECT_TRUE(parseBatteryHistory("<BatteryReport><RecentUsage/></BatteryReport>", now).isEmpty());
}

TEST(BatteryHistory, ClipsUsageToTheRollingDay) {
  const QByteArray xml = R"(
<BatteryReport><RecentUsage>
<UsageEntry Timestamp="2026-01-01T12:30:00Z" Duration="72000000000" Ac="0"
 EntryType="Active" ChargeCapacity="80000" FullChargeCapacity="100000" Discharge="10000"/>
</RecentUsage></BatteryReport>)";
  const QDateTime now = QDateTime::fromString(QStringLiteral("2026-01-02T13:00:00Z"), Qt::ISODate);
  const QVariantMap result = parseBatteryHistory(xml, now);
  EXPECT_DOUBLE_EQ(result.value(QStringLiteral("activeSeconds")).toDouble(), 5400);
  EXPECT_DOUBLE_EQ(result.value(QStringLiteral("usedPercent")).toDouble(), 7.5);
}

}  // namespace waku::system_stats
