#include "ThumbnailProvider.h"

#include "Diagnostics.h"
#include "MediaWorkerClient.h"

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QByteArray>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QFutureWatcher>
#include <QtCore/QMutexLocker>
#include <QtCore/QPromise>
#include <QtCore/QSemaphore>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtCore/qscopeguard.h>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QLinearGradient>
#include <QtGui/QPainter>
#include <algorithm>
#include <array>
#include <list>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace {

QThreadPool& thumbnailThreadPool()
{
  static QThreadPool pool;
  static const bool configured = []() {
    pool.setMaxThreadCount(2);
    pool.setExpiryTimeout(30 * 1000);
    return true;
  }();
  static_cast<void>(configured);
  return pool;
}

QSemaphore& thumbnailDecodeSemaphore()
{
  static QSemaphore semaphore(3);
  return semaphore;
}

QSemaphore& videoThumbnailDecodeSemaphore()
{
  // The FFmpeg helper may use its full 1 GiB per process for MOV and high-resolution MP4. Run one
  // video at a time so two visible sizes of the same file cannot add up to 2 GiB.
  static QSemaphore semaphore(1);
  return semaphore;
}

class SemaphoreReleaseGuard
{
public:
  // timeoutMs applies only without a cancel token.
  explicit SemaphoreReleaseGuard(
    QSemaphore& semaphore, const int timeoutMs = 0, const std::atomic_bool* cancelToken = nullptr)
    : m_semaphore(semaphore)
    , m_acquired(m_semaphore.tryAcquire(1, cancelToken != nullptr ? 0 : qMax(0, timeoutMs)))
  {
    while (!m_acquired && cancelToken != nullptr && !cancelToken->load())
    {
      m_acquired = m_semaphore.tryAcquire(1, 100);
    }
  }

  ~SemaphoreReleaseGuard()
  {
    if (m_acquired)
    {
      m_semaphore.release();
    }
  }

  SemaphoreReleaseGuard(const SemaphoreReleaseGuard&) = delete;
  SemaphoreReleaseGuard& operator=(const SemaphoreReleaseGuard&) = delete;

  [[nodiscard]] bool acquired() const
  {
    return m_acquired;
  }

private:
  QSemaphore& m_semaphore;
  bool m_acquired = false;
};

constexpr std::array<QLatin1StringView, 11> kImageExtensions = {
  QLatin1StringView("jpg"),
  QLatin1StringView("jpeg"),
  QLatin1StringView("png"),
  QLatin1StringView("bmp"),
  QLatin1StringView("gif"),
  QLatin1StringView("tif"),
  QLatin1StringView("tiff"),
  QLatin1StringView("webp"),
  QLatin1StringView("heic"),
  QLatin1StringView("heif"),
  QLatin1StringView("avif"),
};

constexpr std::array<QLatin1StringView, 11> kVideoExtensions = {
  QLatin1StringView("mp4"),
  QLatin1StringView("mov"),
  QLatin1StringView("mkv"),
  QLatin1StringView("avi"),
  QLatin1StringView("wmv"),
  QLatin1StringView("flv"),
  QLatin1StringView("webm"),
  QLatin1StringView("m4v"),
  QLatin1StringView("ts"),
  QLatin1StringView("mpeg"),
  QLatin1StringView("mpg"),
};

template<std::size_t Size>
bool containsExtension(const std::array<QLatin1StringView, Size>& extensions, const QString& value)
{
  return std::ranges::any_of(
    extensions, [&value](QLatin1StringView extension) { return value == extension; });
}

QString queryPartFromId(const QString& id)
{
  const qsizetype queryIndex = id.indexOf(QLatin1Char('?'));
  if (queryIndex < 0)
  {
    return {};
  }
  return id.mid(queryIndex + 1);
}

QImage composeIntoCanvas(const QImage& source, const QSize& targetSize)
{
  if (source.isNull())
  {
    return {};
  }

  QImage image = source;
  if (image.size() != targetSize)
  {
    const QSize scaledSize = image.size().scaled(targetSize, Qt::KeepAspectRatio);
    image = image.scaled(scaledSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
  }

  if (image.size() == targetSize)
  {
    return image;
  }

  QImage canvas(targetSize, QImage::Format_ARGB32_Premultiplied);
  canvas.fill(QColor(QStringLiteral("#0c1621")));

  QPainter painter(&canvas);
  painter.setRenderHint(QPainter::Antialiasing, true);
  painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

  const int x = (canvas.width() - image.width()) / 2;
  const int y = (canvas.height() - image.height()) / 2;
  painter.drawImage(x, y, image);
  return canvas;
}

}  // namespace

