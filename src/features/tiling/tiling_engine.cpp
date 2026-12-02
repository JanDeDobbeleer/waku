#include "features/tiling/tiling_engine.h"

#include <QDebug>
#include <QScopedValueRollback>
#include <QTimer>
#include <algorithm>
#include <cstdlib>
#include <exception>

#include "features/tiling/layouts.h"
#include "features/tiling/tiling_rules.h"

namespace waku::tiling {
namespace {

// After a Cloaked event the engine waits this long to tell "the window was cloaked by a desktop
// switch" from "the window cloaked itself": the registry value that names the shown desktop may
// trail the event.
constexpr int kCloakSettleMs = 150;
// A window counts as moved by the user when any edge of its visible bounds is further than this
// from where the tiler left it (rounding and DPI jitter stay below it).
constexpr int kMovedTolerance = 2;

bool differs(const QRect& a, const QRect& b) {
  return std::abs(a.x() - b.x()) > kMovedTolerance || std::abs(a.y() - b.y()) > kMovedTolerance ||
         std::abs(a.width() - b.width()) > kMovedTolerance ||
         std::abs(a.height() - b.height()) > kMovedTolerance;
}

class QtScheduler final : public Scheduler {
 public:
  void after(int ms, std::function<void()> task) override {
    QTimer::singleShot(ms, [task = std::move(task)] { task(); });
  }
};

}  // namespace

std::unique_ptr<Scheduler> makeQtScheduler() { return std::make_unique<QtScheduler>(); }

TilingEngine::TilingEngine(WindowPlacer& placer, Scheduler& scheduler, TilingOrderStore* orderStore)
    : placer_(placer), scheduler_(scheduler), orderStore_(orderStore) {}

TilingEngine::~TilingEngine() {
  try {
    if (running_ && initialPending_.empty()) saveOrder();
  } catch (...) {
    qWarning() << "tiling: could not save window order";
  }
}

void TilingEngine::defer(int ms, std::function<void()> task) {
  std::weak_ptr<bool> weak = alive_;
  scheduler_.after(ms, [this, weak, task = std::move(task)] {
    if (weak.expired()) return;
    try {
      task();
    } catch (const std::exception& e) {
      qWarning().noquote() << "tiling: task failed:" << e.what();
    } catch (...) {
      qWarning() << "tiling: task failed";
    }
  });
}

void TilingEngine::setSettings(const TilingSettings& settings) {
  const bool layoutChanged = settings.layout != settings_.layout;
  const bool ratioChanged = settings.ratio != settings_.ratio;
  settings_ = settings;
  if (!running_) return;
  if (layoutChanged) model_.clearLayouts();
  if (ratioChanged) model_.clearRatios();
  retileAll();
}

void TilingEngine::start() {
  if (running_) return;
  running_ = true;
  currentDesktop_ = placer_.currentDesktop();
  savedOrder_ = orderStore_ ? orderStore_->load() : SavedOrder{};
  // Let the shell finish setting its rules before taking over existing windows.
  const std::vector<WindowId> candidates = placer_.candidates();
  if (orderStore_) initialPending_.insert(candidates.begin(), candidates.end());
  for (const WindowId hwnd : candidates) {
    opening_.insert(hwnd);
    scheduleEvaluate(hwnd, 0, 0, false, true);
  }
  if (initialPending_.empty()) finishInitialScan();
  retileAll();
}

void TilingEngine::stop() {
  if (running_ && initialPending_.empty()) saveOrder();
  running_ = false;
  paused_ = false;
  model_.clear();
  ignored_.clear();
  pending_.clear();
  initialPending_.clear();
  temporarilyMissing_.clear();
  orderSaveScheduled_ = false;
  savedOrder_.clear();
  opening_.clear();
  restoreBeforeTile_.clear();
  moving_.clear();
  placed_.clear();
  resizeDrags_.clear();
  clamped_.clear();
  wasTop_.clear();
  retiles_.clear();
  flushScheduled_ = false;
  currentDesktop_.clear();
  alive_ = std::make_shared<bool>(true);  // the old token expires with its deferred tasks
}

// --- events

void TilingEngine::handle(const WindowEvent& event) {
  if (!running_ || event.hwnd == 0) return;
  const WindowId hwnd = event.hwnd;
  switch (event.kind) {
    case EventKind::Show:
    case EventKind::MinimizeEnd: {
      // Tooltips, menus and other transient windows show all the time: skip those that were
      // rejected for good.
      if (model_.contains(hwnd)) break;
      if (model_.isFloating(hwnd)) {
        temporarilyMissing_.insert(hwnd);
        model_.setFloating(hwnd, false);
      }
      const auto rejected = ignored_.find(hwnd);
      if (rejected != ignored_.end() && rejected->second == Ignored::Lasting) break;
      // A window that opens maximized (the app restores its last state) is not the user's
      // request for the full monitor: restore it once it is ready, like the startup scan does.
      if (event.kind == EventKind::MinimizeEnd || rejected == ignored_.end()) {
        opening_.insert(hwnd);
      }
      scheduleEvaluate(hwnd, 0, 0, false);
      break;
    }
    case EventKind::NameChange: {
      // Frequent (terminals and browsers rename their windows all the time): look again only at a
      // window that is new to the tiler or was rejected for want of a title.
      if (model_.contains(hwnd) || model_.isFloating(hwnd)) break;
      const auto rejected = ignored_.find(hwnd);
      if (rejected != ignored_.end() && rejected->second != Ignored::Untitled) break;
      scheduleEvaluate(hwnd, 0, 0, false);
      break;
    }
    case EventKind::Uncloaked:
      refreshDesktop();
      if (const auto key = model_.keyOf(hwnd)) {
        requestRetile(*key);
      } else {
        scheduleEvaluate(hwnd, 0, 0, false);
      }
      break;
    case EventKind::Cloaked:
      if (model_.contains(hwnd)) defer(kCloakSettleMs, [this, hwnd] { onCloaked(hwnd); });
      break;
    case EventKind::Hide: {
      if (!model_.contains(hwnd)) break;  // most hides are of windows the tiler never held
      const std::optional<WindowFacts> facts = placer_.state(hwnd);
      if (facts && facts->visible) break;  // a hide of a child or a transient state
      saveOrder();
      temporarilyMissing_.insert(hwnd);
      forget(hwnd, false);
      break;
    }
    case EventKind::Destroy:
      temporarilyMissing_.erase(hwnd);
      forget(hwnd, true);
      ignored_.erase(hwnd);
      pending_.erase(hwnd);
      break;
    case EventKind::MinimizeStart:
      if (model_.contains(hwnd)) {
        saveOrder();
        temporarilyMissing_.insert(hwnd);
      } else if (model_.isFloating(hwnd)) {
        temporarilyMissing_.insert(hwnd);
      }
      forget(hwnd, false);
      break;
    case EventKind::MoveSizeStart:
      onMoveSizeStart(hwnd);
      break;
    case EventKind::MoveSizeEnd:
      onMoveSizeEnd(hwnd);
      break;
    case EventKind::LocationChange:
      onLocationChange(hwnd);
      break;
    case EventKind::Foreground:
      refreshDesktop();
      // A window that is under the top of its stack (alt-tab, the taskbar) takes the top.
      if (model_.raiseInStack(hwnd)) {
        if (const auto key = model_.keyOf(hwnd)) requestRetile(*key);
      }
      break;
  }
}

void TilingEngine::onCloaked(WindowId hwnd) {
  if (!running_ || !model_.contains(hwnd)) return;
  refreshDesktop();
  const std::optional<WindowFacts> facts = placer_.query(hwnd);
  if (!facts) {
    forget(hwnd, true);
    return;
  }
  if (!facts->cloaked) return;
  // Cloaked because its desktop is not the shown one. A desktop switch cloaks every window of the
  // desktop it leaves: those keep their place in that desktop's stack. A window that was filed
  // under the shown desktop and now belongs to another was moved away (Task View, `wakuc desktop
  // move`): it leaves this stack and the others fill the gap.
  if (!facts->desktopId.isEmpty() && !currentDesktop_.isEmpty() &&
      facts->desktopId != currentDesktop_) {
    const std::optional<WorkspaceKey> key = model_.keyOf(hwnd);
    if (key && key->desktop == currentDesktop_) forget(hwnd, false);
    return;
  }
  forget(hwnd, false);
}

void TilingEngine::onMoveSizeStart(WindowId hwnd) {
  if (!model_.contains(hwnd)) return;
  moving_.insert(hwnd);
  const std::optional<WindowFacts> facts = placer_.state(hwnd);
  if (!facts) return;
  // The bounds now are what the end is compared with: a clamped window counts as unmoved.
  placed_[hwnd] = facts->rect;
  const std::optional<WorkspaceKey> key = model_.keyOf(hwnd);
  if (!key || paused_ ||
      canonicalLayout(model_.layout(*key, settings_.layout)) != QLatin1String("mainStack")) {
    return;
  }
  const std::vector<WindowId> active = activeWindows(*key);
  const auto at = std::find(active.begin(), active.end(), hwnd);
  if (at == active.end()) return;
  const QRect area = placer_.workArea(key->monitor);
  if (area.isEmpty()) return;
  ResizeDrag drag;
  drag.key = *key;
  drag.startRect = facts->rect;
  drag.area = area;
  drag.active = active;
  drag.slotRects = slotsFor(*key, area, active);
  drag.initialRatio = model_.view(*key).ratio;
  drag.initialWeights = model_.view(*key).weights;
  drag.gap = std::clamp(
      settings_.gap, 0,
      std::min(area.width(), area.height()) / (2 * (static_cast<int>(active.size()) + 1)));
  resizeDrags_[hwnd] = std::move(drag);
}

void TilingEngine::onMoveSizeEnd(WindowId hwnd) {
  if (!moving_.count(hwnd)) return;
  // The final bounds can be newer than the last location event, or the only sample.
  onLocationChange(hwnd);
  moving_.erase(hwnd);
  const auto drag = resizeDrags_.find(hwnd);
  const bool hasResizeDrag = drag != resizeDrags_.end();
  const bool wasResize = hasResizeDrag && drag->second.resized;
  const QRect startRect = hasResizeDrag ? drag->second.startRect : QRect();
  const std::optional<double> initialRatio =
      hasResizeDrag ? drag->second.initialRatio : std::nullopt;
  const std::map<WindowId, double> initialWeights =
      hasResizeDrag ? drag->second.initialWeights : std::map<WindowId, double>{};
  resizeDrags_.erase(hwnd);
  if (!model_.contains(hwnd)) return;
  if (paused_) return;  // nothing was placed, so there is nothing to compare with
  const std::optional<WindowFacts> facts = placer_.state(hwnd);
  const std::optional<WorkspaceKey> key = model_.keyOf(hwnd);
  if (!facts) {
    forget(hwnd, true);
    return;
  }
  const bool sizeChanged =
      hasResizeDrag && (std::abs(startRect.width() - facts->rect.width()) > kMovedTolerance ||
                        std::abs(startRect.height() - facts->rect.height()) > kMovedTolerance);
  const bool cancelled = hasResizeDrag && wasResize && !differs(startRect, facts->rect);
  if (cancelled && key) {
    WorkspaceView& view = model_.edit(*key);
    view.ratio = initialRatio;
    view.weights = initialWeights;
  }
  const auto placed = placed_.find(hwnd);
  if (!cancelled && !wasResize && !sizeChanged && placed != placed_.end() &&
      differs(placed->second, facts->rect)) {
    // The user took this window out of the layout.
    saveOrder();
    temporarilyMissing_.insert(hwnd);
    model_.setFloating(hwnd, true);
    placed_.erase(hwnd);
  }
  if (key) requestRetile(*key);  // the others fill the gap, or the window snaps back
}

void TilingEngine::onLocationChange(WindowId hwnd) {
  auto found = resizeDrags_.find(hwnd);
  if (!running_ || found == resizeDrags_.end() || !model_.contains(hwnd)) return;
  const std::optional<WindowFacts> facts = placer_.state(hwnd);
  if (!facts) {
    forget(hwnd, true);
    return;
  }
  ResizeDrag& drag = found->second;
  const QRect& rect = facts->rect;
  if (std::abs(drag.startRect.width() - rect.width()) > kMovedTolerance ||
      std::abs(drag.startRect.height() - rect.height()) > kMovedTolerance) {
    drag.resized = true;
  }
  if (paused_ || !drag.resized || drag.slotRects.size() != drag.active.size() ||
      drag.active.size() < 2) {
    return;
  }

  const auto at = std::find(drag.active.begin(), drag.active.end(), hwnd);
  if (at == drag.active.end()) return;
  const size_t index = static_cast<size_t>(at - drag.active.begin());
  const QRect& slot = drag.slotRects[index];
  const QRect& main = drag.slotRects.front();
  const bool mainOnLeft = main.x() < drag.slotRects[1].x();
  const int innerLeft = drag.area.x() + drag.gap;
  const int innerRight = drag.area.x() + drag.area.width() - drag.gap;
  const int usableWidth = innerRight - innerLeft - drag.gap;
  if (usableWidth <= 0) return;

  WorkspaceView& view = model_.edit(drag.key);
  bool changed = false;
  const bool mainBoundaryIsRight = index == 0 ? mainOnLeft : !mainOnLeft;
  const int startEdge =
      mainBoundaryIsRight ? drag.startRect.x() + drag.startRect.width() : drag.startRect.x();
  const int currentEdge = mainBoundaryIsRight ? rect.x() + rect.width() : rect.x();
  if (std::abs(currentEdge - startEdge) > kMovedTolerance) {
    int mainWidth = 0;
    if (index == 0) {
      mainWidth = mainOnLeft ? currentEdge - innerLeft : innerRight - currentEdge;
    } else {
      mainWidth =
          mainOnLeft ? currentEdge - innerLeft - drag.gap : innerRight - currentEdge - drag.gap;
    }
    const double ratio = std::clamp(static_cast<double>(mainWidth) / usableWidth, 0.1, 0.9);
    if (!view.ratio || std::abs(*view.ratio - ratio) > 0.0001) {
      view.ratio = ratio;
      changed = true;
    }
  }

  if (index > 0 && drag.active.size() > 2) {
    std::optional<size_t> above;
    std::optional<size_t> below;
    for (size_t other = 1; other < drag.slotRects.size(); ++other) {
      if (other == index) continue;
      if (drag.slotRects[other].y() + drag.slotRects[other].height() <= slot.y() &&
          (!above || drag.slotRects[other].y() > drag.slotRects[*above].y())) {
        above = other;
      }
      if (drag.slotRects[other].y() >= slot.y() + slot.height() &&
          (!below || drag.slotRects[other].y() < drag.slotRects[*below].y())) {
        below = other;
      }
    }
    const bool bottomMoved =
        below && std::abs((rect.y() + rect.height()) -
                          (drag.startRect.y() + drag.startRect.height())) > kMovedTolerance;
    const bool topMoved = above && std::abs(rect.y() - drag.startRect.y()) > kMovedTolerance;
    if (bottomMoved || topMoved) {
      const size_t neighbor = bottomMoved ? *below : *above;
      const int pairHeight = slot.height() + drag.slotRects[neighbor].height();
      const int desiredHeight =
          bottomMoved ? rect.y() + rect.height() - slot.y() : slot.y() + slot.height() - rect.y();
      if (pairHeight > 1) {
        const double currentWeight = view.weights.count(hwnd) ? view.weights.at(hwnd) : 1.0;
        const WindowId otherWindow = drag.active[neighbor];
        const double otherWeight =
            view.weights.count(otherWindow) ? view.weights.at(otherWindow) : 1.0;
        const double pairWeight = currentWeight + otherWeight;
        const double fraction =
            static_cast<double>(std::clamp(desiredHeight, 1, pairHeight - 1)) / pairHeight;
        const double minWeight = std::max(kMinWeight, pairWeight - kMaxWeight);
        const double maxWeight = std::min(kMaxWeight, pairWeight - kMinWeight);
        if (minWeight <= maxWeight) {
          const double nextWeight = std::clamp(pairWeight * fraction, minWeight, maxWeight);
          const double nextOther = pairWeight - nextWeight;
          if (std::abs(nextWeight - currentWeight) > 0.0001 ||
              std::abs(nextOther - otherWeight) > 0.0001) {
            view.weights[hwnd] = nextWeight;
            view.weights[otherWindow] = nextOther;
            changed = true;
          }
        }
      }
    }
  }
  if (changed) requestRetile(drag.key);
}

// --- evaluation

void TilingEngine::scheduleEvaluate(WindowId hwnd, int ms, int attempt, bool force,
                                    bool initialScan) {
  if (!pending_.insert(hwnd).second) return;
  defer(ms, [this, hwnd, attempt, force, initialScan] {
    // A native query can pump events and queue a replacement evaluation. That evaluation
    // must finish the startup scan too, even when it came from an ordinary window event.
    evaluate(hwnd, attempt, force, initialScan || initialPending_.count(hwnd) != 0);
    if (initialPending_.count(hwnd) && !pending_.count(hwnd)) {
      initialPending_.erase(hwnd);
      if (initialPending_.empty()) finishInitialScan();
    }
  });
}

void TilingEngine::evaluate(WindowId hwnd, int attempt, bool force, bool initialScan) {
  if (!running_) return;
  pending_.erase(hwnd);
  const std::optional<WindowFacts> facts = placer_.query(hwnd);
  if (!facts) {
    forget(hwnd, true);
    ignored_.erase(hwnd);
    return;
  }
  if (model_.contains(hwnd)) return;
  if (model_.isFloating(hwnd) && !force) return;

  const bool opening = opening_.count(hwnd) != 0;
  if ((initialScan || force || opening) && facts->zoomed && !facts->iconic &&
      (!facts->fullscreen || force)) {
    restoreBeforeTile_.insert(hwnd);
  }
  if (facts->iconic) restoreBeforeTile_.erase(hwnd);
  WindowFacts candidate = *facts;
  // Windows on another desktop are cloaked. Remember previously managed ones without placing them.
  if (initialScan && candidate.cloaked && !candidate.desktopId.isEmpty() &&
      candidate.desktopId != currentDesktop_) {
    for (const SavedWorkspace& workspace : savedOrder_) {
      if (workspace.key != keyFor(candidate)) continue;
      for (const SavedSlot& slot : workspace.groups) {
        for (const SavedWindow& saved : slot.windows) {
          if (matchesSavedWindow(saved, candidate)) candidate.cloaked = false;
        }
      }
    }
  }
  if (restoreBeforeTile_.count(hwnd) && facts->zoomed) {
    candidate.zoomed = false;
    // A maximized window can cover the monitor before the app bar reserves its work area.
    candidate.fullscreen = false;
  }
  const Eligibility eligibility =
      classify(candidate, settings_.rules, settings_.selfElevated, force);
  if (eligibility.verdict != Verdict::Retry &&
      !(eligibility.verdict == Verdict::Ignore && eligibility.reason == QLatin1String("cloaked"))) {
    opening_.erase(hwnd);
  }
  switch (eligibility.verdict) {
    case Verdict::Ignore:
      if (eligibility.reason != QStringLiteral("cloaked")) restoreBeforeTile_.erase(hwnd);
      ignored_[hwnd] = eligibility.lasting ? Ignored::Lasting : Ignored::Transient;
      break;
    case Verdict::Float:
      restoreBeforeTile_.erase(hwnd);
      ignored_.erase(hwnd);
      model_.setFloating(hwnd, true);
      break;
    case Verdict::Retry:
      if (attempt < kMaxRetries) {
        scheduleEvaluate(hwnd, kRetryMs, attempt + 1, force, initialScan);
      } else {
        ignored_[hwnd] = eligibility.reason == QLatin1String("untitled") ? Ignored::Untitled
                                                                         : Ignored::Transient;
      }
      break;
    case Verdict::Manage: {
      ignored_.erase(hwnd);
      const WorkspaceKey key = keyFor(*facts);
      if (initialPending_.empty() && temporarilyMissing_.count(hwnd)) saveOrder();
      model_.add(key, hwnd);
      if (initialPending_.empty()) {
        for (const SavedWorkspace& workspace : savedOrder_) {
          if (workspace.key != key) continue;
          for (const SavedSlot& slot : workspace.groups) {
            for (const SavedWindow& saved : slot.windows) {
              if (matchesSavedWindow(saved, *facts)) restoreSavedWorkspace(workspace);
            }
          }
        }
      }
      temporarilyMissing_.erase(hwnd);
      requestRetile(key);
      break;
    }
  }
}

void TilingEngine::forget(WindowId hwnd, bool dropFloat) {
  opening_.erase(hwnd);
  restoreBeforeTile_.erase(hwnd);
  placed_.erase(hwnd);
  clamped_.erase(hwnd);
  moving_.erase(hwnd);
  resizeDrags_.erase(hwnd);
  wasTop_.erase(hwnd);
  const std::optional<WorkspaceKey> key = model_.remove(hwnd);
  if (dropFloat) model_.setFloating(hwnd, false);
  if (key) requestRetile(*key);
}

WorkspaceKey TilingEngine::keyFor(const WindowFacts& facts) const {
  return WorkspaceKey{facts.monitor, facts.desktopId.isEmpty() ? currentDesktop_ : facts.desktopId};
}

void TilingEngine::refreshDesktop() {
  const QString desktop = placer_.currentDesktop();
  if (desktop.isEmpty() || desktop == currentDesktop_) return;
  currentDesktop_ = desktop;
  for (const WorkspaceKey& key : model_.keys()) {
    if (key.desktop == desktop) requestRetile(key);
  }
}

// --- placement

void TilingEngine::retileAll() {
  if (!running_) return;
  for (const WorkspaceKey& key : model_.keys()) {
    if (currentDesktop_.isEmpty() || key.desktop == currentDesktop_) requestRetile(key);
  }
}

void TilingEngine::requestRetile(const WorkspaceKey& key) {
  retiles_.insert(key);
  if (!initialPending_.empty()) return;
  if (flushScheduled_) return;
  flushScheduled_ = true;
  defer(0, [this] { flushRetiles(); });
}

void TilingEngine::flushRetiles() {
  flushScheduled_ = false;
  if (!running_) return;
  const std::set<WorkspaceKey> keys = std::move(retiles_);
  retiles_.clear();
  for (const WorkspaceKey& key : keys) retile(key);
  if (orderStore_ && !orderSaveScheduled_) {
    orderSaveScheduled_ = true;
    defer(200, [this] {
      orderSaveScheduled_ = false;
      if (running_) saveOrder();
    });
  }
}

void TilingEngine::finishInitialScan() {
  for (const SavedWorkspace& workspace : savedOrder_) restoreSavedWorkspace(workspace);
  if (!retiles_.empty())
    requestRetile(*retiles_.begin());
  else
    saveOrder();
}

void TilingEngine::restoreSavedWorkspace(const SavedWorkspace& workspace) {
  std::vector<Slot> groups;
  for (const SavedSlot& savedSlot : workspace.groups) {
    Slot slot;
    for (const SavedWindow& saved : savedSlot.windows) {
      const auto facts = placer_.query(saved.hwnd);
      if (!facts || !matchesSavedWindow(saved, *facts) ||
          model_.keyOf(saved.hwnd) != workspace.key) {
        continue;
      }
      if (saved.hwnd == savedSlot.top) slot.top = slot.windows.size();
      slot.windows.push_back(saved.hwnd);
    }
    if (!slot.windows.empty()) groups.push_back(std::move(slot));
  }
  model_.restoreSlots(workspace.key, groups);
}

void TilingEngine::saveOrder() {
  if (!orderStore_ || !initialPending_.empty()) return;
  if (savingOrder_) {
    if (!orderSaveScheduled_) {
      orderSaveScheduled_ = true;
      defer(0, [this] {
        orderSaveScheduled_ = false;
        if (running_) saveOrder();
      });
    }
    return;
  }
  const QScopedValueRollback guard(savingOrder_, true);
  // Window queries can dispatch nested events that change the model or saved order.
  std::vector<std::pair<WorkspaceKey, std::vector<Slot>>> slotsByWorkspace;
  for (const WorkspaceKey& key : model_.keys()) {
    slotsByWorkspace.emplace_back(key, model_.slotList(key));
  }
  const SavedOrder previousOrder = savedOrder_;
  SavedOrder order;
  for (const auto& [key, workspaceSlots] : slotsByWorkspace) {
    SavedWorkspace workspace;
    workspace.key = key;
    for (const Slot& slot : workspaceSlots) {
      if (slot.windows.empty()) continue;
      SavedSlot savedSlot;
      savedSlot.top = slot.top < slot.windows.size() ? slot.topWindow() : slot.windows.front();
      for (WindowId hwnd : slot.windows) {
        const auto facts = placer_.query(hwnd);
        if (!facts || !facts->processId || !facts->processStart || facts->className.isEmpty())
          continue;
        savedSlot.windows.push_back(
            {hwnd, facts->processId, facts->processStart, facts->className});
      }
      if (!savedSlot.windows.empty()) workspace.groups.push_back(std::move(savedSlot));
    }
    if (!workspace.groups.empty()) order.push_back(std::move(workspace));
  }
  for (const SavedWorkspace& previous : previousOrder) {
    auto workspace = std::find_if(order.begin(), order.end(), [&](const SavedWorkspace& item) {
      return item.key == previous.key;
    });
    if (workspace == order.end()) {
      order.push_back({previous.key, {}});
      workspace = std::prev(order.end());
    }
    const auto findGroup = [&](const SavedSlot& oldSlot) {
      return std::find_if(
          workspace->groups.begin(), workspace->groups.end(), [&](const SavedSlot& current) {
            return std::any_of(
                oldSlot.windows.begin(), oldSlot.windows.end(), [&](const SavedWindow& oldWindow) {
                  return std::any_of(current.windows.begin(), current.windows.end(),
                                     [&](const SavedWindow& window) {
                                       return window.hwnd == oldWindow.hwnd &&
                                              window.processId == oldWindow.processId &&
                                              window.processStart == oldWindow.processStart &&
                                              window.className == oldWindow.className;
                                     });
                });
          });
    };
    for (size_t i = 0; i < previous.groups.size(); ++i) {
      const SavedSlot& oldSlot = previous.groups[i];
      SavedSlot missing;
      missing.top = oldSlot.top;
      for (const SavedWindow& saved : oldSlot.windows) {
        if (model_.contains(saved.hwnd)) continue;
        const auto facts = placer_.query(saved.hwnd);
        if (facts && matchesSavedWindow(saved, *facts) && keyFor(*facts) == previous.key &&
            (facts->iconic || facts->cloaked || !facts->visible || model_.isFloating(saved.hwnd) ||
             temporarilyMissing_.count(saved.hwnd))) {
          missing.windows.push_back(saved);
        }
      }
      if (missing.windows.empty()) continue;
      auto target = findGroup(oldSlot);
      if (target != workspace->groups.end()) {
        for (const SavedWindow& window : missing.windows) {
          auto old =
              std::find_if(oldSlot.windows.begin(), oldSlot.windows.end(),
                           [&](const SavedWindow& item) { return item.hwnd == window.hwnd; });
          auto before = target->windows.end();
          for (++old; old != oldSlot.windows.end(); ++old) {
            before = std::find_if(target->windows.begin(), target->windows.end(),
                                  [&](const SavedWindow& item) { return item.hwnd == old->hwnd; });
            if (before != target->windows.end()) break;
          }
          target->windows.insert(before, window);
        }
        if (std::any_of(missing.windows.begin(), missing.windows.end(),
                        [&](const SavedWindow& w) { return w.hwnd == missing.top; })) {
          target->top = missing.top;
        }
        continue;
      }
      auto before = workspace->groups.end();
      for (size_t j = i + 1; j < previous.groups.size(); ++j) {
        before = findGroup(previous.groups[j]);
        if (before != workspace->groups.end()) break;
      }
      workspace->groups.insert(before, std::move(missing));
    }
  }
  order.erase(
      std::remove_if(order.begin(), order.end(),
                     [](const SavedWorkspace& workspace) { return workspace.groups.empty(); }),
      order.end());
  if (!orderStore_->save(order)) {
    qWarning() << "tiling: could not save window order";
  }
  savedOrder_ = std::move(order);
}

void TilingEngine::retile(const WorkspaceKey& key) {
  if (!running_ || paused_) return;
  // Never place a window of a desktop that is not shown: it is cloaked.
  if (!currentDesktop_.isEmpty() && key.desktop != currentDesktop_) return;
  const std::vector<Slot> order =
      model_.slotList(key);  // a copy: forgetting a window edits the model
  if (order.empty()) return;
  const QRect area = placer_.workArea(key.monitor);
  if (area.isEmpty()) return;

  // Every slot gives one window (its top) to the layout. The windows under the top follow it to
  // the same rectangle.
  std::vector<WindowId> active;
  std::map<WindowId, QRect> current;
  std::map<WindowId, std::vector<WindowId>> beneath;  // top -> the windows under it
  for (const Slot& slot : order) {
    std::vector<WindowId> hidden;
    bool topActive = false;
    for (const WindowId hwnd : slot.windows) {
      const std::optional<WindowFacts> facts = placer_.state(hwnd);
      if (!facts) {
        forget(hwnd, true);
        continue;
      }
      if (!facts->visible) {
        forget(hwnd, false);
        continue;
      }
      if (facts->monitor != 0 && facts->monitor != key.monitor) {
        // Moved to another monitor by something other than a drag (a hotkey, a script).
        const WorkspaceKey moved{facts->monitor, key.desktop};
        model_.add(moved, hwnd);
        placed_.erase(hwnd);
        requestRetile(moved);
        requestRetile(key);
        continue;
      }
      if (facts->iconic || facts->cloaked) continue;
      if (facts->zoomed) {
        if (restoreBeforeTile_.erase(hwnd) != 0) {
          if (placer_.restore(hwnd)) {
            defer(kRetryMs, [this, hwnd] { waitForRestore(hwnd, 0); });
          } else {
            forget(hwnd, false);
            ignored_[hwnd] = Ignored::Lasting;
          }
        }
        continue;
      }
      restoreBeforeTile_.erase(hwnd);
      if (facts->fullscreen) continue;
      current[hwnd] = facts->rect;
      if (hwnd == slot.topWindow()) {
        active.push_back(hwnd);
        topActive = true;
      } else {
        hidden.push_back(hwnd);
      }
    }
    if (topActive) beneath[slot.topWindow()] = std::move(hidden);
  }

  std::vector<QRect> rects = slotsFor(key, area, active);
  const WindowId monocle = model_.view(key).monocle;
  if (monocle != 0 && std::find(active.begin(), active.end(), monocle) != active.end()) {
    // The monocle window fills the area; the others stay where they are.
    rects = {layoutSlots(settings_.layout, area, 1, settings_.gap, settings_.ratio).front()};
    active = {monocle};
  }
  std::vector<std::pair<WindowId, QRect>> placedNow;
  auto placeOne = [&](WindowId hwnd, const QRect& slot) {
    if (moving_.count(hwnd)) return;  // the user holds it: its slot stays empty
    if (current[hwnd] == slot) {
      placed_[hwnd] = slot;
      clamped_.erase(hwnd);
      return;
    }
    const PlaceResult result = placer_.place(hwnd, slot);
    if (!result.ok) {
      // It refused (elevated, gone): leave it alone from now on.
      forget(hwnd, false);
      ignored_[hwnd] = Ignored::Lasting;
      return;
    }
    // A window that clamped keeps its slot and leaves a gap; its achieved bounds are what the
    // next MoveSizeEnd is compared with.
    placed_[hwnd] = result.achieved;
    placedNow.emplace_back(hwnd, slot);
  };
  for (size_t i = 0; i < active.size() && i < rects.size(); ++i) {
    placeOne(active[i], rects[i]);
    for (const WindowId hidden : beneath[active[i]]) placeOne(hidden, rects[i]);
  }
  raiseNewTops(key, active);
  if (!placedNow.empty()) {
    defer(kVerifyMs, [this, placedNow] { verifyPlacements(placedNow); });
  }
}

void TilingEngine::waitForRestore(WindowId hwnd, int attempt) {
  if (!running_ || !model_.contains(hwnd)) return;
  const std::optional<WindowFacts> facts = placer_.state(hwnd);
  if (!facts) {
    forget(hwnd, true);
    return;
  }
  if (facts->zoomed) {
    if (attempt < kMaxRetries) {
      defer(kRetryMs, [this, hwnd, attempt] { waitForRestore(hwnd, attempt + 1); });
    }
    return;
  }
  if (const auto key = model_.keyOf(hwnd)) requestRetile(*key);
}

// A stack shows its top: when the top of a stack is not the one the last retile left on top, it
// is brought to the front of the windows it shares a rectangle with.
void TilingEngine::raiseNewTops(const WorkspaceKey& key, const std::vector<WindowId>& active) {
  std::set<WindowId> before;
  std::set<WindowId> tops;
  for (const Slot& slot : model_.slotList(key)) {
    for (const WindowId hwnd : slot.windows) {
      if (wasTop_.erase(hwnd) != 0) before.insert(hwnd);
    }
    if (slot.windows.size() > 1) tops.insert(slot.topWindow());
  }
  for (const WindowId top : tops) {
    wasTop_.insert(top);
    if (before.count(top) == 0 && std::find(active.begin(), active.end(), top) != active.end()) {
      placer_.raise(top);
    }
  }
}

void TilingEngine::verifyPlacements(const std::vector<std::pair<WindowId, QRect>>& placed) {
  for (const auto& [hwnd, slot] : placed) {
    if (!model_.contains(hwnd) || moving_.count(hwnd)) continue;
    const std::optional<WindowFacts> facts = placer_.state(hwnd);
    if (!facts) continue;
    placed_[hwnd] = facts->rect;
    // No second placement: a window that cannot take its slot keeps what it took.
    if (differs(facts->rect, slot)) {
      clamped_.insert(hwnd);
    } else {
      clamped_.erase(hwnd);
    }
  }
}

std::vector<QRect> TilingEngine::slotsFor(const WorkspaceKey& key, const QRect& area,
                                          const std::vector<WindowId>& active) const {
  const WorkspaceView& view = model_.view(key);
  std::vector<double> weights;
  weights.reserve(active.size());
  for (const WindowId hwnd : active) {
    const auto found = view.weights.find(hwnd);
    weights.push_back(found == view.weights.end() ? 1.0 : found->second);
  }
  std::vector<QRect> rects =
      layoutSlots(model_.layout(key, settings_.layout), area, static_cast<int>(active.size()),
                  settings_.gap, view.ratio.value_or(settings_.ratio), weights);
  if (view.flipHorizontal || view.flipVertical) {
    rects = flipSlots(std::move(rects), area, view.flipHorizontal, view.flipVertical);
  }
  return rects;
}

// --- commands

FloatOutcome TilingEngine::setForegroundFloating(std::optional<bool> floating) {
  if (!running_) return FloatOutcome::NoWindow;
  const std::optional<WindowId> front = placer_.foreground();
  if (!front) return FloatOutcome::NoWindow;
  const WindowId hwnd = *front;
  const bool managed = model_.contains(hwnd);
  const std::optional<WindowFacts> facts = placer_.state(hwnd);
  const bool maximized = facts && facts->zoomed && !facts->iconic;
  const bool wantFloat = floating.value_or(managed && !maximized);
  if (wantFloat) {
    if (!managed) return FloatOutcome::Unchanged;
    const std::optional<WorkspaceKey> key = model_.keyOf(hwnd);
    saveOrder();
    temporarilyMissing_.insert(hwnd);
    model_.setFloating(hwnd, true);
    placed_.erase(hwnd);
    if (key) requestRetile(*key);
    return FloatOutcome::Floated;
  }
  if (managed) {
    if (!maximized) return FloatOutcome::Unchanged;
    restoreBeforeTile_.insert(hwnd);
    if (const auto key = model_.keyOf(hwnd)) requestRetile(*key);
    return FloatOutcome::Tiled;
  }
  pending_.erase(hwnd);
  evaluate(hwnd, 0, true);
  return model_.contains(hwnd) ? FloatOutcome::Tiled : FloatOutcome::Ineligible;
}

std::optional<WorkspaceKey> TilingEngine::foregroundKey() const {
  if (const std::optional<WindowId> front = placer_.foreground()) {
    if (const auto key = model_.keyOf(*front)) return key;
  }
  return std::nullopt;
}

bool TilingEngine::setWorkspaceLayout(const QString& name) {
  const QString layout = canonicalLayout(name);
  if (layout.isEmpty()) return false;
  if (const std::optional<WorkspaceKey> key = foregroundKey()) {
    model_.setLayout(*key, layout);
    requestRetile(*key);
  } else {
    settings_.layout = layout;
    retileAll();
  }
  return true;
}

QString TilingEngine::currentLayout() const {
  QString name = settings_.layout;
  if (const std::optional<WorkspaceKey> key = foregroundKey()) name = model_.layout(*key, name);
  const QString canonical = canonicalLayout(name);
  return canonical.isEmpty() ? layoutNames().front() : canonical;
}

CommandResult TilingEngine::cycleLayout(int step) {
  const QStringList names = layoutNames();
  const qsizetype size = names.size();
  const qsizetype at = std::max<qsizetype>(0, names.indexOf(currentLayout()));
  const QString next = names.at(static_cast<qsizetype>(((at + step) % size + size) % size));
  setWorkspaceLayout(next);
  return {true, next};
}

bool TilingEngine::focusStep(int direction) {
  if (!running_ || direction == 0) return false;
  const std::optional<WindowId> front = placer_.foreground();
  std::optional<WorkspaceKey> key = front ? model_.keyOf(*front) : std::nullopt;
  if (!key) {
    for (const WorkspaceKey& candidate : model_.keys()) {
      if (candidate.desktop == currentDesktop_ || currentDesktop_.isEmpty()) {
        key = candidate;
        break;
      }
    }
  }
  if (!key) return false;
  const std::vector<WindowId>& stack = model_.stack(*key);
  if (stack.empty()) return false;
  const auto at = front ? std::find(stack.begin(), stack.end(), *front) : stack.end();
  const int count = static_cast<int>(stack.size());
  int next = 0;
  if (at == stack.end()) {
    next = direction > 0 ? 0 : count - 1;
  } else {
    next = (static_cast<int>(at - stack.begin()) + (direction > 0 ? 1 : count - 1)) % count;
  }
  placer_.activate(stack[static_cast<size_t>(next)]);
  return true;
}

namespace {

CommandResult ok(const QString& message) { return {true, message}; }
CommandResult fail(const QString& message) { return {false, message}; }

QString directionName(Direction direction) {
  switch (direction) {
    case Direction::Left:
      return QStringLiteral("left");
    case Direction::Right:
      return QStringLiteral("right");
    case Direction::Up:
      return QStringLiteral("up");
    case Direction::Down:
      return QStringLiteral("down");
  }
  return {};
}

}  // namespace

std::optional<TilingEngine::Focused> TilingEngine::focusedManaged() const {
  if (const std::optional<WindowId> front = placer_.foreground()) {
    if (const auto key = model_.keyOf(*front)) return Focused{*key, *front};
  }
  return std::nullopt;
}

std::vector<WindowId> TilingEngine::activeWindows(const WorkspaceKey& key) {
  std::vector<WindowId> active;
  for (const WindowId hwnd : model_.stack(key)) {
    const std::optional<WindowFacts> facts = placer_.state(hwnd);
    if (!facts || !facts->visible || facts->iconic || facts->zoomed || facts->fullscreen ||
        facts->cloaked) {
      continue;
    }
    active.push_back(hwnd);
  }
  return active;
}

CommandResult TilingEngine::focusDirection(Direction direction) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  const QRect area = placer_.workArea(focused->key.monitor);
  const std::vector<WindowId> active = activeWindows(focused->key);
  const auto at = std::find(active.begin(), active.end(), focused->hwnd);
  if (area.isEmpty() || at == active.end()) {
    return fail(QStringLiteral("the focused window has no slot"));
  }
  const std::vector<QRect> rects = slotsFor(focused->key, area, active);
  const std::optional<size_t> next =
      neighbourSlot(rects, static_cast<size_t>(at - active.begin()), direction);
  if (!next) return fail(QStringLiteral("no window to the %1").arg(directionName(direction)));
  placer_.activate(active[*next]);
  return ok(QStringLiteral("focused"));
}

