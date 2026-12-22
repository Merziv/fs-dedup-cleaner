#pragma once

#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtGui/QImage>
#include <QtQuick/QQuickImageProvider>
#include <atomic>
#include <list>
#include <memory>

namespace dedup {
class MediaWorkerClient;
}

class ThumbnailImageResponse;
struct ThumbnailInFlightLoad;
struct ThumbnailProviderLifetime;
struct ThumbnailProviderState;

class ThumbnailProvider : public QQuickAsyncImageProvider
{
public:
  struct Diagnostics final
  {
    int queuedLoads = 0;
    int activeLoads = 0;
    int inFlightKeys = 0;
    qint64 admittedBytes = 0;
    quint64 admittedLoads = 0;
  };

  ThumbnailProvider();
  // While the flag is true, preview helpers run at background CPU/I/O
  // priority (the application sets it for the duration of a scan).
  explicit ThumbnailProvider(std::shared_ptr<const std::atomic_bool> backgroundPriority);
  ~ThumbnailProvider();

  QQuickImageResponse* requestImageResponse(const QString& id, const QSize& requestedSize) override;
  QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;
  [[nodiscard]] Diagnostics diagnostics() const;
  static QImage makeMediaPlaceholder(const QString& path, const QSize& size, bool isVideo);
  // Error text of a failed async preview. It only shows up in Qt's QML warning, where main.cpp
  // matches it to log this expected failure below warning level. The tile shows its own text.
  static QString previewUnavailableError()
  {
    return QStringLiteral("Preview unavailable");
  }

private:
  friend class ThumbnailImageResponse;

  static QSize parseTargetSize(const QString& id, const QSize& requestedSize);
  static QString parsePath(const QString& id);
  static QString parseRevision(const QString& id);
  static quint64 parseGeneration(const QString& id);
  static quint64 parseAttempt(const QString& id);
  static QString getMediaClassification(const QString& path, bool* outIsVideo = nullptr);
  static bool isLikelyImagePath(const QString& path);
  static bool isLikelyVideoPath(const QString& path);
  static QImage cachedMediaPlaceholder(const QString& path, const QSize& size, bool isVideo);
  static QString normalizePathForCache(const QString& path);
  static qint64 imageBytes(const QImage& image);

  static QImage loadImageThumbnail(
    const std::shared_ptr<ThumbnailProviderState>& state,
    const QString& path,
    const QSize& size,
    const std::atomic_bool* cancelToken);
  static QImage loadVideoThumbnail(
    const std::shared_ptr<ThumbnailProviderState>& state,
    const QString& path,
    const QSize& size,
    const std::atomic_bool* cancelToken);
  static QImage loadThumbnail(
    const std::shared_ptr<ThumbnailProviderState>& state,
    const QString& id,
    QSize* size,
    const QSize& requestedSize,
    const std::atomic_bool* cancelToken,
    bool returnPlaceholderOnFailure);
  static QString cacheKeyFor(
    const QString& path, const QSize& size, const QString& revision, quint64 generation);
  static void insertIntoCache(
    const std::shared_ptr<ThumbnailProviderState>& state, const QString& key, const QImage& image);
  static void
    touchCacheEntryLocked(const std::shared_ptr<ThumbnailProviderState>& state, const QString& key);

  std::shared_ptr<ThumbnailProviderState> m_state;
};
