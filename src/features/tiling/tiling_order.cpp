#include "features/tiling/tiling_order.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "kernel/qt/file_write.h"

namespace waku::tiling {
namespace {

QString number(std::uint64_t value) { return QString::number(value); }

std::uint64_t readNumber(const QJsonValue& value) {
  bool ok = false;
  const std::uint64_t result = value.toString().toULongLong(&ok);
  return ok ? result : 0;
}

}  // namespace

TilingOrderStore::TilingOrderStore(QString path) : path_(std::move(path)) {}

bool matchesSavedWindow(const SavedWindow& saved, const WindowFacts& facts) {
  return saved.hwnd == facts.hwnd && saved.processId != 0 && saved.processStart != 0 &&
         saved.processId == facts.processId && saved.processStart == facts.processStart &&
         saved.className == facts.className;
}

SavedOrder TilingOrderStore::load() const {
  QFile file(path_);
  if (!file.open(QIODevice::ReadOnly)) return {};
  lastSaved_ = file.readAll();
  const QJsonDocument document = QJsonDocument::fromJson(lastSaved_);
  const QJsonObject root = document.object();
  if (root.value(QStringLiteral("version")).toInt() != 1) return {};
  SavedOrder order;
  for (const QJsonValue& workspaceValue : root.value(QStringLiteral("workspaces")).toArray()) {
    const QJsonObject object = workspaceValue.toObject();
    SavedWorkspace workspace;
    workspace.key.monitor =
        static_cast<MonitorId>(readNumber(object.value(QStringLiteral("monitor"))));
    workspace.key.desktop = object.value(QStringLiteral("desktop")).toString();
    if (!workspace.key.monitor) continue;
    for (const QJsonValue& slotValue : object.value(QStringLiteral("slots")).toArray()) {
      const QJsonObject slotObject = slotValue.toObject();
      SavedSlot slot;
      slot.top = static_cast<WindowId>(readNumber(slotObject.value(QStringLiteral("top"))));
      for (const QJsonValue& windowValue : slotObject.value(QStringLiteral("windows")).toArray()) {
        const QJsonObject window = windowValue.toObject();
        SavedWindow saved;
        saved.hwnd = static_cast<WindowId>(readNumber(window.value(QStringLiteral("hwnd"))));
        saved.processId =
            static_cast<std::uint32_t>(readNumber(window.value(QStringLiteral("processId"))));
        saved.processStart = readNumber(window.value(QStringLiteral("processStart")));
        saved.className = window.value(QStringLiteral("class")).toString();
        if (saved.hwnd && saved.processId && saved.processStart && !saved.className.isEmpty()) {
          slot.windows.push_back(std::move(saved));
        }
      }
      if (!slot.windows.empty()) workspace.groups.push_back(std::move(slot));
    }
    if (!workspace.groups.empty()) order.push_back(std::move(workspace));
  }
  return order;
}

bool TilingOrderStore::save(const SavedOrder& order) const {
  QJsonArray workspaces;
  for (const SavedWorkspace& workspace : order) {
    QJsonArray groups;
    for (const SavedSlot& slot : workspace.groups) {
      QJsonArray windows;
      for (const SavedWindow& window : slot.windows) {
        windows.append(QJsonObject{{QStringLiteral("hwnd"), number(window.hwnd)},
                                   {QStringLiteral("processId"), number(window.processId)},
                                   {QStringLiteral("processStart"), number(window.processStart)},
                                   {QStringLiteral("class"), window.className}});
      }
      groups.append(QJsonObject{{QStringLiteral("top"), number(slot.top)},
                                {QStringLiteral("windows"), windows}});
    }
    workspaces.append(QJsonObject{{QStringLiteral("monitor"), number(workspace.key.monitor)},
                                  {QStringLiteral("desktop"), workspace.key.desktop},
                                  {QStringLiteral("slots"), groups}});
  }
  const QJsonObject root{{QStringLiteral("version"), 1},
                         {QStringLiteral("workspaces"), workspaces}};
  const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Compact);
  if (data == lastSaved_) return true;
  if (!kernel::writeFileAtomic(path_, data)) return false;
  lastSaved_ = data;
  return true;
}

}  // namespace waku::tiling
