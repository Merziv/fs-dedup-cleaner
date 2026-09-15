#include "SourceVolumeHealth.h"

#include <QtCore/QDateTime>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QDir>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QSet>
#include <QtCore/QStorageInfo>

#include <algorithm>
#include <optional>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <comdef.h>
#include <wbemidl.h>
#endif

namespace dedup {
namespace {

struct CacheEntry
{
  SourceVolumeHealth health;
  qint64 observedAtMs = 0;
};

QMutex& cacheMutex()
{
  static QMutex mutex;
  return mutex;
}

QHash<QString, CacheEntry>& cacheEntries()
{
  static QHash<QString, CacheEntry> entries;
  return entries;
}

QString stateText(const SourceVolumeHealthState state)
{
  switch (state)
  {
    case SourceVolumeHealthState::Healthy:
      return QStringLiteral("Healthy");
    case SourceVolumeHealthState::Warning:
      return QStringLiteral("Warning");
    case SourceVolumeHealthState::Unhealthy:
      return QStringLiteral("Unhealthy");
    case SourceVolumeHealthState::Unknown:
      return QStringLiteral("Unknown");
  }
  return QStringLiteral("Unknown");
}

#ifdef Q_OS_WIN

template<typename T>
class ComPtr final
{
public:
  ComPtr() = default;
  ~ComPtr()
  {
    if (m_value != nullptr)
    {
      m_value->Release();
    }
  }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  [[nodiscard]] T* get() const noexcept { return m_value; }
  [[nodiscard]] T** put() noexcept { return &m_value; }
  [[nodiscard]] T* operator->() const noexcept { return m_value; }

private:
  T* m_value = nullptr;
};

class ComApartment final
{
public:
  ComApartment()
  {
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    m_initialized = SUCCEEDED(result);
    m_usable = m_initialized || result == RPC_E_CHANGED_MODE;
  }
  ~ComApartment()
  {
    if (m_initialized)
    {
      CoUninitialize();
    }
  }
  [[nodiscard]] bool usable() const noexcept { return m_usable; }

private:
  bool m_initialized = false;
  bool m_usable = false;
};

QString hresultText(const HRESULT result)
{
  return QStringLiteral("0x%1")
    .arg(static_cast<quint32>(result), 8, 16, QLatin1Char('0'));
}

std::optional<unsigned int> unsignedVariant(const VARIANT& value)
{
  switch (value.vt)
  {
    case VT_UI1:
      return value.bVal;
    case VT_UI2:
      return value.uiVal;
    case VT_UI4:
      return value.ulVal;
    case VT_I2:
      return value.iVal >= 0 ? std::optional<unsigned int>(value.iVal) : std::nullopt;
    case VT_I4:
      return value.lVal >= 0 ? std::optional<unsigned int>(value.lVal) : std::nullopt;
    default:
      return std::nullopt;
  }
}

QStringList operationalStatusStrings(const VARIANT& value)
{
  QStringList statuses;
  if ((value.vt & VT_ARRAY) == 0 || value.parray == nullptr)
  {
    if (const auto scalar = unsignedVariant(value); scalar.has_value())
    {
      statuses.push_back(QString::number(*scalar));
    }
    return statuses;
  }

  LONG lower = 0;
  LONG upper = -1;
  if (
    FAILED(SafeArrayGetLBound(value.parray, 1, &lower))
    || FAILED(SafeArrayGetUBound(value.parray, 1, &upper)))
  {
    return statuses;
  }
  const VARTYPE elementType = static_cast<VARTYPE>(value.vt & VT_TYPEMASK);
  for (LONG index = lower; index <= upper && statuses.size() < 16; ++index)
  {
    if (elementType == VT_UI2)
    {
      USHORT item = 0;
      if (SUCCEEDED(SafeArrayGetElement(value.parray, &index, &item)))
      {
        statuses.push_back(QString::number(item));
      }
    }
    else if (elementType == VT_I4 || elementType == VT_UI4)
    {
      ULONG item = 0;
      if (SUCCEEDED(SafeArrayGetElement(value.parray, &index, &item)))
      {
        statuses.push_back(QString::number(item));
      }
    }
  }
  return statuses;
}

SourceVolumeHealthState mapHealthStatus(const unsigned int healthStatus)
{
  switch (healthStatus)
  {
    case 0:
      return SourceVolumeHealthState::Healthy;
    case 1:
      return SourceVolumeHealthState::Warning;
    case 2:
      return SourceVolumeHealthState::Unhealthy;
    default:
      return SourceVolumeHealthState::Unknown;
  }
}

SourceVolumeHealthProbeResult queryNative(
  const QSet<QString>& requestedRoots, const std::chrono::milliseconds timeout)
{
  SourceVolumeHealthProbeResult result;
  if (requestedRoots.isEmpty())
  {
    return result;
  }

  ComApartment apartment;
  if (!apartment.usable())
  {
    result.errorMessage = QStringLiteral("Windows volume health COM initialization failed.");
    return result;
  }

  ComPtr<IWbemLocator> locator;
  HRESULT status = CoCreateInstance(
    CLSID_WbemLocator,
    nullptr,
    CLSCTX_INPROC_SERVER,
    IID_IWbemLocator,
    reinterpret_cast<void**>(locator.put()));
  if (FAILED(status))
  {
    result.errorMessage =
      QStringLiteral("Windows volume health service is unavailable (%1).").arg(hresultText(status));
    return result;
  }

  BSTR storageNamespace = SysAllocString(L"ROOT\\Microsoft\\Windows\\Storage");
  ComPtr<IWbemServices> services;
  status = locator->ConnectServer(
    storageNamespace, nullptr, nullptr, nullptr, 0, nullptr, nullptr, services.put());
  SysFreeString(storageNamespace);
  if (FAILED(status))
  {
    result.errorMessage =
      QStringLiteral("Windows volume health namespace could not be opened (%1).")
        .arg(hresultText(status));
    return result;
  }

  status = CoSetProxyBlanket(
    services.get(),
    RPC_C_AUTHN_WINNT,
    RPC_C_AUTHZ_NONE,
    nullptr,
    RPC_C_AUTHN_LEVEL_CALL,
    RPC_C_IMP_LEVEL_IMPERSONATE,
    nullptr,
    EOAC_NONE);
  if (FAILED(status))
  {
    result.errorMessage =
      QStringLiteral("Windows volume health authorization failed (%1).").arg(hresultText(status));
    return result;
  }

  BSTR language = SysAllocString(L"WQL");
  BSTR query = SysAllocString(
    L"SELECT DriveLetter, HealthStatus, OperationalStatus FROM MSFT_Volume");
  ComPtr<IEnumWbemClassObject> enumerator;
  status = services->ExecQuery(
    language,
    query,
    WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
    nullptr,
    enumerator.put());
  SysFreeString(query);
  SysFreeString(language);
  if (FAILED(status))
  {
    result.errorMessage =
      QStringLiteral("Windows volume health query failed (%1).").arg(hresultText(status));
    return result;
  }

  QDeadlineTimer deadline(static_cast<qint64>(std::max(timeout.count(), qint64{1})));
  while (!deadline.hasExpired() && result.volumesByRoot.size() < requestedRoots.size())
  {
    ComPtr<IWbemClassObject> object;
    ULONG returned = 0;
    const qint64 remaining = qMax<qint64>(1, deadline.remainingTime());
    const long waitMs = static_cast<long>(qMin<qint64>(remaining, 250));
    status = enumerator->Next(waitMs, 1, object.put(), &returned);
    if (status == WBEM_S_FALSE)
    {
      break;
    }
    if (status == WBEM_S_TIMEDOUT)
    {
      continue;
    }
    if (FAILED(status))
    {
      result.errorMessage =
        QStringLiteral("Windows volume health enumeration failed (%1).")
          .arg(hresultText(status));
      break;
    }
    if (returned == 0 || object.get() == nullptr)
    {
      continue;
    }

    VARIANT driveLetter;
    VariantInit(&driveLetter);
    if (
      FAILED(object->Get(L"DriveLetter", 0, &driveLetter, nullptr, nullptr))
      || driveLetter.vt != VT_BSTR || driveLetter.bstrVal == nullptr)
    {
      VariantClear(&driveLetter);
      continue;
    }
    QString drive = QString::fromWCharArray(driveLetter.bstrVal).trimmed();
    VariantClear(&driveLetter);
    if (drive.size() == 1)
    {
      drive += QStringLiteral(":/");
    }
    else if (drive.endsWith(QLatin1Char(':')))
    {
      drive += QLatin1Char('/');
    }
    const QString root = SourceVolumeHealthProbe::normalizedRoot(drive);
    if (!requestedRoots.contains(root))
    {
      continue;
    }

    SourceVolumeHealth health;
    health.rootPath = root;
    VARIANT healthStatus;
    VariantInit(&healthStatus);
    if (SUCCEEDED(object->Get(L"HealthStatus", 0, &healthStatus, nullptr, nullptr)))
    {
      if (const auto numeric = unsignedVariant(healthStatus); numeric.has_value())
      {
        health.state = mapHealthStatus(*numeric);
      }
    }
    VariantClear(&healthStatus);

    VARIANT operationalStatus;
    VariantInit(&operationalStatus);
    if (SUCCEEDED(object->Get(L"OperationalStatus", 0, &operationalStatus, nullptr, nullptr)))
    {
      health.operationalStatus = operationalStatusStrings(operationalStatus);
    }
    VariantClear(&operationalStatus);

    if (
      health.state == SourceVolumeHealthState::Warning
      || health.state == SourceVolumeHealthState::Unhealthy)
    {
      health.warningMessage = QStringLiteral(
        "Windows reports this source volume as %1; scanning remains available.")
                                .arg(stateText(health.state));
      if (!health.operationalStatus.isEmpty())
      {
        health.warningMessage += QStringLiteral(" Operational status code(s): %1.")
                                   .arg(health.operationalStatus.join(QStringLiteral(", ")));
      }
    }
    result.volumesByRoot.insert(root, std::move(health));
  }
  if (deadline.hasExpired() && result.volumesByRoot.size() < requestedRoots.size())
  {
    result.errorMessage = QStringLiteral("Windows volume health query timed out.");
  }
  return result;
}

#else

SourceVolumeHealthProbeResult queryNative(
  const QSet<QString>&, const std::chrono::milliseconds)
{
  SourceVolumeHealthProbeResult result;
  result.errorMessage = QStringLiteral("Source-volume health is unavailable on this platform.");
  return result;
}

#endif

}  // namespace

QString SourceVolumeHealthProbe::normalizedRoot(const QString& locator)
{
  QString normalized = QDir::fromNativeSeparators(locator.trimmed());
#ifdef Q_OS_WIN
  if (normalized.size() >= 2 && normalized.at(1) == QLatin1Char(':'))
  {
    return normalized.left(1).toUpper() + QStringLiteral(":/");
  }
  if (normalized.startsWith(QStringLiteral("//")))
  {
    // QStorageInfo on a disconnected share blocks for the redirector timeout.
    QStringList parts = normalized.mid(2).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() >= 2 && parts.at(0) == QLatin1Char('?')
        && parts.at(1).compare(QLatin1String("UNC"), Qt::CaseInsensitive) == 0)
    {
      parts.remove(0, 2);
    }
    if (parts.size() >= 2)
    {
      return (QStringLiteral("//") + parts.at(0) + QLatin1Char('/') + parts.at(1)
              + QLatin1Char('/'))
        .toCaseFolded();
    }
  }
#endif
  const QStorageInfo storage(locator);
  QString root = QDir::fromNativeSeparators(storage.rootPath());
  if (root.isEmpty())
  {
    root = QDir::cleanPath(normalized);
  }
  if (!root.endsWith(QLatin1Char('/')))
  {
    root += QLatin1Char('/');
  }
#ifdef Q_OS_WIN
  return root.toCaseFolded();
#else
  return root;
#endif
}

