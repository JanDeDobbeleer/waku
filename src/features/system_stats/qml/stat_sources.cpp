#include "features/system_stats/qml/stat_sources.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <limits>

#include "features/system_stats/battery_history.h"

namespace waku::system_stats {

Memory::Memory(QObject* parent) : Memory(createMemoryDataSource(), parent) {}

Memory::Memory(std::shared_ptr<MemoryDataSource> source, QObject* parent)
    : kernel::StatSource(parent), source_(std::move(source)) {}

void Memory::sample() {
  sampleAsync(source_, [this](MemorySample s) {
    sample_ = s;
    recordHistory(s.percent);
  });
}

Cpu::Cpu(QObject* parent) : Cpu(createCpuDataSource(), parent) {}

Cpu::Cpu(std::shared_ptr<CpuDataSource> source, QObject* parent)
    : kernel::StatSource(parent), source_(std::move(source)) {}

QVariantList Cpu::perCore() const {
  QVariantList list;
  for (double v : sample_.percentPerCore) list << v;
  return list;
}

double Cpu::temperature() const {
  return sample_.temperature.value_or(std::numeric_limits<double>::quiet_NaN());
}

void Cpu::sample() {
  sampleAsync(source_, [this](CpuSample s) {
    sample_ = std::move(s);
    recordHistory(sample_.percent);
  });
}

Battery::Battery(QObject* parent) : Battery(createBatteryDataSource(), parent) {}

Battery::Battery(std::shared_ptr<BatteryDataSource> source, QObject* parent)
    : kernel::StatSource(parent), source_(std::move(source)) {}

Battery::~Battery() {
  if (!historyProcess_) return;
  disconnect(historyProcess_, nullptr, this, nullptr);
  historyProcess_->kill();
  historyProcess_->waitForFinished(2000);
}

void Battery::sample() {
  sampleAsync(source_, [this](std::optional<BatterySample> s) {
    available_ = s.has_value();
    if (s) sample_ = std::move(*s);
  });
}

void Battery::refreshHistory() {
  if (historyProcess_) return;
  auto dir = std::make_shared<QTemporaryDir>();
  if (!dir->isValid()) return;
  const QString output = dir->filePath(QStringLiteral("battery.xml"));
  auto* process = new QProcess(this);
  historyProcess_ = process;
  historyDir_ = dir;
  process->setStandardOutputFile(QProcess::nullDevice());
  process->setStandardErrorFile(QProcess::nullDevice());
  const auto cleanup = [this, process] {
    if (historyProcess_ != process) return;
    historyProcess_ = nullptr;
    historyDir_.reset();
    process->deleteLater();
  };
  connect(process, &QProcess::errorOccurred, this, [cleanup](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart) cleanup();
  });
  connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
          [this, output, cleanup](int code, QProcess::ExitStatus status) {
            if (status == QProcess::NormalExit && code == 0) {
              QFile file(output);
              if (file.open(QIODevice::ReadOnly)) {
                const QVariantMap data =
                    parseBatteryHistory(file.readAll(), QDateTime::currentDateTimeUtc());
                if (!data.isEmpty()) {
                  batteryHistory_ = data;
                  emit batteryHistoryChanged();
                }
              }
            }
            cleanup();
          });
  const QString systemRoot = qEnvironmentVariable("SystemRoot");
  if (systemRoot.isEmpty()) {
    cleanup();
    return;
  }
  process->start(
      QDir(systemRoot).filePath(QStringLiteral("System32/powercfg.exe")),
      {QStringLiteral("/batteryreport"), QStringLiteral("/xml"), QStringLiteral("/duration"),
       QStringLiteral("1"), QStringLiteral("/output"), output});
  QTimer::singleShot(30000, process, [process] {
    if (process->state() != QProcess::NotRunning) process->kill();
  });
}

Gpu::Gpu(QObject* parent) : Gpu(createGpuDataSource(), parent) {}

Gpu::Gpu(std::shared_ptr<GpuDataSource> source, QObject* parent)
    : kernel::StatSource(parent), source_(std::move(source)) {}

double Gpu::memoryPercent() const {
  if (sample_.memoryTotal == 0) return 0;
  return std::min(100.0, 100.0 * static_cast<double>(sample_.memoryUsed) /
                             static_cast<double>(sample_.memoryTotal));
}

double Gpu::temperature() const {
  return sample_.temperature.value_or(std::numeric_limits<double>::quiet_NaN());
}

void Gpu::sample() {
  sampleAsync(source_, [this](GpuSample s) {
    sample_ = std::move(s);
    recordHistory(sample_.percent);
  });
}

Disks::Disks(QObject* parent) : Disks(createDiskDataSource(), parent) {}

Disks::Disks(std::shared_ptr<DiskDataSource> source, QObject* parent)
    : kernel::StatSource(parent), source_(std::move(source)) {}

void Disks::sample() {
  sampleAsync(source_, [this](std::vector<DiskSample> samples) {
    disks_.clear();
    primary_.clear();
    for (const DiskSample& disk : samples) {
      QVariantMap map{{QStringLiteral("mount"), QString::fromStdString(disk.mount)},
                      {QStringLiteral("name"), QString::fromStdString(disk.name)},
                      {QStringLiteral("fileSystem"), QString::fromStdString(disk.fileSystem)},
                      {QStringLiteral("total"), static_cast<qlonglong>(disk.total)},
                      {QStringLiteral("free"), static_cast<qlonglong>(disk.free)},
                      {QStringLiteral("used"), static_cast<qlonglong>(disk.used)},
                      {QStringLiteral("perc"), disk.percent},
                      {QStringLiteral("percent"), disk.percent},
                      {QStringLiteral("hasRoot"), disk.system},
                      {QStringLiteral("system"), disk.system},
                      {QStringLiteral("removable"), disk.removable}};
      if (disk.system) primary_ = map;
      disks_.append(map);
    }
  });
}

}  // namespace waku::system_stats