struct ThumbnailProviderLifetime
{
  std::mutex mutex;
  std::vector<std::weak_ptr<std::atomic_bool>> cancelTokens;
  int queuedLoads = 0;
  int activeLoads = 0;
  qint64 inFlightBytes = 0;
  quint64 newestGeneration = 0;
  quint64 admittedLoads = 0;
  bool shuttingDown = false;
};

struct ThumbnailInFlightLoad
{
  std::shared_ptr<std::atomic_bool> cancelToken = std::make_shared<std::atomic_bool>(false);
  QPromise<QImage> promise;
  QFuture<QImage> future;
  std::atomic_int subscribers = 0;
  std::atomic_bool completed = false;

  ThumbnailInFlightLoad() : future(promise.future())
  {}
};

struct ThumbnailProviderState
{
  QMutex cacheMutex;
  QHash<QString, QImage> cache;
  QHash<QString, qint64> recentFailureUntilMs;
  QHash<QString, std::shared_ptr<ThumbnailInFlightLoad>> inFlightLoads;
  std::list<QString> cacheOrder;
  QHash<QString, std::list<QString>::iterator> cacheOrderPositions;
  qint64 cacheBytes = 0;
  std::shared_ptr<ThumbnailProviderLifetime> lifetime =
    std::make_shared<ThumbnailProviderLifetime>();
  std::shared_ptr<dedup::MediaWorkerClient> mediaWorker =
    std::make_shared<dedup::MediaWorkerClient>();
};

namespace {

void completeThumbnailLoad(
  const std::shared_ptr<ThumbnailProviderState>& state,
  const QString& key,
  const std::shared_ptr<ThumbnailInFlightLoad>& load,
  const QImage& image)
{
  if (load == nullptr || load->completed.exchange(true))
  {
    return;
  }
  if (state != nullptr)
  {
    QMutexLocker locker(&state->cacheMutex);
    const auto it = state->inFlightLoads.constFind(key);
    if (it != state->inFlightLoads.constEnd() && it.value() == load)
    {
      state->inFlightLoads.erase(it);
    }
  }
  load->promise.addResult(image);
  load->promise.finish();
}

}  // namespace