SourceVolumeHealthProbeResult SourceVolumeHealthProbe::queryCached(
  const QStringList& locators,
  const std::chrono::milliseconds timeout,
  const std::chrono::milliseconds maximumAge)
{
  SourceVolumeHealthProbeResult result;
  QSet<QString> requestedRoots;
  for (const QString& locator : locators)
  {
    const QString root = normalizedRoot(locator);
    if (!root.isEmpty())
    {
      requestedRoots.insert(root);
    }
  }

  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  QSet<QString> missingRoots;
  {
    QMutexLocker lock(&cacheMutex());
    const auto& entries = cacheEntries();
    for (const QString& root : requestedRoots)
    {
      const auto found = entries.constFind(root);
      if (
        found != entries.cend()
        && now - found->observedAtMs <= std::max<qint64>(0, maximumAge.count()))
      {
        result.volumesByRoot.insert(root, found->health);
      }
      else
      {
        missingRoots.insert(root);
      }
    }
  }

  if (!missingRoots.isEmpty())
  {
    SourceVolumeHealthProbeResult native = queryNative(missingRoots, timeout);
    result.errorMessage = native.errorMessage;
    QMutexLocker lock(&cacheMutex());
    auto& entries = cacheEntries();
    for (const QString& root : missingRoots)
    {
      SourceVolumeHealth health = native.volumesByRoot.value(root);
      health.rootPath = root;
      entries.insert(root, CacheEntry{health, now});
      result.volumesByRoot.insert(root, std::move(health));
    }
  }
  return result;
}

}  // namespace dedup
