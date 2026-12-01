#pragma once

#include <QByteArray>
#include <QString>
#include <vector>

#include "features/tiling/tiling_model.h"

namespace waku::tiling {

struct SavedWindow {
  WindowId hwnd = 0;
  std::uint32_t processId = 0;
  std::uint64_t processStart = 0;
  QString className;
};

struct SavedSlot {
  std::vector<SavedWindow> windows;
  WindowId top = 0;
};

struct SavedWorkspace {
  WorkspaceKey key;
  std::vector<SavedSlot> groups;
};

using SavedOrder = std::vector<SavedWorkspace>;

class TilingOrderStore {
 public:
  explicit TilingOrderStore(QString path);
  SavedOrder load() const;
  bool save(const SavedOrder& order) const;

 private:
  QString path_;
  mutable QByteArray lastSaved_;
};

bool matchesSavedWindow(const SavedWindow& saved, const WindowFacts& facts);

}  // namespace waku::tiling
