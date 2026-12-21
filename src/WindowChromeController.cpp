#include "WindowChromeController.h"

#include "Diagnostics.h"

#include <QWKQuick/quickwindowagent.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QOperatingSystemVersion>
#include <QtGui/QGuiApplication>
#include <QtGui/QPalette>
#include <QtGui/QStyleHints>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGRendererInterface>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#endif

namespace {

bool isDarkColorSchemeActive()
{
  const QStyleHints* const styleHints = QGuiApplication::styleHints();
  if (styleHints != nullptr)
  {
    const Qt::ColorScheme scheme = styleHints->colorScheme();
    if (scheme == Qt::ColorScheme::Dark)
    {
      return true;
    }
    if (scheme == Qt::ColorScheme::Light)
    {
      return false;
    }
  }
  return QGuiApplication::palette().color(QPalette::Window).lightness() < 128;
}

bool isSoftwareRenderingActive(const QQuickWindow* window)
{
  if (QQuickWindow::graphicsApi() == QSGRendererInterface::Software)
  {
    return true;
  }
  if (window != nullptr)
  {
    const QSGRendererInterface* const renderer = window->rendererInterface();
    if (renderer != nullptr && renderer->graphicsApi() == QSGRendererInterface::Software)
    {
      return true;
    }
  }
  const QString quickBackend = qEnvironmentVariable("QT_QUICK_BACKEND");
  const QString rhiBackend = qEnvironmentVariable("QSG_RHI_BACKEND");
  return quickBackend.compare(QStringLiteral("software"), Qt::CaseInsensitive) == 0
         || rhiBackend.compare(QStringLiteral("software"), Qt::CaseInsensitive) == 0;
}

#ifdef Q_OS_WIN
bool isWindows1122H2OrGreater()
{
  return QOperatingSystemVersion::current() >= QOperatingSystemVersion::Windows11_22H2;
}

bool isHighContrastActive()
{
  HIGHCONTRASTW highContrast{};
  highContrast.cbSize = sizeof(highContrast);
  return ::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(highContrast), &highContrast, 0)
           != FALSE
         && (highContrast.dwFlags & HCF_HIGHCONTRASTON) != 0U;
}

bool isDwmCompositionActive()
{
  BOOL enabled = FALSE;
  return SUCCEEDED(::DwmIsCompositionEnabled(&enabled)) && enabled != FALSE;
}
#endif

QWK::WindowAgentBase::SystemButton mapSystemButtonRole(const int role)
{
  switch (role)
  {
    case WindowChromeController::MinimizeButton:
      return QWK::WindowAgentBase::Minimize;
    case WindowChromeController::MaximizeButton:
      return QWK::WindowAgentBase::Maximize;
    case WindowChromeController::CloseButton:
      return QWK::WindowAgentBase::Close;
    default:
      return QWK::WindowAgentBase::Unknown;
  }
}

}  // namespace

WindowChromeController::WindowChromeController(QObject* parent) : QObject(parent)
{}

WindowChromeController::~WindowChromeController()
{
  if (m_themeSignalsConnected)
  {
    if (QCoreApplication* const app = QCoreApplication::instance(); app != nullptr)
    {
      app->removeEventFilter(this);
    }
  }
}

bool WindowChromeController::eventFilter(QObject* watched, QEvent* event)
{
  if (
    event != nullptr
    && (event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::ThemeChange))
  {
    syncDarkMode();
    refreshMicaState();
  }
  return QObject::eventFilter(watched, event);
}

bool WindowChromeController::customChromeActive() const noexcept
{
  return m_customChromeActive;
}

bool WindowChromeController::micaActive() const noexcept
{
  return m_micaActive;
}

bool WindowChromeController::attach(QQuickWindow* window)
{
#ifdef Q_OS_WIN
  if (window == nullptr)
  {
    return false;
  }
  if (m_agent != nullptr)
  {
    return m_customChromeActive;
  }

  auto agent = std::make_unique<QWK::QuickWindowAgent>();
  if (!agent->setup(window))
  {
    qCWarning(dedup::diagnostics::startup)
      << "QWindowKit QuickWindowAgent setup failed; falling back to native window frame";
    return false;
  }

  m_window = window;
  m_agent = std::move(agent);
  m_customChromeActive = true;

  if (!m_themeSignalsConnected)
  {
    if (QStyleHints* const styleHints = QGuiApplication::styleHints(); styleHints != nullptr)
    {
      connect(styleHints, &QStyleHints::colorSchemeChanged, this, [this]() {
        syncDarkMode();
        refreshMicaState();
      });
    }
    if (auto* const guiApp = qobject_cast<QGuiApplication*>(QCoreApplication::instance());
        guiApp != nullptr)
    {
      guiApp->installEventFilter(this);
    }
    m_themeSignalsConnected = true;
  }

  connect(window, &QWindow::visibleChanged, this, [this](const bool visible) {
    if (visible)
    {
      syncDarkMode();
      refreshMicaState();
    }
  });
  // sceneGraphInitialized is emitted on the render thread; queue back to the GUI
  // thread so rendererInterface() can be inspected after scene-graph creation in
  // case D3D11 initialization fell back to software rendering.
  connect(
    window,
    &QQuickWindow::sceneGraphInitialized,
    this,
    [this]() { refreshMicaState(); },
    Qt::QueuedConnection);

  syncDarkMode();
  refreshMicaState(false);

  applyPendingRegistrations();

  qCInfo(dedup::diagnostics::startup)
    << "WindowChromeController attached: customChrome=" << m_customChromeActive
    << "mica=" << m_micaActive;

  emit chromeStateChanged();
  return true;
#else
  Q_UNUSED(window);
  return false;
#endif
}