CommandResult TilingEngine::moveDirection(Direction direction) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  const QRect area = placer_.workArea(focused->key.monitor);
  const std::vector<WindowId> active = activeWindows(focused->key);
  const auto at = std::find(active.begin(), active.end(), focused->hwnd);
  if (area.isEmpty() || at == active.end()) {
    return fail(QStringLiteral("the focused window has no slot"));
  }
  const std::vector<QRect> rects = slotsFor(focused->key, area, active);
  const std::optional<size_t> next =
      neighbourSlot(rects, static_cast<size_t>(at - active.begin()), direction);
  if (!next) return fail(QStringLiteral("no window to the %1").arg(directionName(direction)));
  model_.swap(focused->hwnd, active[*next]);
  requestRetile(focused->key);
  return ok(QStringLiteral("moved"));
}

CommandResult TilingEngine::stackDirection(Direction direction) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  const QRect area = placer_.workArea(focused->key.monitor);
  const std::vector<WindowId> active = activeWindows(focused->key);
  const auto at = std::find(active.begin(), active.end(), focused->hwnd);
  if (area.isEmpty() || at == active.end()) {
    return fail(QStringLiteral("the focused window has no slot"));
  }
  const std::vector<QRect> rects = slotsFor(focused->key, area, active);
  const std::optional<size_t> next =
      neighbourSlot(rects, static_cast<size_t>(at - active.begin()), direction);
  if (!next) return fail(QStringLiteral("no window to the %1").arg(directionName(direction)));
  if (!model_.stackOnto(focused->hwnd, active[*next])) {
    return fail(QStringLiteral("cannot stack onto that window"));
  }
  requestRetile(focused->key);
  return ok(QStringLiteral("stacked"));
}

