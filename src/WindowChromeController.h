#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QVector>
#include <memory>

QT_FORWARD_DECLARE_CLASS(QQuickItem)
QT_FORWARD_DECLARE_CLASS(QQuickWindow)

namespace QWK {
class QuickWindowAgent;
}

class WindowChromeController final : public QObject
{
  Q_OBJECT
  Q_PROPERTY(bool customChromeActive READ customChromeActive NOTIFY chromeStateChanged)
  Q_PROPERTY(bool micaActive READ micaActive NOTIFY chromeStateChanged)

public:
  enum SystemButtonRole
  {
    MinimizeButton = 0,
    MaximizeButton = 1,
    CloseButton = 2,
  };
  Q_ENUM(SystemButtonRole)

  explicit WindowChromeController(QObject* parent = nullptr);
  ~WindowChromeController() override;

  [[nodiscard]] bool customChromeActive() const noexcept;
  [[nodiscard]] bool micaActive() const noexcept;

  bool attach(QQuickWindow* window);
  void syncDarkMode();

  Q_INVOKABLE void registerTitleBar(QQuickItem* titleBar);
  Q_INVOKABLE void setHitTestVisible(QQuickItem* item, bool visible = true);
  Q_INVOKABLE void registerSystemButton(int role, QQuickItem* button);

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

signals:
  void chromeStateChanged();

private:
  class NativeEventFilter;

  void applyPendingRegistrations();
  void refreshMicaState(bool emitOnChange = true, bool forceReapply = false);
  void clearMicaRedirectionSurface();
  void scheduleClearMicaRedirectionSurface();
  void scheduleMicaRecovery(bool reapplyBackdrop);

  QPointer<QQuickWindow> m_window;
  std::unique_ptr<QWK::QuickWindowAgent> m_agent;
  std::unique_ptr<NativeEventFilter> m_nativeEventFilter;
  bool m_customChromeActive = false;
  bool m_micaActive = false;
  bool m_themeSignalsConnected = false;
  bool m_wasExposed = false;
  bool m_redirectionClearPending = false;
  bool m_micaRecoveryPending = false;
  bool m_micaRecoveryReapplyBackdrop = false;

  QPointer<QQuickItem> m_pendingTitleBar;
  struct PendingHitTest
  {
    QPointer<QQuickItem> item;
    bool visible = true;
  };
  QVector<PendingHitTest> m_pendingHitTests;
  struct PendingSystemButton
  {
    int role = -1;
    QPointer<QQuickItem> button;
  };
  QVector<PendingSystemButton> m_pendingSystemButtons;
};