void WindowChromeController::refreshMicaState(const bool emitOnChange)
{
#ifdef Q_OS_WIN
  if (m_window.isNull() || m_agent == nullptr)
  {
    return;
  }

  const bool allowMica = isWindows1122H2OrGreater() && isDwmCompositionActive()
                         && !isHighContrastActive()
                         && !isSoftwareRenderingActive(m_window.data());
  bool nextMicaActive = false;
  if (allowMica)
  {
    nextMicaActive =
      m_micaActive ? true : m_agent->setWindowAttribute(QStringLiteral("mica"), true);
  }
  else if (m_micaActive)
  {
    m_agent->setWindowAttribute(QStringLiteral("mica"), false);
    nextMicaActive = false;
  }

  if (nextMicaActive != m_micaActive)
  {
    m_micaActive = nextMicaActive;
    if (emitOnChange)
    {
      qCInfo(dedup::diagnostics::startup)
        << "WindowChromeController Mica state updated: mica=" << m_micaActive;
      emit chromeStateChanged();
    }
  }
#else
  Q_UNUSED(emitOnChange);
#endif
}

void WindowChromeController::syncDarkMode()
{
#ifdef Q_OS_WIN
  if (m_window.isNull())
  {
    return;
  }

  const bool darkMode = isDarkColorSchemeActive();
  if (m_agent != nullptr)
  {
    m_agent->setWindowAttribute(QStringLiteral("dark-mode"), darkMode);
  }

  const auto hwnd = reinterpret_cast<HWND>(m_window->winId());
  if (hwnd != nullptr)
  {
    const BOOL useDarkMode = darkMode ? TRUE : FALSE;
    ::DwmSetWindowAttribute(
      hwnd,
      static_cast<DWORD>(DWMWA_USE_IMMERSIVE_DARK_MODE),
      &useDarkMode,
      sizeof(useDarkMode));
  }
#endif
}

void WindowChromeController::registerTitleBar(QQuickItem* titleBar)
{
  if (titleBar == nullptr)
  {
    return;
  }
  if (m_agent == nullptr)
  {
    m_pendingTitleBar = titleBar;
    return;
  }
  m_agent->setTitleBar(titleBar);
}

void WindowChromeController::setHitTestVisible(QQuickItem* item, const bool visible)
{
  if (item == nullptr)
  {
    return;
  }
  if (m_agent == nullptr)
  {
    m_pendingHitTests.push_back(PendingHitTest{item, visible});
    return;
  }
  m_agent->setHitTestVisible(item, visible);
}

void WindowChromeController::registerSystemButton(const int role, QQuickItem* button)
{
  const QWK::WindowAgentBase::SystemButton mappedRole = mapSystemButtonRole(role);
  if (mappedRole == QWK::WindowAgentBase::Unknown || button == nullptr)
  {
    return;
  }
  if (m_agent == nullptr)
  {
    m_pendingSystemButtons.push_back(PendingSystemButton{role, button});
    return;
  }
  m_agent->setSystemButton(mappedRole, button);
}

void WindowChromeController::applyPendingRegistrations()
{
  if (m_agent == nullptr)
  {
    return;
  }
  if (!m_pendingTitleBar.isNull())
  {
    m_agent->setTitleBar(m_pendingTitleBar.data());
    m_pendingTitleBar.clear();
  }
  for (const PendingHitTest& entry : m_pendingHitTests)
  {
    if (!entry.item.isNull())
    {
      m_agent->setHitTestVisible(entry.item.data(), entry.visible);
    }
  }
  m_pendingHitTests.clear();
  for (const PendingSystemButton& entry : m_pendingSystemButtons)
  {
    const QWK::WindowAgentBase::SystemButton mappedRole = mapSystemButtonRole(entry.role);
    if (mappedRole != QWK::WindowAgentBase::Unknown && !entry.button.isNull())
    {
      m_agent->setSystemButton(mappedRole, entry.button.data());
    }
  }
  m_pendingSystemButtons.clear();
}
