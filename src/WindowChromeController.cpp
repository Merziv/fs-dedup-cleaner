#include "WindowChromeController.h"

#include "Diagnostics.h"

#include <QWKQuick/quickwindowagent.h>
#include <QtCore/QAbstractNativeEventFilter>
#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QMetaObject>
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
HWND nativeWindowHandle(const QQuickWindow* window)
{
  if (window == nullptr || window->handle() == nullptr)
  {
    return nullptr;
  }
  return reinterpret_cast<HWND>(window->winId());
}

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

class WindowChromeController::NativeEventFilter final : public QAbstractNativeEventFilter
{
public:
  explicit NativeEventFilter(WindowChromeController* owner) : m_owner(owner) {}

  bool nativeEventFilter(
    const QByteArray& eventType,
    void* message,
    qintptr* result) override
  {
#ifdef Q_OS_WIN
    if (
      m_owner == nullptr || message == nullptr
      || (eventType != "windows_generic_MSG" && eventType != "windows_dispatcher_MSG"))
    {
      return false;
    }

    const QQuickWindow* const window = m_owner->m_window.data();
    const HWND targetHwnd = nativeWindowHandle(window);
    if (targetHwnd == nullptr)
    {
      return false;
    }

    const auto* const msg = static_cast<const MSG*>(message);
    if (msg->hwnd != targetHwnd)
    {
      return false;
    }

    switch (msg->message)
    {
      case WM_ERASEBKGND: {
        // Qt Quick composites transparent Mica windows through DirectComposition
        // over a GDI redirection bitmap (Qt does not create top-level windows with
        // WS_EX_NOREDIRECTIONBITMAP). Keep that GDI surface zeroed (ARGB 0,0,0,0)
        // so DWM Mica remains visible instead of an opaque white erase fill.
        if (m_owner->m_micaActive && !isSoftwareRenderingActive(window))
        {
          RECT clientRect{};
          const auto hdc = reinterpret_cast<HDC>(msg->wParam);
          if (hdc != nullptr && ::GetClientRect(targetHwnd, &clientRect) != FALSE)
          {
            const int width = clientRect.right - clientRect.left;
            const int height = clientRect.bottom - clientRect.top;
            if (width > 0 && height > 0)
            {
              ::PatBlt(hdc, 0, 0, width, height, BLACKNESS);
            }
          }
          if (result != nullptr)
          {
            *result = 1;
          }
          return true;
        }
        break;
      }
      case WM_SHOWWINDOW: {
        // Showing a previously hidden HWND (e.g. restoring from the system tray)
        // makes DWM allocate a fresh white-filled GDI redirection bitmap.
        if (msg->wParam != FALSE && m_owner->m_micaActive)
        {
          m_owner->scheduleClearMicaRedirectionSurface();
        }
        break;
      }
      case WM_ACTIVATE: {
        if (LOWORD(msg->wParam) != WA_INACTIVE && m_owner->m_micaActive)
        {
          m_owner->scheduleClearMicaRedirectionSurface();
        }
        break;
      }
      case WM_DWMCOMPOSITIONCHANGED:
      case WM_DISPLAYCHANGE:
      case WM_DPICHANGED: {
        m_owner->scheduleMicaRecovery(true);
        break;
      }
      case WM_POWERBROADCAST: {
        if (
          msg->wParam == PBT_APMRESUMEAUTOMATIC || msg->wParam == PBT_APMRESUMESUSPEND)
        {
          m_owner->scheduleMicaRecovery(true);
        }
        break;
      }
      default:
        break;
    }
    return false;
#else
    Q_UNUSED(eventType);
    Q_UNUSED(message);
    Q_UNUSED(result);
    return false;
#endif
  }

private:
  WindowChromeController* m_owner = nullptr;
};

WindowChromeController::WindowChromeController(QObject* parent) : QObject(parent)
{}

WindowChromeController::~WindowChromeController()
{
  if (QCoreApplication* const app = QCoreApplication::instance(); app != nullptr)
  {
    if (m_nativeEventFilter != nullptr)
    {
      app->removeNativeEventFilter(m_nativeEventFilter.get());
    }
    if (m_themeSignalsConnected)
    {
      app->removeEventFilter(this);
    }
  }
  if (!m_window.isNull())
  {
    m_window->removeEventFilter(this);
  }
}

