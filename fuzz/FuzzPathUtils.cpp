#include "PathUtils.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QStringView>
#include <QtCore/QtGlobal>
#include <cstddef>
#include <cstdint>

namespace {

QString fuzzString(const std::uint8_t* data, const std::size_t size)
{
  return QString::fromUtf8(reinterpret_cast<const char*>(data), static_cast<qsizetype>(size));
}

QString fuzzUtf16(const std::uint8_t* data, const std::size_t size)
{
  QString value;
  value.reserve(static_cast<qsizetype>((size + 1U) / 2U));
  for (std::size_t index = 0; index < size; index += 2U)
  {
    const ushort low = data[index];
    const ushort high = index + 1U < size ? static_cast<ushort>(data[index + 1U]) : 0U;
    value += QChar(static_cast<ushort>(low | (high << 8U)));
  }
  return value;
}

void exerciseLocator(const QString& input)
{
  const auto parsed = dedup::parseWindowsAbsoluteLocator(input);
  const QString normalized = dedup::normalizePathForCompare(input);
  const auto binaryKey = dedup::binaryPathKeyForDatabase(input);
  if (!parsed)
  {
    if (!normalized.isEmpty() || binaryKey)
    {
      qFatal("invalid locator must not produce a database identity");
    }
    return;
  }

  QString expectedComparison = parsed->lexical();
#ifdef Q_OS_WIN
  expectedComparison = expectedComparison.toLower();
#endif
  if (
    normalized != expectedComparison || dedup::pathKeyForDatabase(input) != expectedComparison
    || !binaryKey || *binaryKey != parsed->binaryKey())
  {
    qFatal("PathUtils identity wrappers must use the typed locator parser");
  }

  const auto roundTrip = dedup::parseWindowsAbsoluteLocator(parsed->lexical());
  if (
    !roundTrip || roundTrip->lexical() != parsed->lexical()
    || roundTrip->binaryKey() != parsed->binaryKey())
  {
    qFatal("normalized locator must be idempotent");
  }

  const auto nativeRoundTrip = dedup::parseWindowsAbsoluteLocator(parsed->nativeText());
  if (!nativeRoundTrip || nativeRoundTrip->binaryKey() != parsed->binaryKey())
  {
    qFatal("native locator rendering must preserve lexical identity");
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, const std::size_t size)
{
  if (data == nullptr || size > 256U * 1024U)
  {
    return 0;
  }

  const std::size_t split = size == 0 ? 0 : static_cast<std::size_t>(data[0]) % size;
  const QString parent = fuzzString(data, split);
  const QString child = fuzzString(data + split, size - split);
  const QString rawUtf16 = fuzzUtf16(data, size);

  exerciseLocator(parent);
  exerciseLocator(child);
  exerciseLocator(rawUtf16);
  Q_UNUSED(dedup::validateWindowsPathComponent(QStringView(rawUtf16)));
  const QString normalizedParent = dedup::normalizePathForCompare(parent);
  const QString normalizedChild = dedup::normalizePathForCompare(child);
  if (dedup::normalizePathForCompare(normalizedParent) != normalizedParent)
  {
    qFatal("normalizePathForCompare must be idempotent");
  }
  const QString prefix = dedup::normalizeScopePrefixForCompare(parent);
  if (!prefix.isEmpty() && !prefix.endsWith(QLatin1Char('/')))
  {
    qFatal("normalized scope prefix must end in a slash");
  }

  const QString escaped = dedup::escapeSqlLikePattern(child);
  QStringList scopes{parent, child};
  if (size > 2)
  {
    scopes.append(fuzzString(data + 1, size - 1));
  }
  const dedup::ScopeLikeFilter likeFilter = dedup::buildScopeLikeFilter(scopes);

  Q_UNUSED(normalizedChild);
  Q_UNUSED(escaped);
  Q_UNUSED(likeFilter);
  Q_UNUSED(dedup::pathContains(parent, child));
  return 0;
}
