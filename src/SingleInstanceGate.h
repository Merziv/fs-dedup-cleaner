#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QByteArrayView>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <functional>
#include <memory>

class SingleInstanceGate final : public QObject
{
  Q_OBJECT
  Q_DISABLE_COPY_MOVE(SingleInstanceGate)

public:
  enum class Role
  {
    Primary,
    SecondaryActivated,
    Error,
  };

  explicit SingleInstanceGate(QObject* parent = nullptr);
  ~SingleInstanceGate() override;

  [[nodiscard]] Role initialize(const QString& instanceNamespace, QString* errorMessage = nullptr);
  // initialize() can't see an instance at another integrity level, such as one started as
  // administrator. Both use the same data folder, so the second one gets false here.
  [[nodiscard]] bool claimDataDirectory(const QString& directory);
  void setActivationHandler(std::function<void()> handler);

  [[nodiscard]] static QByteArray activationMessage();
  [[nodiscard]] static bool isValidActivationMessage(QByteArrayView message) noexcept;

private:
  class Impl;

  void deliverActivation();

  std::unique_ptr<Impl> m_impl;
  std::function<void()> m_activationHandler;
  bool m_activationPending = false;
};