class ThumbnailImageResponse : public QQuickImageResponse
{
public:
  ThumbnailImageResponse(
    std::shared_ptr<ThumbnailProviderState> state, QString id, QSize requestedSize)
    : m_cancelled(std::make_shared<std::atomic_bool>(false))
    , m_watcher(new QFutureWatcher<QImage>(this))
  {
    connect(m_watcher, &QFutureWatcher<QImage>::finished, this, [this]() {
      if (!m_cancelled->load())
      {
        m_image = m_watcher->result();
        if (m_image.isNull())
        {
          m_error = ThumbnailProvider::previewUnavailableError();
        }
      }
      releaseSubscription();
      emit finished();
    });

    const QSize admissionSize = ThumbnailProvider::parseTargetSize(id, requestedSize);
    m_placeholderSize = admissionSize;
    m_placeholderPath = ThumbnailProvider::parsePath(id);
    ThumbnailProvider::getMediaClassification(m_placeholderPath, &m_placeholderIsVideo);
    if (state == nullptr || state->lifetime == nullptr)
    {
      QTimer::singleShot(0, this, [this]() {
        m_error = ThumbnailProvider::previewUnavailableError();
        emit finished();
      });
      return;
    }

    const QString revision = ThumbnailProvider::parseRevision(id);
    const quint64 generation = ThumbnailProvider::parseGeneration(id);
    const quint64 attempt = ThumbnailProvider::parseAttempt(id);
    const QString cacheKey =
      ThumbnailProvider::cacheKeyFor(m_placeholderPath, admissionSize, revision, generation);
    const QString key =
      cacheKey + QStringLiteral("|jobgen:%1|attempt:%2").arg(generation).arg(attempt);
    bool ownsLoad = false;
    {
      QMutexLocker locker(&state->cacheMutex);
      const auto existing = state->inFlightLoads.constFind(key);
      // A cancelled load stays in the map until its thread ends and only delivers an empty image.
      if (existing != state->inFlightLoads.constEnd() && !existing.value()->cancelToken->load())
      {
        m_load = existing.value();
      }
      else
      {
        m_load = std::make_shared<ThumbnailInFlightLoad>();
        state->inFlightLoads.insert(key, m_load);
        ownsLoad = true;
      }
      m_load->subscribers.fetch_add(1, std::memory_order_relaxed);
    }
    m_watcher->setFuture(m_load->future);
    if (!ownsLoad)
    {
      return;
    }

    const std::shared_ptr<ThumbnailProviderLifetime> lifetime = state->lifetime;
    const std::shared_ptr<std::atomic_bool> cancelToken = m_load->cancelToken;
    const qint64 admissionBytes = qBound<qint64>(
      1,
      static_cast<qint64>(admissionSize.width()) * admissionSize.height() * 4LL,
      16LL * 1024LL * 1024LL);
    bool admitted = false;
    {
      constexpr int kMaxOutstandingThumbnailLoads = 64;
      constexpr qint64 kMaxInFlightThumbnailBytes = 128LL * 1024LL * 1024LL;
      std::lock_guard<std::mutex> lock(lifetime->mutex);
      if (lifetime->shuttingDown)
      {
        cancelToken->store(true);
      }
      else
      {
        lifetime->cancelTokens.erase(
          std::remove_if(
            lifetime->cancelTokens.begin(),
            lifetime->cancelTokens.end(),
            [](const std::weak_ptr<std::atomic_bool>& token) { return token.expired(); }),
          lifetime->cancelTokens.end());
        if (generation > 0 && generation < lifetime->newestGeneration)
        {
          cancelToken->store(true);
        }
        else
        {
          if (generation > lifetime->newestGeneration)
          {
            lifetime->newestGeneration = generation;
            for (const std::weak_ptr<std::atomic_bool>& weakToken : lifetime->cancelTokens)
            {
              if (const std::shared_ptr<std::atomic_bool> token = weakToken.lock())
              {
                token->store(true);
              }
            }
          }
        }
        if (
          cancelToken->load()
          || lifetime->queuedLoads + lifetime->activeLoads >= kMaxOutstandingThumbnailLoads
          || lifetime->inFlightBytes + admissionBytes > kMaxInFlightThumbnailBytes)
        {
          cancelToken->store(true);
        }
        else
        {
          lifetime->queuedLoads += 1;
          lifetime->inFlightBytes += admissionBytes;
          lifetime->admittedLoads += 1;
          lifetime->cancelTokens.push_back(cancelToken);
          admitted = true;
        }
      }
    }

    if (!admitted)
    {
      completeThumbnailLoad(state, key, m_load, QImage());
      return;
    }

    static_cast<void>(QtConcurrent::run(
      &thumbnailThreadPool(),
      [state,
       lifetime,
       load = m_load,
       key,
       id = std::move(id),
       requestedSize,
       admissionBytes]() mutable {
        {
          std::lock_guard<std::mutex> lock(lifetime->mutex);
          if (lifetime->queuedLoads > 0)
          {
            lifetime->queuedLoads -= 1;
          }
          if (lifetime->shuttingDown || load->cancelToken->load())
          {
            lifetime->inFlightBytes = qMax<qint64>(0, lifetime->inFlightBytes - admissionBytes);
            completeThumbnailLoad(state, key, load, QImage());
            return;
          }
          lifetime->activeLoads += 1;
        }
        const auto activeLoad = qScopeGuard([lifetime, admissionBytes]() {
          std::lock_guard<std::mutex> lock(lifetime->mutex);
          lifetime->activeLoads -= 1;
          lifetime->inFlightBytes = qMax<qint64>(0, lifetime->inFlightBytes - admissionBytes);
        });

        QSize actualSize;
        QImage image = ThumbnailProvider::loadThumbnail(
          state, id, &actualSize, requestedSize, load->cancelToken.get(), false);
        if (load->cancelToken->load())
        {
          image = {};
        }
        completeThumbnailLoad(state, key, load, image);
      }));
  }

  ~ThumbnailImageResponse() override
  {
    cancel();
  }

  QQuickTextureFactory* textureFactory() const override
  {
    return QQuickTextureFactory::textureFactoryForImage(m_image);
  }

  QString errorString() const override
  {
    return m_error;
  }

public slots:
  void cancel() override
  {
    m_cancelled->store(true);
    releaseSubscription();
  }

private:
  void releaseSubscription()
  {
    if (m_subscriptionReleased.exchange(true) || m_load == nullptr)
    {
      return;
    }
    if (
      m_load->subscribers.fetch_sub(1, std::memory_order_acq_rel) == 1
      && !m_load->completed.load(std::memory_order_acquire))
    {
      m_load->cancelToken->store(true, std::memory_order_release);
    }
  }

  std::shared_ptr<std::atomic_bool> m_cancelled;
  std::shared_ptr<ThumbnailInFlightLoad> m_load;
  std::atomic_bool m_subscriptionReleased = false;
  QFutureWatcher<QImage>* m_watcher = nullptr;
  QImage m_image;
  QString m_error;
  QString m_placeholderPath;
  QSize m_placeholderSize;
  bool m_placeholderIsVideo = false;
};

ThumbnailProvider::ThumbnailProvider() : ThumbnailProvider(nullptr)
{}

