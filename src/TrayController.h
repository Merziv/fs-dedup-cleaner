#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QMenu>
#include <QtWidgets/QSystemTrayIcon>

class QWindow;

class TrayController : public QObject
{
  Q_OBJECT
  Q_DISABLE_COPY_MOVE(TrayController)

  Q_PROPERTY(
    bool minimizeToTray READ minimizeToTray WRITE setMinimizeToTray NOTIFY minimizeToTrayChanged)
  Q_PROPERTY(bool trayAvailable READ trayAvailable NOTIFY trayAvailableChanged)

public:
  explicit TrayController(QObject* parent = nullptr);
  ~TrayController() override = default;

  [[nodiscard]] bool minimizeToTray() const;
  [[nodiscard]] bool trayAvailable() const;
  [[nodiscard]] bool windowHiddenToTray() const;

  void setMinimizeToTray(bool enabled);
  void setWindow(QWindow* window);
  Q_INVOKABLE void prepareForClose();
  Q_INVOKABLE bool hideToTray();
  Q_INVOKABLE void restoreWindow();

signals:
  void minimizeToTrayChanged();
  void trayAvailableChanged();
  void exitRequested();

private:
  void refreshTrayAvailability();
  void updateTrayIconVisibility();

  QPointer<QWindow> m_window;
  QSystemTrayIcon m_trayIcon;
  QMenu m_trayMenu;
  QTimer m_trayAvailabilityTimer;
  bool m_minimizeToTray = false;
  bool m_trayAvailable = false;
  bool m_windowHiddenToTray = false;
};
