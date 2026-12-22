#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QStringView>
#include <QtCore/QtTypes>
#include <cstdint>
#include <expected>
#include <utility>

namespace dedup {

namespace detail {
struct NormalizedLocatorFactory;
}

struct PathSyntaxError
{
  enum class Code : std::uint8_t
  {
    Empty,
    Relative,
    DriveRelative,
    RootedWithoutDrive,
    InvalidDriveDesignator,
    UnsupportedNamespace,
    MalformedUnc,
    ExcessLeadingSeparators,
    AlternateDataStream,
    ReservedDosName,
    ControlCharacter,
    EmbeddedNull,
    UnpairedSurrogate,
    RootEscape,
    TrailingDotOrSpace,
    InvalidCharacter,
  };

  Code code{Code::Empty};
  qsizetype offset{-1};

  friend bool operator==(const PathSyntaxError&, const PathSyntaxError&) = default;
};

class NormalizedLocator final
{
public:
  enum class Kind : std::uint8_t
  {
    Drive = 1,
    Unc = 2,
  };

  [[nodiscard]] const QString& lexical() const noexcept
  {
    return m_lexical;
  }

  // Stable versioned BLOB key: "WL", version, kind, then the UTF-16LE lexical units. Component case
  // matters on purpose. Never infer physical authority from it.
  [[nodiscard]] const QByteArray& binaryKey() const noexcept
  {
    return m_binaryKey;
  }

  [[nodiscard]] Kind kind() const noexcept
  {
    return m_kind;
  }

  [[nodiscard]] bool wasExtended() const noexcept
  {
    return m_wasExtended;
  }

  [[nodiscard]] bool isNetwork() const noexcept
  {
    return m_kind == Kind::Unc;
  }

  // Returns a backslash locator for Windows API calls. It is text and authorizes nothing: callers
  // still have to open and validate an anchored handle.
  [[nodiscard]] QString nativeText() const;

private:
  friend struct detail::NormalizedLocatorFactory;
  friend std::expected<NormalizedLocator, PathSyntaxError>
    parseWindowsAbsoluteLocator(QStringView input);

  NormalizedLocator(QString lexical, QByteArray binaryKey, Kind kind, bool wasExtended)
    : m_lexical(std::move(lexical))
    , m_binaryKey(std::move(binaryKey))
    , m_kind(kind)
    , m_wasExtended(wasExtended)
  {}

  QString m_lexical;
  QByteArray m_binaryKey;
  Kind m_kind{Kind::Drive};
  bool m_wasExtended{false};
};

[[nodiscard]] std::expected<NormalizedLocator, PathSyntaxError>
  parseWindowsAbsoluteLocator(QStringView input);

// Validates one literal path component with the same UTF-16, DOS-name, ADS, trailing-dot/space and
// character rules as the absolute parser. Empty, "." and ".." are not valid.
[[nodiscard]] std::expected<void, PathSyntaxError>
  validateWindowsPathComponent(QStringView component);

[[nodiscard]] QString pathSyntaxErrorName(PathSyntaxError error);

}  // namespace dedup