ThumbnailProvider::ThumbnailProvider(std::shared_ptr<const std::atomic_bool> backgroundPriority)
  : QQuickAsyncImageProvider(), m_state(std::make_shared<ThumbnailProviderState>())
{
  dedup::MediaWorkerClient::Options options;
  options.backgroundPriority = std::move(backgroundPriority);
  m_state->mediaWorker = std::make_shared<dedup::MediaWorkerClient>(std::move(options));
  // shortcut: Qt 6.11 QGuiApplicationPrivate::colorProfileForA8Text/A32Text lazy-init their
  // shared_ptr<QColorTrcLut> unlocked, so two first-time drawText calls on the pool free the LUT
  // under a reader; warm it up here single-threaded, drop this once Qt guards it.
  static_cast<void>(makeMediaPlaceholder(QString(), QSize(96, 96), false));
}

ThumbnailProvider::~ThumbnailProvider()
{
  std::shared_ptr<ThumbnailProviderState> state = std::exchange(m_state, {});
  if (state == nullptr || state->lifetime == nullptr)
  {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(state->lifetime->mutex);
    state->lifetime->shuttingDown = true;
    for (const std::weak_ptr<std::atomic_bool>& weakToken : state->lifetime->cancelTokens)
    {
      if (const std::shared_ptr<std::atomic_bool> token = weakToken.lock())
      {
        token->store(true);
      }
    }
  }
  {
    QMutexLocker locker(&state->cacheMutex);
    for (auto it = state->inFlightLoads.begin(); it != state->inFlightLoads.end(); ++it)
    {
      const std::shared_ptr<ThumbnailInFlightLoad>& inFlightLoad = it.value();
      if (inFlightLoad != nullptr && inFlightLoad->cancelToken != nullptr)
      {
        inFlightLoad->cancelToken->store(true);
      }
    }
  }
}

ThumbnailProvider::Diagnostics ThumbnailProvider::diagnostics() const
{
  Diagnostics result;
  const std::shared_ptr<ThumbnailProviderState> state = m_state;
  if (state == nullptr || state->lifetime == nullptr)
  {
    return result;
  }
  {
    std::lock_guard<std::mutex> lock(state->lifetime->mutex);
    result.queuedLoads = state->lifetime->queuedLoads;
    result.activeLoads = state->lifetime->activeLoads;
    result.admittedBytes = state->lifetime->inFlightBytes;
    result.admittedLoads = state->lifetime->admittedLoads;
  }
  {
    QMutexLocker locker(&state->cacheMutex);
    result.inFlightKeys = state->inFlightLoads.size();
  }
  return result;
}

QQuickImageResponse*
  ThumbnailProvider::requestImageResponse(const QString& id, const QSize& requestedSize)
{
  return new ThumbnailImageResponse(m_state, id, requestedSize);
}

QSize ThumbnailProvider::parseTargetSize(const QString& id, const QSize& requestedSize)
{
  QSize target = requestedSize.isValid() ? requestedSize : QSize(640, 384);

  const QString queryPart = queryPartFromId(id);
  if (!queryPart.isEmpty())
  {
    QUrlQuery query;
    query.setQuery(queryPart);

    bool widthOk = false;
    bool heightOk = false;
    int width = query.queryItemValue(QStringLiteral("w")).toInt(&widthOk);
    int height = query.queryItemValue(QStringLiteral("h")).toInt(&heightOk);

    if (widthOk && width > 0)
    {
      target.setWidth(std::clamp(width, 48, 2048));
    }
    if (heightOk && height > 0)
    {
      target.setHeight(std::clamp(height, 48, 2048));
    }
  }

  if (target.width() <= 0)
  {
    target.setWidth(640);
  }
  if (target.height() <= 0)
  {
    target.setHeight(384);
  }

  return target;
}

QString ThumbnailProvider::parsePath(const QString& id)
{
  QString encodedPath = id;
  const qsizetype queryIndex = encodedPath.indexOf(QLatin1Char('?'));
  if (queryIndex >= 0)
  {
    encodedPath = encodedPath.left(queryIndex);
  }

  if (encodedPath.isEmpty())
  {
    return {};
  }

  if (!encodedPath.contains(QLatin1Char('%')))
  {
    QByteArray base64Candidate = encodedPath.toLatin1();
    constexpr qsizetype kBase64Quantum = 4;
    const qsizetype remainder = base64Candidate.size() % kBase64Quantum;
    if (remainder != 0)
    {
      base64Candidate.append(kBase64Quantum - remainder, '=');
    }
    const QByteArray decodedBase64 =
      QByteArray::fromBase64(base64Candidate, QByteArray::Base64UrlEncoding);
    if (!decodedBase64.isEmpty())
    {
      return QString::fromUtf8(decodedBase64);
    }
  }

  // Backward compatibility for older cached ids.
  return QUrl::fromPercentEncoding(encodedPath.toUtf8());
}

