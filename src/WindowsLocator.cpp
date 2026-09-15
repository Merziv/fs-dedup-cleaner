#include "WindowsLocator.h"

#include <QtCore/QChar>
#include <QtCore/QStringList>

#include <algorithm>

namespace dedup {

namespace detail {

struct NormalizedLocatorFactory
{
  static NormalizedLocator
    make(QString lexical, QByteArray binaryKey, NormalizedLocator::Kind kind, bool wasExtended)
  {
    return NormalizedLocator(std::move(lexical), std::move(binaryKey), kind, wasExtended);
  }
};

}  // namespace detail

namespace {

using ErrorCode = PathSyntaxError::Code;
using ParseResult = std::expected<NormalizedLocator, PathSyntaxError>;
using ComponentResult = std::expected<void, PathSyntaxError>;

constexpr unsigned char kBinaryFormatVersion = 1;

bool isSeparator(QChar character) noexcept
{
  return character == QLatin1Char('/') || character == QLatin1Char('\\');
}

bool isAsciiLetter(QChar character) noexcept
{
  const ushort value = character.unicode();
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

QChar asciiUpper(QChar character) noexcept
{
  const ushort value = character.unicode();
  return value >= 'a' && value <= 'z' ? QChar(static_cast<ushort>(value - ('a' - 'A'))) : character;
}

bool asciiEquals(QChar character, char expectedUpper) noexcept
{
  return asciiUpper(character).unicode() == static_cast<ushort>(expectedUpper);
}

bool matchesAsciiToken(QStringView input, qsizetype offset, const char* token) noexcept
{
  qsizetype index = 0;
  while (token[index] != '\0')
  {
    if (offset + index >= input.size() || !asciiEquals(input.at(offset + index), token[index]))
    {
      return false;
    }
    ++index;
  }
  return true;
}

bool equalsAsciiToken(QStringView input, const char* token) noexcept
{
  qsizetype index = 0;
  while (token[index] != '\0')
  {
    if (index >= input.size() || !asciiEquals(input.at(index), token[index]))
    {
      return false;
    }
    ++index;
  }
  return index == input.size();
}

PathSyntaxError error(ErrorCode code, qsizetype offset) noexcept
{
  return PathSyntaxError{code, offset};
}

std::expected<void, PathSyntaxError> validateCodeUnits(QStringView input)
{
  for (qsizetype index = 0; index < input.size(); ++index)
  {
    const ushort value = input.at(index).unicode();
    if (value == 0)
    {
      return std::unexpected(error(ErrorCode::EmbeddedNull, index));
    }
    if (value < 0x20 || (value >= 0x7f && value <= 0x9f))
    {
      return std::unexpected(error(ErrorCode::ControlCharacter, index));
    }
    if (QChar::isHighSurrogate(value))
    {
      if (index + 1 >= input.size() || !QChar::isLowSurrogate(input.at(index + 1).unicode()))
      {
        return std::unexpected(error(ErrorCode::UnpairedSurrogate, index));
      }
      ++index;
    }
    else if (QChar::isLowSurrogate(value))
    {
      return std::unexpected(error(ErrorCode::UnpairedSurrogate, index));
    }
  }
  return {};
}

bool isReservedDosBase(QStringView component)
{
  const qsizetype dot = component.indexOf(QLatin1Char('.'));
  const QStringView baseView = component.first(dot < 0 ? component.size() : dot);
  // Every reserved base is 3, 4, 6 or 7 ASCII characters.  An all-ASCII base
  // upper-cases one-to-one, so other lengths can be rejected without the
  // allocating upper-case copy that every path component used to pay for.
  if (std::ranges::all_of(baseView, [](const QChar character) {
        return character.unicode() < 0x80U;
      }))
  {
    const qsizetype length = baseView.size();
    if (length != 3 && length != 4 && length != 6 && length != 7)
    {
      return false;
    }
  }
  const QString base = baseView.toString().toUpper();
  if (
    base == QStringLiteral("CON") || base == QStringLiteral("PRN") || base == QStringLiteral("AUX")
    || base == QStringLiteral("NUL") || base == QStringLiteral("CONIN$")
    || base == QStringLiteral("CONOUT$") || base == QStringLiteral("CLOCK$"))
  {
    return true;
  }

  if (
    base.size() != 4
    || (base.first(3) != QStringLiteral("COM") && base.first(3) != QStringLiteral("LPT")))
  {
    return false;
  }

  const QChar suffix = base.back();
  return (suffix >= QLatin1Char('1') && suffix <= QLatin1Char('9')) || suffix == QChar(0x00b9)
         || suffix == QChar(0x00b2) || suffix == QChar(0x00b3);
}

ComponentResult validateOrdinaryComponent(QStringView component, qsizetype inputOffset)
{
  // Raw code-unit switch: this runs for every discovered path component, so
  // avoid per-character QChar/QLatin1Char comparisons.
  const char16_t* const codeUnits = component.utf16();
  const qsizetype length = component.size();
  for (qsizetype index = 0; index < length; ++index)
  {
    switch (codeUnits[index])
    {
    case u':':
      return std::unexpected(error(ErrorCode::AlternateDataStream, inputOffset + index));
    case u'/':
    case u'\\':
    case u'<':
    case u'>':
    case u'"':
    case u'|':
    case u'?':
    case u'*':
      return std::unexpected(error(ErrorCode::InvalidCharacter, inputOffset + index));
    default:
      break;
    }
  }

  if (
    !component.isEmpty()
    && (component.back() == QLatin1Char('.') || component.back() == QLatin1Char(' ')))
  {
    return std::unexpected(
      error(ErrorCode::TrailingDotOrSpace, inputOffset + component.size() - 1));
  }
  if (isReservedDosBase(component))
  {
    return std::unexpected(error(ErrorCode::ReservedDosName, inputOffset));
  }
  return {};
}

std::expected<QStringList, PathSyntaxError> parseTailComponents(QStringView input, qsizetype offset)
{
  QStringList components;
  qsizetype cursor = offset;
  while (cursor < input.size())
  {
    while (cursor < input.size() && isSeparator(input.at(cursor)))
    {
      ++cursor;
    }
    if (cursor >= input.size())
    {
      break;
    }

    const qsizetype componentStart = cursor;
    while (cursor < input.size() && !isSeparator(input.at(cursor)))
    {
      ++cursor;
    }
    const QStringView component = input.sliced(componentStart, cursor - componentStart);
    if (component == QStringView(u"."))
    {
      continue;
    }
    if (component == QStringView(u".."))
    {
      if (components.isEmpty())
      {
        return std::unexpected(error(ErrorCode::RootEscape, componentStart));
      }
      components.removeLast();
      continue;
    }

    const ComponentResult validity = validateOrdinaryComponent(component, componentStart);
    if (!validity)
    {
      return std::unexpected(validity.error());
    }
    components.push_back(component.toString());
  }
  return components;
}

QByteArray makeBinaryKey(QStringView lexical, NormalizedLocator::Kind kind)
{
  QByteArray bytes;
  bytes.reserve(4 + lexical.size() * 2);
  bytes.append('W');
  bytes.append('L');
  bytes.append(static_cast<char>(kBinaryFormatVersion));
  bytes.append(static_cast<char>(kind));
  for (const QChar character : lexical)
  {
    const ushort codeUnit = character.unicode();
    bytes.append(static_cast<char>(codeUnit & 0xffU));
    bytes.append(static_cast<char>((codeUnit >> 8U) & 0xffU));
  }
  return bytes;
}

ParseResult
  finish(QString root, const QStringList& tail, NormalizedLocator::Kind kind, bool wasExtended)
{
  QString lexical = std::move(root);
  if (!tail.isEmpty())
  {
    if (!lexical.endsWith(QLatin1Char('/')))
    {
      lexical += QLatin1Char('/');
    }
    lexical += tail.join(QLatin1Char('/'));
  }
  QByteArray binaryKey = makeBinaryKey(lexical, kind);
  return detail::NormalizedLocatorFactory::make(
    std::move(lexical), std::move(binaryKey), kind, wasExtended);
}

ParseResult
  parseDrive(QStringView input, qsizetype driveOffset, qsizetype tailOffset, bool wasExtended)
{
  const auto tail = parseTailComponents(input, tailOffset);
  if (!tail)
  {
    return std::unexpected(tail.error());
  }

  QString root;
  root.reserve(3);
  root += asciiUpper(input.at(driveOffset));
  root += QStringLiteral(":/");
  return finish(std::move(root), *tail, NormalizedLocator::Kind::Drive, wasExtended);
}

ParseResult parseUnc(QStringView input, qsizetype serverOffset, bool wasExtended)
{
  qsizetype cursor = serverOffset;
  while (cursor < input.size() && !isSeparator(input.at(cursor)))
  {
    ++cursor;
  }
  if (cursor == serverOffset || cursor >= input.size())
  {
    return std::unexpected(error(ErrorCode::MalformedUnc, serverOffset));
  }

  const QStringView server = input.sliced(serverOffset, cursor - serverOffset);
  if (server == QStringView(u".") || server == QStringView(u".."))
  {
    return std::unexpected(error(ErrorCode::MalformedUnc, serverOffset));
  }
  const ComponentResult serverValidity = validateOrdinaryComponent(server, serverOffset);
  if (!serverValidity)
  {
    return std::unexpected(serverValidity.error());
  }

  const qsizetype shareOffset = cursor + 1;
  if (shareOffset >= input.size() || isSeparator(input.at(shareOffset)))
  {
    return std::unexpected(error(ErrorCode::MalformedUnc, shareOffset));
  }

  cursor = shareOffset;
  while (cursor < input.size() && !isSeparator(input.at(cursor)))
  {
    ++cursor;
  }
  const QStringView share = input.sliced(shareOffset, cursor - shareOffset);
  if (share == QStringView(u".") || share == QStringView(u".."))
  {
    return std::unexpected(error(ErrorCode::MalformedUnc, shareOffset));
  }
  // These are Windows IPC namespaces, not filesystem shares. Treating them as
  // ordinary UNC locators would bypass the explicit device/pipe namespace
  // rejection above (for example, \\server\pipe\name).
  if (equalsAsciiToken(share, "PIPE") || equalsAsciiToken(share, "MAILSLOT"))
  {
    return std::unexpected(error(ErrorCode::UnsupportedNamespace, shareOffset));
  }
  const ComponentResult shareValidity = validateOrdinaryComponent(share, shareOffset);
  if (!shareValidity)
  {
    return std::unexpected(shareValidity.error());
  }

  const auto tail = parseTailComponents(input, cursor);
  if (!tail)
  {
    return std::unexpected(tail.error());
  }
  const QString root =
    QStringLiteral("//") + server.toString() + QLatin1Char('/') + share.toString();
  return finish(root, *tail, NormalizedLocator::Kind::Unc, wasExtended);
}

}  // namespace

std::expected<NormalizedLocator, PathSyntaxError> parseWindowsAbsoluteLocator(QStringView input)
{
  if (input.isEmpty())
  {
    return std::unexpected(error(ErrorCode::Empty, 0));
  }

  const auto codeUnitsValid = validateCodeUnits(input);
  if (!codeUnitsValid)
  {
    return std::unexpected(codeUnitsValid.error());
  }

  qsizetype leadingSeparators = 0;
  while (leadingSeparators < input.size() && isSeparator(input.at(leadingSeparators)))
  {
    ++leadingSeparators;
  }
  if (leadingSeparators >= 3)
  {
    return std::unexpected(error(ErrorCode::ExcessLeadingSeparators, 2));
  }
  if (leadingSeparators == 1)
  {
    return std::unexpected(error(ErrorCode::RootedWithoutDrive, 0));
  }

  if (leadingSeparators == 2)
  {
    if (input.size() >= 4 && input.at(2) == QLatin1Char('.') && isSeparator(input.at(3)))
    {
      return std::unexpected(error(ErrorCode::UnsupportedNamespace, 2));
    }

    if (input.size() >= 4 && input.at(2) == QLatin1Char('?') && isSeparator(input.at(3)))
    {
      constexpr qsizetype kExtendedBodyOffset = 4;
      if (
        input.size() >= kExtendedBodyOffset + 3
        && matchesAsciiToken(input, kExtendedBodyOffset, "UNC"))
      {
        if (input.size() == kExtendedBodyOffset + 3)
        {
          return std::unexpected(error(ErrorCode::MalformedUnc, kExtendedBodyOffset + 3));
        }
        if (isSeparator(input.at(kExtendedBodyOffset + 3)))
        {
          return parseUnc(input, kExtendedBodyOffset + 4, true);
        }
        return std::unexpected(error(ErrorCode::UnsupportedNamespace, kExtendedBodyOffset));
      }

      if (
        input.size() >= kExtendedBodyOffset + 2 && isAsciiLetter(input.at(kExtendedBodyOffset))
        && input.at(kExtendedBodyOffset + 1) == QLatin1Char(':'))
      {
        if (
          input.size() == kExtendedBodyOffset + 2
          || !isSeparator(input.at(kExtendedBodyOffset + 2)))
        {
          return std::unexpected(error(ErrorCode::DriveRelative, kExtendedBodyOffset + 2));
        }
        return parseDrive(input, kExtendedBodyOffset, kExtendedBodyOffset + 3, true);
      }
      return std::unexpected(error(ErrorCode::UnsupportedNamespace, kExtendedBodyOffset));
    }

    return parseUnc(input, 2, false);
  }

  if (input.size() >= 2 && input.at(1) == QLatin1Char(':'))
  {
    if (!isAsciiLetter(input.at(0)))
    {
      return std::unexpected(error(ErrorCode::InvalidDriveDesignator, 0));
    }
    if (input.size() == 2 || !isSeparator(input.at(2)))
    {
      return std::unexpected(error(ErrorCode::DriveRelative, 2));
    }
    return parseDrive(input, 0, 3, false);
  }

  return std::unexpected(error(ErrorCode::Relative, 0));
}

std::expected<void, PathSyntaxError> validateWindowsPathComponent(QStringView component)
{
  if (component.isEmpty())
  {
    return std::unexpected(error(ErrorCode::Empty, 0));
  }
  const auto codeUnitsValid = validateCodeUnits(component);
  if (!codeUnitsValid)
  {
    return std::unexpected(codeUnitsValid.error());
  }
  if (component == QStringView(u".") || component == QStringView(u".."))
  {
    return std::unexpected(error(ErrorCode::RootEscape, 0));
  }
  return validateOrdinaryComponent(component, 0);
}

QString NormalizedLocator::nativeText() const
{
  QString native = m_lexical;
  native.replace(QLatin1Char('/'), QLatin1Char('\\'));
  // Prefix long ordinary spellings as well. Relying only on longPathAware plus the machine-wide
  // registry policy would make a syntactically accepted locator fail nondeterministically.
  constexpr qsizetype kLegacyDirectoryPathLimit = 248;
  if (!m_wasExtended && native.size() < kLegacyDirectoryPathLimit)
  {
    return native;
  }
  if (m_kind == Kind::Unc)
  {
    return QStringLiteral("\\\\?\\UNC\\") + native.sliced(2);
  }
  return QStringLiteral("\\\\?\\") + native;
}

QString pathSyntaxErrorName(PathSyntaxError pathError)
{
  switch (pathError.code)
  {
    case ErrorCode::Empty:
      return QStringLiteral("empty");
    case ErrorCode::Relative:
      return QStringLiteral("relative");
    case ErrorCode::DriveRelative:
      return QStringLiteral("drive-relative");
    case ErrorCode::RootedWithoutDrive:
      return QStringLiteral("rooted-without-drive");
    case ErrorCode::InvalidDriveDesignator:
      return QStringLiteral("invalid-drive-designator");
    case ErrorCode::UnsupportedNamespace:
      return QStringLiteral("unsupported-namespace");
    case ErrorCode::MalformedUnc:
      return QStringLiteral("malformed-unc");
    case ErrorCode::ExcessLeadingSeparators:
      return QStringLiteral("excess-leading-separators");
    case ErrorCode::AlternateDataStream:
      return QStringLiteral("alternate-data-stream");
    case ErrorCode::ReservedDosName:
      return QStringLiteral("reserved-dos-name");
    case ErrorCode::ControlCharacter:
      return QStringLiteral("control-character");
    case ErrorCode::EmbeddedNull:
      return QStringLiteral("embedded-null");
    case ErrorCode::UnpairedSurrogate:
      return QStringLiteral("unpaired-surrogate");
    case ErrorCode::RootEscape:
      return QStringLiteral("root-escape");
    case ErrorCode::TrailingDotOrSpace:
      return QStringLiteral("trailing-dot-or-space");
    case ErrorCode::InvalidCharacter:
      return QStringLiteral("invalid-character");
  }
  return QStringLiteral("unknown");
}

}  // namespace dedup