bool WindowChromeController::eventFilter(QObject* watched, QEvent* event)
{
  if (event == nullptr)
  {
    return QObject::eventFilter(watched, event);
  }

  if (!m_window.isNull() && watched == m_window.data())
  {
    switch (event->type())
    {
      case QEvent::Show:
        if (m_micaActive)
        {
          clearMicaRedirectionSurface();
          scheduleClearMicaRedirectionSurface();
        }
        break;
      case QEvent::Hide:
        m_wasExposed = false;
        break;
      case QEvent::Expose: {
        const bool exposed = m_window->isExposed();
        if (exposed && !m_wasExposed && m_micaActive)
        {
          clearMicaRedirectionSurface();
          scheduleClearMicaRedirectionSurface();
        }
        m_wasExposed = exposed;
        break;
      }
      case QEvent::Resize:
        if (m_micaActive && m_window->isVisible())
        {
          scheduleClearMicaRedirectionSurface();
        }
        break;
      case QEvent::WinIdChange:
        scheduleMicaRecovery(true);
        break;
      default:
        break;
    }
    return QObject::eventFilter(watched, event);
  }

  if (
    event->type() == QEvent::ApplicationPaletteChange
    || event->type() == QEvent::ThemeChange)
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
  m_wasExposed = window->isExposed();
  window->installEventFilter(this);

  if (QCoreApplication* const app = QCoreApplication::instance(); app != nullptr)
  {
    if (m_nativeEventFilter == nullptr)
    {
      m_nativeEventFilter = std::make_unique<NativeEventFilter>(this);
      app->installNativeEventFilter(m_nativeEventFilter.get());
    }
  }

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
      clearMicaRedirectionSurface();
      scheduleClearMicaRedirectionSurface();
    }
    else
    {
      m_wasExposed = false;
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

void WindowChromeController::refreshMicaState(const bool emitOnChange, const bool forceReapply)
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
      (m_micaActive && !forceReapply)
        ? true
        : m_agent->setWindowAttribute(QStringLiteral("mica"), true);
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

  if (m_micaActive)
  {
    clearMicaRedirectionSurface();
    scheduleClearMicaRedirectionSurface();
  }
#else
  Q_UNUSED(emitOnChange);
  Q_UNUSED(forceReapply);
#endif
}

void WindowChromeController::clearMicaRedirectionSurface()
{
#ifdef Q_OS_WIN
  if (
    !m_micaActive || m_window.isNull() || !m_window->isVisible()
    || isSoftwareRenderingActive(m_window.data()))
  {
    return;
  }

  const HWND hwnd = nativeWindowHandle(m_window.data());
  if (hwnd == nullptr)
  {
    return;
  }

  RECT clientRect{};
  if (::GetClientRect(hwnd, &clientRect) == FALSE)
  {
    return;
  }

  const int width = clientRect.right - clientRect.left;
  const int height = clientRect.bottom - clientRect.top;
  if (width <= 0 || height <= 0)
  {
    return;
  }

  if (HDC const hdc = ::GetDC(hwnd); hdc != nullptr)
  {
    // PatBlt(BLACKNESS) zeroes the GDI redirection bitmap (0x00000000 ARGB),
    // making it transparent to DWM so Windows 11 Mica shows cleanly beneath
    // Qt's DirectComposition surface in both Dark and Light themes.
    ::PatBlt(hdc, 0, 0, width, height, BLACKNESS);
    ::ReleaseDC(hwnd, hdc);
  }
#endif
}

void WindowChromeController::scheduleClearMicaRedirectionSurface()
{
#ifdef Q_OS_WIN
  if (!m_micaActive || m_redirectionClearPending)
  {
    return;
  }
  m_redirectionClearPending = true;
  QMetaObject::invokeMethod(
    this,
    [this]() {
      m_redirectionClearPending = false;
      clearMicaRedirectionSurface();
    },
    Qt::QueuedConnection);
#endif
}

void WindowChromeController::scheduleMicaRecovery(const bool reapplyBackdrop)
{
#ifdef Q_OS_WIN
  m_micaRecoveryReapplyBackdrop = m_micaRecoveryReapplyBackdrop || reapplyBackdrop;
  if (m_micaRecoveryPending)
  {
    return;
  }
  m_micaRecoveryPending = true;
  QMetaObject::invokeMethod(
    this,
    [this]() {
      const bool reapply = m_micaRecoveryReapplyBackdrop;
      m_micaRecoveryPending = false;
      m_micaRecoveryReapplyBackdrop = false;
      syncDarkMode();
      refreshMicaState(true, reapply);
    },
    Qt::QueuedConnection);
#else
  Q_UNUSED(reapplyBackdrop);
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

  const HWND hwnd = nativeWindowHandle(m_window.data());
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