QString ThumbnailProvider::parseRevision(const QString& id)
{
  const qsizetype queryIndex = id.indexOf(QLatin1Char('?'));
  if (queryIndex < 0 || queryIndex >= id.size() - 1)
  {
    return {};
  }

  const QString query = id.mid(queryIndex + 1);
  const QStringList parts = query.split(QLatin1Char('&'), Qt::SkipEmptyParts);
  for (const QString& part : parts)
  {
    if (part.startsWith(QStringLiteral("rev=")))
    {
      return part.mid(4).left(64);
    }
  }
  return {};
}

quint64 ThumbnailProvider::parseGeneration(const QString& id)
{
  const QString queryPart = queryPartFromId(id);
  if (queryPart.isEmpty())
  {
    return 0;
  }
  QUrlQuery query;
  query.setQuery(queryPart);
  bool ok = false;
  const quint64 generation = query.queryItemValue(QStringLiteral("gen")).toULongLong(&ok);
  return ok ? generation : 0;
}

quint64 ThumbnailProvider::parseAttempt(const QString& id)
{
  const QString queryPart = queryPartFromId(id);
  if (queryPart.isEmpty())
  {
    return 0;
  }
  QUrlQuery query;
  query.setQuery(queryPart);
  bool ok = false;
  const quint64 attempt = query.queryItemValue(QStringLiteral("attempt")).toULongLong(&ok);
  return ok ? attempt : 0;
}

QString ThumbnailProvider::getMediaClassification(const QString& path, bool* outIsVideo)
{
  // Optimization: Extract extension once and classify, avoiding duplicate QFileInfo calls.
  const qsizetype dotIndex = path.lastIndexOf(QLatin1Char('.'));
  if (dotIndex < 0 || dotIndex >= path.length() - 1)
  {
    if (outIsVideo != nullptr)
    {
      *outIsVideo = false;
    }
    return {};
  }
  const QString extension = path.mid(dotIndex + 1).toLower();
  const bool isVideo = containsExtension(kVideoExtensions, extension);
  const bool isImage = containsExtension(kImageExtensions, extension);
  if (outIsVideo != nullptr)
  {
    *outIsVideo = isVideo;
  }
  return isImage || isVideo ? extension : QString();
}

bool ThumbnailProvider::isLikelyImagePath(const QString& path)
{
  bool isVideo = false;
  const QString ext = getMediaClassification(path, &isVideo);
  return !ext.isEmpty() && !isVideo;
}

bool ThumbnailProvider::isLikelyVideoPath(const QString& path)
{
  bool isVideo = false;
  getMediaClassification(path, &isVideo);
  return isVideo;
}

QString ThumbnailProvider::normalizePathForCache(const QString& path)
{
  QString normalized = QDir::cleanPath(QDir::fromNativeSeparators(path));
#ifdef Q_OS_WIN
  normalized = normalized.toLower();
#endif
  return normalized;
}

QString ThumbnailProvider::cacheKeyFor(
  const QString& path, const QSize& size, const QString& revision, const quint64 generation)
{
  const QString normalizedPath = normalizePathForCache(path);
  if (!revision.isEmpty())
  {
    return QStringLiteral("%1|rev:%2|%3x%4|v6")
      .arg(normalizedPath)
      .arg(revision)
      .arg(size.width())
      .arg(size.height());
  }

  return QStringLiteral("%1|gen:%2|%3x%4|v7")
    .arg(normalizedPath)
    .arg(generation)
    .arg(size.width())
    .arg(size.height());
}

qint64 ThumbnailProvider::imageBytes(const QImage& image)
{
  if (image.isNull())
  {
    return 0;
  }
  return static_cast<qint64>(image.bytesPerLine()) * static_cast<qint64>(image.height());
}

