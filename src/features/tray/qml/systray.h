#pragma once

#include <QtQml/qqmlregistration.h>

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <functional>
#include <memory>

#include "features/tray/qml/tray_icon_model.h"
#include "features/tray/tray_host.h"
#include "features/tray/tray_icon_registry.h"
#include "kernel/qt/sealed_singleton.h"

class QQmlEngine;
class QJSEngine;

namespace waku::tray {

// The notification-area icons of other programs, as a QML singleton shared by every Tray widget.
// Owns the one TrayHost (the window host), applies the
// TrayIconRegistry to its notifications and mirrors the result in `icons`. Registers the
// image://tray provider on the engine that creates it. When no host can be used, `available` is
// false, `unavailableReason` says why and `icons` stays empty.
//
// Threads: the host's worker thread emits queued signals; everything here is on the GUI thread.
// The window host outlives the widget (see systray.cpp); the destructor stops any other host.
class Systray : public QObject {
  Q_OBJECT
  QML_ELEMENT
  QML_SINGLETON
  QML_EXTENDED(waku::kernel::SealedSingleton)
  Q_PROPERTY(bool available READ available NOTIFY availableChanged FINAL)
  Q_PROPERTY(QString unavailableReason READ unavailableReason NOTIFY availableChanged FINAL)
  Q_PROPERTY(waku::tray::TrayIconModel* icons READ icons CONSTANT FINAL)

 public:
  // Real: the window host; unavailable on the offscreen platform.
  // Deliberately not default-constructible: Qt uses a singleton's default constructor in
  // preference to create(), and create() must run to register the image provider.
  explicit Systray(QObject* parent);
  // Test seam: any host (null = unavailable with `unavailableReason`) and window API.
  Systray(std::unique_ptr<TrayHost> host, std::unique_ptr<TrayWindowApi> api,
          QString unavailableReason, QObject* parent = nullptr);
  ~Systray() override;

  // QML_SINGLETON factory: builds the real one and registers the image provider on `engine`.
  static Systray* create(QQmlEngine* engine, QJSEngine*);
  // Tests: create() builds the singleton with this factory (called once per create) instead of
  // the real host. An empty function restores the real path.
  static void setFactoryForTests(std::function<std::unique_ptr<Systray>()> factory);

  bool available() const { return host_ != nullptr; }
  QString unavailableReason() const { return reason_; }
  TrayIconModel* icons() { return &model_; }
  waku::tray::TrayIconRegistry& registry() { return registry_; }
  // Whether the refresh after the host asked for icons is still to come (tests).
  bool refreshPending() const { return refreshTimer_.isActive(); }
  // True while the stale-icon sweep timer runs (only while an icon exists).
  bool sweeping() const { return sweepTimer_.isActive(); }

  // Windows' own battery, volume and network icons (hidden by default) and icons of these
  // executables are not admitted. Icons already on screen are not re-filtered.
  Q_INVOKABLE void setFilter(bool showSystemIcons, const QStringList& hiddenExeNames);

  // A full click: press and release to the program, then the version 3+ notifications. `button`
  // is Qt::LeftButton, Qt::RightButton or Qt::MiddleButton. Unknown ids are ignored.
  Q_INVOKABLE void click(int id, int button);
  // WM_LBUTTONDBLCLK; the release that follows from the same gesture is swallowed.
  Q_INVOKABLE void doubleClick(int id);
  // Asks Explorer to re-announce its icons (TaskbarCreated) and drops icons whose window is gone.
  Q_INVOKABLE void refresh();

 signals:
  void availableChanged();

 private:
  void onIconModified(const TrayIconData& data);
  void onIconDeleted(const TrayIconData& data);
  // Logs `waku: tray icon <exe>#<id>: <reason>` when the icon cannot show (unreadable handle, no
  // pixels, fully transparent), once per icon and reason.
  void diagnoseIcon(int id, const TrayIconData& incoming, const TrayIconData& stored);
  void sweep();
  void updateSweepTimer();
  void connectHost();

  // Shared with the process-wide window host, which outlives a reload; otherwise only ours.
  std::shared_ptr<TrayHost> host_;
  std::unique_ptr<TrayWindowApi> api_;
  QString reason_;
  waku::tray::TrayIconRegistry registry_;
  TrayIconModel model_;
  // Ids whose next left-button release is swallowed: set by doubleClick (the release of the
  // double-click gesture must not act as a second click), cleared by the next left click.
  QSet<int> swallowRelease_;
  // The icon problems already logged, per id; dropped with the icon.
  QHash<int, QSet<QString>> loggedIconProblems_;
  QTimer refreshTimer_;  // 200 ms single shot after the host asks for icons: TaskbarCreated
  // 30 s, only while an icon exists: drops icons whose owner window is gone.
  QTimer sweepTimer_;
};

}  // namespace waku::tray
