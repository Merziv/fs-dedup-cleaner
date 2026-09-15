#include "TrayController.h"

#include "ApplicationIcon.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QSettings>
#include <QtGui/QWindow>

namespace {

constexpr auto kMinimizeToTraySetting = "window/minimizeToTray";
constexpr int kTrayAvailabilityPollIntervalMs = 1'000;

}  // namespace

TrayController::TrayController(QObject* parent)
  : QObject(parent)
  , m_minimizeToTray(QSettings().value(QLatin1String(kMinimizeToTraySetting), false).toBool())
  , m_trayAvailable(QSystemTrayIcon::isSystemTrayAvailable())
{
  m_trayIcon.setIcon(dedup::applicationIcon());
  m_trayIcon.setToolTip(QCoreApplication::applicationName());

  QAction* showAction = m_trayMenu.addAction(QStringLiteral("Open FS Dedup Cleaner"));
  connect(showAction, &QAction::triggered, this, &TrayController::restoreWindow);
  m_trayMenu.addSeparator();

  QAction* exitAction = m_trayMenu.addAction(QStringLiteral("Quit"));
  connect(exitAction, &QAction::triggered, this, &TrayController::exitRequested);

  m_trayIcon.setContextMenu(&m_trayMenu);
  connect(
    &m_trayIcon,
    &QSystemTrayIcon::activated,
    this,
    [this](QSystemTrayIcon::ActivationReason reason) {
      if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
      {
        restoreWindow();
      }
    });

  m_trayAvailabilityTimer.setInterval(kTrayAvailabilityPollIntervalMs);
  m_trayAvailabilityTimer.setTimerType(Qt::CoarseTimer);
  connect(
    &m_trayAvailabilityTimer,
    &QTimer::timeout,
    this,
    &TrayController::refreshTrayAvailability);
  m_trayAvailabilityTimer.start();

  updateTrayIconVisibility();
}

bool TrayController::minimizeToTray() const
{
  return m_minimizeToTray;
}

bool TrayController::trayAvailable() const
{
  return m_trayAvailable;
}

bool TrayController::windowHiddenToTray() const
{
  return m_windowHiddenToTray;
}

void TrayController::setMinimizeToTray(bool enabled)
{
  if (enabled == m_minimizeToTray)
  {
    return;
  }

  m_minimizeToTray = enabled;
  QSettings().setValue(QLatin1String(kMinimizeToTraySetting), enabled);
  updateTrayIconVisibility();
  emit minimizeToTrayChanged();
}

void TrayController::setWindow(QWindow* window)
{
  m_window = window;
  m_windowHiddenToTray = false;
}

void TrayController::prepareForClose()
{
  m_windowHiddenToTray = false;
}

bool TrayController::hideToTray()
{
  // Explorer can restart or lose its notification area after this value was
  // last observed. Recheck at the close boundary so a window is never hidden
  // without a usable way to restore it.
  refreshTrayAvailability();
  if (!m_minimizeToTray || !m_trayAvailable || m_window.isNull())
  {
    return false;
  }
  updateTrayIconVisibility();
  m_windowHiddenToTray = true;
  m_window->hide();
  return true;
}

void TrayController::restoreWindow()
{
  if (m_window.isNull())
  {
    return;
  }

  m_windowHiddenToTray = false;
  m_window->setVisibility(QWindow::Windowed);
  m_window->show();
  m_window->raise();
  m_window->requestActivate();
}

void TrayController::refreshTrayAvailability()
{
  const bool available = QSystemTrayIcon::isSystemTrayAvailable();
  if (available == m_trayAvailable)
  {
    return;
  }

  m_trayAvailable = available;
  updateTrayIconVisibility();
  emit trayAvailableChanged();

  // If Explorer disappears while the window is hidden, make the application
  // reachable again instead of leaving it stranded without a tray icon.
  if (!m_trayAvailable && m_windowHiddenToTray)
  {
    restoreWindow();
  }
}

void TrayController::updateTrayIconVisibility()
{
  if (m_minimizeToTray && m_trayAvailable)
  {
    if (!m_trayIcon.isVisible())
    {
      m_trayIcon.show();
    }
    return;
  }

  if (m_trayIcon.isVisible())
  {
    m_trayIcon.hide();
  }
}