void ThumbnailProvider::insertIntoCache(
  const std::shared_ptr<ThumbnailProviderState>& state, const QString& key, const QImage& image)
{
  if (state == nullptr || key.isEmpty() || image.isNull())
  {
    return;
  }

  constexpr qsizetype kMaxCacheEntries = 96;
  constexpr qint64 kMaxCacheBytes = 48LL * 1024LL * 1024LL;

  const qint64 bytes = imageBytes(image);
  auto existing = state->cache.find(key);
  if (existing != state->cache.end())
  {
    state->cacheBytes -= imageBytes(existing.value());
    state->cache.erase(existing);
    const auto orderPosIt = state->cacheOrderPositions.find(key);
    if (orderPosIt != state->cacheOrderPositions.end())
    {
      state->cacheOrder.erase(orderPosIt.value());
      state->cacheOrderPositions.erase(orderPosIt);
    }
  }

  state->cache.insert(key, image);
  state->cacheOrder.push_back(key);
  state->cacheOrderPositions.insert(key, --state->cacheOrder.end());
  state->cacheBytes += bytes;

  qsizetype entriesToEvict = 0;
  if (state->cache.size() > kMaxCacheEntries)
  {
    entriesToEvict = state->cache.size() - kMaxCacheEntries + 16;
  }

  while ((entriesToEvict > 0 || state->cacheBytes > kMaxCacheBytes) && !state->cacheOrder.empty())
  {
    const QString evictKey = state->cacheOrder.front();
    auto evictIt = state->cache.find(evictKey);
    if (evictIt == state->cache.end())
    {
      const auto staleOrderIt = state->cacheOrderPositions.find(evictKey);
      if (staleOrderIt != state->cacheOrderPositions.end())
      {
        state->cacheOrder.erase(staleOrderIt.value());
        state->cacheOrderPositions.erase(staleOrderIt);
      }
      else
      {
        state->cacheOrder.pop_front();
      }
      continue;
    }
    state->cacheBytes -= imageBytes(evictIt.value());
    state->cache.erase(evictIt);

    const auto staleOrderIt = state->cacheOrderPositions.find(evictKey);
    if (staleOrderIt != state->cacheOrderPositions.end())
    {
      state->cacheOrderPositions.erase(staleOrderIt);
    }
    state->cacheOrder.pop_front();

    if (entriesToEvict > 0)
    {
      entriesToEvict--;
    }
  }
  state->cacheBytes = std::max<qint64>(state->cacheBytes, 0);
}

void ThumbnailProvider::touchCacheEntryLocked(
  const std::shared_ptr<ThumbnailProviderState>& state, const QString& key)
{
  if (state == nullptr)
  {
    return;
  }
  const auto orderPosIt = state->cacheOrderPositions.find(key);
  if (orderPosIt == state->cacheOrderPositions.end())
  {
    return;
  }

  state->cacheOrder.splice(state->cacheOrder.end(), state->cacheOrder, orderPosIt.value());
  orderPosIt.value() = --state->cacheOrder.end();
}

QImage ThumbnailProvider::loadImageThumbnail(
  const std::shared_ptr<ThumbnailProviderState>& state,
  const QString& path,
  const QSize& size,
  const std::atomic_bool* cancelToken)
{
  if (state == nullptr || state->mediaWorker == nullptr)
  {
    return {};
  }
  const dedup::MediaWorkerClient::Result decoded =
    state->mediaWorker->decodeThumbnail(path, size, dedup::MediaWorkerKind::Image, cancelToken);
  return decoded.image.isNull() ? QImage() : composeIntoCanvas(decoded.image, size);
}

QImage ThumbnailProvider::loadVideoThumbnail(
  const std::shared_ptr<ThumbnailProviderState>& state,
  const QString& path,
  const QSize& size,
  const std::atomic_bool* cancelToken)
{
  if (state == nullptr || state->mediaWorker == nullptr)
  {
    return {};
  }
  const dedup::MediaWorkerClient::Result decoded =
    state->mediaWorker->decodeThumbnail(path, size, dedup::MediaWorkerKind::Video, cancelToken);
  if (decoded.fallbackAttempted || decoded.image.isNull())
  {
    qCInfo(dedup::diagnostics::thumbnail)
      << "Video thumbnail decode"
      << "path" << dedup::diagnostics::pathForLog(path)
      << "extension" << QFileInfo(path).suffix().toLower()
      << "route" << static_cast<int>(decoded.decodeRoute)
      << "fallback_attempted" << decoded.fallbackAttempted
      << "elapsed_ms" << decoded.elapsedMs
      << "worker_status"
      << (decoded.workerStatus.has_value() ? static_cast<int>(*decoded.workerStatus) : -1)
      << "cancelled" << decoded.cancelled
      << "timed_out" << decoded.timedOut
      << "worker_failed" << decoded.workerFailed;
  }
  return decoded.image.isNull() ? QImage() : composeIntoCanvas(decoded.image, size);
}