CommandResult TilingEngine::unstack() {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  if (!model_.unstack(focused->hwnd)) {
    return fail(QStringLiteral("the focused window is not stacked"));
  }
  requestRetile(focused->key);
  return ok(QStringLiteral("unstacked"));
}

CommandResult TilingEngine::cycleStack(int step) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  const WindowId top = model_.cycle(focused->hwnd, step);
  if (top == 0) return fail(QStringLiteral("the focused window is not stacked"));
  requestRetile(focused->key);
  placer_.activate(top);
  return ok(QStringLiteral("cycled"));
}

CommandResult TilingEngine::promote() {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  if (!model_.promote(focused->hwnd)) return ok(QStringLiteral("already the main window"));
  requestRetile(focused->key);
  return ok(QStringLiteral("promoted"));
}

CommandResult TilingEngine::resize(Axis axis, int sign) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  if (sign == 0) return fail(QStringLiteral("no direction"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  const WorkspaceKey& key = focused->key;
  const QString layout = canonicalLayout(model_.layout(key, settings_.layout));
  if (layout == QLatin1String("columns") || layout == QLatin1String("rows") ||
      layout == QLatin1String("grid")) {
    return fail(QStringLiteral("the %1 layout does not resize").arg(layout));
  }
  const std::vector<WindowId> active = activeWindows(key);
  const auto at = std::find(active.begin(), active.end(), focused->hwnd);
  if (at == active.end() || active.size() < 2) return ok(QStringLiteral("unchanged"));
  const bool isMain = at == active.begin();
  WorkspaceView& view = model_.edit(key);
  if (axis == Axis::Horizontal) {
    // A window of the stack grows by taking width from the main window, and the other way round.
    const double delta = (isMain ? 1 : -1) * (sign > 0 ? 1 : -1) * kRatioStep;
    const double current = view.ratio.value_or(settings_.ratio);
    const double next = std::clamp(current + delta, 0.1, 0.9);
    if (next == current) return ok(QStringLiteral("unchanged"));
    view.ratio = next;
  } else {
    if (isMain || active.size() < 3) return ok(QStringLiteral("unchanged"));
    const auto found = view.weights.find(focused->hwnd);
    const double current = found == view.weights.end() ? 1.0 : found->second;
    const double next =
        std::clamp(current + (sign > 0 ? kWeightStep : -kWeightStep), kMinWeight, kMaxWeight);
    if (next == current) return ok(QStringLiteral("unchanged"));
    view.weights[focused->hwnd] = next;
  }
  requestRetile(key);
  return ok(QStringLiteral("resized"));
}

CommandResult TilingEngine::flip(Axis axis) {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  WorkspaceView& view = model_.edit(focused->key);
  bool& flag = axis == Axis::Horizontal ? view.flipHorizontal : view.flipVertical;
  flag = !flag;
  requestRetile(focused->key);
  return ok(
      QStringLiteral("flip %1 %2")
          .arg(axis == Axis::Horizontal ? QStringLiteral("horizontal") : QStringLiteral("vertical"),
               flag ? QStringLiteral("on") : QStringLiteral("off")));
}

CommandResult TilingEngine::monocle() {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  const std::optional<Focused> focused = focusedManaged();
  if (!focused) return fail(QStringLiteral("the focused window is not tiled"));
  WorkspaceView& view = model_.edit(focused->key);
  const bool off = view.monocle == focused->hwnd;
  view.monocle = off ? 0 : focused->hwnd;
  requestRetile(focused->key);
  return ok(off ? QStringLiteral("monocle off") : QStringLiteral("monocle on"));
}

CommandResult TilingEngine::togglePause() {
  if (!running_) return fail(QStringLiteral("the tiler is not running"));
  paused_ = !paused_;
  if (!paused_) retileAll();
  return ok(paused_ ? QStringLiteral("paused") : QStringLiteral("resumed"));
}

std::optional<WindowId> TilingEngine::actionableForeground(QString* error) {
  const std::optional<WindowId> front = placer_.foreground();
  const std::optional<WindowFacts> facts = front ? placer_.query(*front) : std::nullopt;
  if (!facts || !facts->visible) {
    *error = QStringLiteral("no focused window");
    return std::nullopt;
  }
  if (facts->ownProcess || isBuiltinIgnoredClass(facts->className)) {
    *error = QStringLiteral("the focused window is not an application window");
    return std::nullopt;
  }
  return front;
}

CommandResult TilingEngine::closeForeground() {
  QString error;
  const std::optional<WindowId> hwnd = actionableForeground(&error);
  if (!hwnd) return fail(error);
  return placer_.close(*hwnd) ? ok(QStringLiteral("closing"))
                              : fail(QStringLiteral("close failed"));
}

CommandResult TilingEngine::minimizeForeground() {
  QString error;
  const std::optional<WindowId> hwnd = actionableForeground(&error);
  if (!hwnd) return fail(error);
  return placer_.minimize(*hwnd) ? ok(QStringLiteral("minimized"))
                                 : fail(QStringLiteral("minimize failed"));
}

TilingStatus TilingEngine::status() const {
  TilingStatus out;
  out.running = running_;
  out.desktop = currentDesktop_;
  out.managed = model_.managedCount();
  out.floating = model_.floatingCount();
  out.workspaces = static_cast<int>(model_.keys().size());
  out.stacks = model_.stackCount();
  out.clamped = static_cast<int>(clamped_.size());
  out.layout = currentLayout();
  out.paused = paused_;
  return out;
}

}  // namespace waku::tiling