QImage ThumbnailProvider::makeMediaPlaceholder(const QString& path, const QSize& size, bool isVideo)
{
  QImage image(size, QImage::Format_ARGB32_Premultiplied);

  QLinearGradient gradient(QPointF(0, 0), QPointF(size.width(), size.height()));
  gradient.setColorAt(0.0, QColor(QStringLiteral("#13293d")));
  gradient.setColorAt(
    1.0, isVideo ? QColor(QStringLiteral("#21374f")) : QColor(QStringLiteral("#1e3a31")));

  QPainter painter(&image);
  painter.setRenderHint(QPainter::Antialiasing, true);
  painter.fillRect(QRect(QPoint(0, 0), size), gradient);

  const int playSize = qMax(24, qMin(size.width(), size.height()) / 4);
  QPolygon playTriangle;
  playTriangle << QPoint(0, 0) << QPoint(playSize, playSize / 2) << QPoint(0, playSize);

  painter.save();
  painter.translate(
    static_cast<qreal>(size.width() - playSize) / 2.0,
    (static_cast<qreal>(size.height() - playSize) / 2.0) - 8.0);
  painter.setBrush(QColor(QStringLiteral("#e8f0f7")));
  painter.setPen(Qt::NoPen);
  painter.drawPolygon(playTriangle);
  painter.restore();

  painter.setPen(QColor(QStringLiteral("#e8f0f7")));

  QFont labelFont(QStringLiteral("Segoe UI"));
  labelFont.setPixelSize(12);
  labelFont.setBold(true);
  painter.setFont(labelFont);
  const QString kindLabel = isVideo ? QStringLiteral("VIDEO") : QStringLiteral("IMAGE");
  painter.drawText(QRect(0, size.height() - 36, size.width(), 16), Qt::AlignCenter, kindLabel);

  const QString ext = QFileInfo(path).suffix().toUpper();
  if (!ext.isEmpty())
  {
    QFont extFont(QStringLiteral("Segoe UI"));
    extFont.setPixelSize(10);
    painter.setFont(extFont);
    painter.setPen(QColor(QStringLiteral("#96acc2")));
    painter.drawText(QRect(0, size.height() - 20, size.width(), 14), Qt::AlignCenter, ext);
  }

  return image;
}

namespace {

QString placeholderCacheKey(const QString& path, const QSize& size, bool isVideo)
{
  const QString suffix = QFileInfo(path).suffix().toLower();
  return QStringLiteral("%1|%2x%3|%4")
    .arg(isVideo ? QStringLiteral("video") : QStringLiteral("image"))
    .arg(size.width())
    .arg(size.height())
    .arg(suffix);
}

QMutex& placeholderCacheMutex()
{
  static QMutex mutex;
  return mutex;
}

QHash<QString, QImage>& placeholderCache()
{
  static QHash<QString, QImage> cache;
  return cache;
}

qint64& placeholderCacheBytes()
{
  static qint64 bytes = 0;
  return bytes;
}

std::list<QString>& placeholderCacheOrder()
{
  static std::list<QString> order;
  return order;
}

}  // namespace

QImage
  ThumbnailProvider::cachedMediaPlaceholder(const QString& path, const QSize& size, bool isVideo)
{
  const QString key = placeholderCacheKey(path, size, isVideo);
  {
    QMutexLocker locker(&placeholderCacheMutex());
    const auto it = placeholderCache().constFind(key);
    if (it != placeholderCache().cend())
    {
      return it.value();
    }
  }

  QImage image = ThumbnailProvider::makeMediaPlaceholder(path, size, isVideo);
  if (image.isNull())
  {
    return image;
  }
  const qint64 bytes = ThumbnailProvider::imageBytes(image);
  constexpr qint64 kMaxPlaceholderCacheBytes = 16LL * 1024LL * 1024LL;
  if (bytes > kMaxPlaceholderCacheBytes)
  {
    return image;
  }

  {
    QMutexLocker locker(&placeholderCacheMutex());
    auto& cache = placeholderCache();
    const auto existingIt = cache.constFind(key);
    if (existingIt != cache.cend())
    {
      return existingIt.value();
    }

    auto& order = placeholderCacheOrder();
    auto& cacheBytes = placeholderCacheBytes();
    constexpr qsizetype kMaxPlaceholderCacheEntries = 32;
    while ((cache.size() >= kMaxPlaceholderCacheEntries
            || cacheBytes + bytes > kMaxPlaceholderCacheBytes)
           && !order.empty())
    {
      const QString evictKey = order.front();
      const auto evictIt = cache.find(evictKey);
      if (evictIt != cache.end())
      {
        cacheBytes -= ThumbnailProvider::imageBytes(evictIt.value());
        cache.erase(evictIt);
      }
      order.pop_front();
    }
    order.push_back(key);
    cache.insert(key, image);
    cacheBytes += bytes;
    cacheBytes = std::max<qint64>(cacheBytes, 0);
  }

  return image;
}

QImage ThumbnailProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize)
{
  return loadThumbnail(m_state, id, size, requestedSize, nullptr, true);
}

QImage ThumbnailProvider::loadThumbnail(
  const std::shared_ptr<ThumbnailProviderState>& state,
  const QString& id,
  QSize* size,
  const QSize& requestedSize,
  const std::atomic_bool* cancelToken,
  const bool returnPlaceholderOnFailure)
{
  if (state == nullptr)
  {
    return {};
  }
  const QSize targetSize = parseTargetSize(id, requestedSize);
  const QString path = parsePath(id);
  const QString revision = parseRevision(id);
  const quint64 attempt = parseAttempt(id);
  const bool isVideo = isLikelyVideoPath(path);
  const bool isImage = isLikelyImagePath(path);
  const std::atomic_bool* effectiveCancelToken = cancelToken;
  auto cancellationRequested = [&]() {
    return effectiveCancelToken != nullptr && effectiveCancelToken->load();
  };

  if (cancellationRequested())
  {
    return {};
  }

  if (path.isEmpty())
  {
    QImage fallback = makeMediaPlaceholder(QString(), targetSize, false);
    if (size != nullptr)
    {
      *size = fallback.size();
    }
    return fallback;
  }

  if (cancellationRequested())
  {
    return {};
  }

  const QString key = cacheKeyFor(path, targetSize, revision, parseGeneration(id));
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  {
    QMutexLocker locker(&state->cacheMutex);
    const auto it = state->cache.constFind(key);
    if (it != state->cache.constEnd())
    {
      const QImage cachedImage = it.value();
      touchCacheEntryLocked(state, key);
      if (size != nullptr)
      {
        *size = cachedImage.size();
      }
      return cachedImage;
    }

    const auto failureIt = state->recentFailureUntilMs.constFind(key);
    if (
      attempt == 0 && failureIt != state->recentFailureUntilMs.constEnd()
      && failureIt.value() > nowMs)
    {
      if (!returnPlaceholderOnFailure)
      {
        return {};
      }
      QImage fallback = cachedMediaPlaceholder(path, targetSize, isVideo);
      if (size != nullptr)
      {
        *size = fallback.size();
      }
      return fallback;
    }
    if (failureIt != state->recentFailureUntilMs.constEnd())
    {
      state->recentFailureUntilMs.erase(failureIt);
    }
  }

  auto rememberFallbackCooldown = [&](qint64 cooldownMs) {
    QMutexLocker locker(&state->cacheMutex);
    state->recentFailureUntilMs.insert(key, nowMs + cooldownMs);
    if (state->recentFailureUntilMs.size() > 1024)
    {
      for (auto it = state->recentFailureUntilMs.begin(); it != state->recentFailureUntilMs.end();)
      {
        if (it.value() <= nowMs || state->recentFailureUntilMs.size() > 768)
        {
          it = state->recentFailureUntilMs.erase(it);
        }
        else
        {
          ++it;
        }
      }
    }
  };

  QImage image;
  bool isFallback = false;
  bool decodeAdmissionBusy = false;
  if (cancellationRequested())
  {
    return {};
  }
  if (isImage)
  {
    SemaphoreReleaseGuard decodeSlot(thumbnailDecodeSemaphore());
    if (decodeSlot.acquired())
    {
      if (cancellationRequested())
      {
        return {};
      }
      image = loadImageThumbnail(state, path, targetSize, effectiveCancelToken);
      if (cancellationRequested())
      {
        return {};
      }
    }
    else
    {
      image = cachedMediaPlaceholder(path, targetSize, isVideo);
      isFallback = true;
      decodeAdmissionBusy = true;
    }
  }
  else if (isVideo)
  {
    // Videos decode one at a time, so a request waits for its turn until its tile is gone. Every
    // helper has a four-second deadline, so the queue moves. The pool has two threads: lend this
    // one out while it waits, or a second video stalls every image decode.
    thumbnailThreadPool().releaseThread();
    SemaphoreReleaseGuard decodeSlot(videoThumbnailDecodeSemaphore(), 4500, effectiveCancelToken);
    thumbnailThreadPool().reserveThread();
    if (decodeSlot.acquired())
    {
      if (cancellationRequested())
      {
        return {};
      }
      image = loadVideoThumbnail(state, path, targetSize, effectiveCancelToken);
      if (cancellationRequested())
      {
        return {};
      }
    }
    else
    {
      image = cachedMediaPlaceholder(path, targetSize, isVideo);
      isFallback = true;
      decodeAdmissionBusy = true;
    }
  }
  if (image.isNull())
  {
    image = cachedMediaPlaceholder(path, targetSize, isVideo);
    isFallback = true;
  }

  if (cancellationRequested())
  {
    return {};
  }

  if (!isFallback)
  {
    QMutexLocker locker(&state->cacheMutex);
    state->recentFailureUntilMs.remove(key);
    insertIntoCache(state, key, image);
  }
  else if (decodeAdmissionBusy)
  {
    rememberFallbackCooldown(750);
  }
  else
  {
    constexpr qint64 kFailureCooldownMs = 5000;
    rememberFallbackCooldown(kFailureCooldownMs);
  }

  if (size != nullptr)
  {
    *size = image.size();
  }
  if (isFallback && !returnPlaceholderOnFailure)
  {
    return {};
  }
  return image;
}
