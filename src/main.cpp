#include "AppController.h"
#include "AppDataPaths.h"
#include "ApplicationIcon.h"
#include "Diagnostics.h"
#include "QtPluginPolicy.h"
#include "SingleInstanceGate.h"
#include "ThumbnailProvider.h"
#include "TrayController.h"
#include "WindowChromeController.h"

#include <QApplication>
#include <QByteArray>
#include <QByteArrayView>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QUrl>
#include <QWindow>
#include <QtCore/qscopeguard.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

struct StartupOptions
{
  bool isolatedTestMode = false;
  QString isolatedProfile;
  QString errorMessage;
};

StartupOptions parseStartupOptions(const int argc, char* argv[])
{
  constexpr auto isolatedMode = "--isolated-test-mode";
  constexpr auto isolatedProfilePrefix = "--isolated-test-profile=";
  StartupOptions options;
  for (int index = 1; index < argc; ++index)
  {
    const QByteArray argument(argv[index]);
    if (argument == isolatedMode)
    {
      options.isolatedTestMode = true;
      if (options.isolatedProfile.isEmpty())
      {
        options.isolatedProfile = QStringLiteral("default");
      }
      continue;
    }
    if (!argument.startsWith(isolatedProfilePrefix))
    {
      continue;
    }

    const QByteArray profile = argument.mid(QByteArrayView(isolatedProfilePrefix).size());
    const bool valid =
      !profile.isEmpty() && profile.size() <= 48
      && std::all_of(profile.cbegin(), profile.cend(), [](const char character) {
           return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')
                  || (character >= '0' && character <= '9') || character == '-' || character == '_';
         });
    if (!valid)
    {
      options.errorMessage = QStringLiteral(
        "Isolated test profile must contain 1-48 ASCII letters, digits, '-' or '_'.");
      return options;
    }
    options.isolatedTestMode = true;
    options.isolatedProfile = QString::fromLatin1(profile);
  }
  return options;
}

#ifdef Q_OS_WIN
bool hardenDynamicLibrarySearch()
{
  const BOOL removedCurrentDirectory = SetDllDirectoryW(L"");
  const BOOL restrictedSearch = SetDefaultDllDirectories(
    LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
    | LOAD_LIBRARY_SEARCH_USER_DIRS);
  return removedCurrentDirectory != FALSE && restrictedSearch != FALSE;
}

bool setApplicationProcessPriorityNormal()
{
  // Keep the GUI process at normal priority. The scheduler lowers only its own worker threads, and
  // helpers have their own entry points, so neither the rest of the app nor the helpers inherit a
  // lower class.
  const HANDLE process = ::GetCurrentProcess();
  if (::GetPriorityClass(process) == 0U)
  {
    return false;
  }
  return ::SetPriorityClass(process, NORMAL_PRIORITY_CLASS) != FALSE;
}

bool isPathWithin(const QString& candidatePath, const QString& rootPath)
{
  const QString candidate = QDir::fromNativeSeparators(QDir::cleanPath(candidatePath));
  const QString root = QDir::fromNativeSeparators(QDir::cleanPath(rootPath));
  return candidate.compare(root, Qt::CaseInsensitive) == 0
         || candidate.startsWith(root + u'/', Qt::CaseInsensitive);
}

QString validatedQtPluginRoot(const QString& candidatePath, const QString& deploymentRootPath)
{
  const QString canonicalRoot = QDir(candidatePath).canonicalPath();
  const QString canonicalDeploymentRoot = QDir(deploymentRootPath).canonicalPath();
  if (
    canonicalRoot.isEmpty() || canonicalDeploymentRoot.isEmpty()
    || !isPathWithin(canonicalRoot, canonicalDeploymentRoot))
  {
    return {};
  }

  constexpr auto requiredPlugins = dedup::startup::requiredQtPluginRelativePaths();
  const QDir pluginRoot(canonicalRoot);
  for (const auto* relativePath : requiredPlugins)
  {
    const QFileInfo plugin(pluginRoot.filePath(QString::fromLatin1(relativePath)));
    const QString canonicalPluginPath = plugin.canonicalFilePath();
    if (
      !plugin.isFile() || canonicalPluginPath.isEmpty()
      || !isPathWithin(canonicalPluginPath, canonicalRoot))
    {
      return {};
    }
  }
  return canonicalRoot;
}

QString trustedQtPluginRoot()
{
  const QString applicationDirectory = QCoreApplication::applicationDirPath();
  const QString packageDirectory =
    QDir(applicationDirectory).absoluteFilePath(QStringLiteral(".."));
  const std::array candidates{
    std::pair{applicationDirectory, applicationDirectory},
    std::pair{
      QDir(applicationDirectory).absoluteFilePath(QStringLiteral("../plugins")), packageDirectory},
  };
  for (const auto& [candidate, deploymentRoot] : candidates)
  {
    const QString validatedRoot = validatedQtPluginRoot(candidate, deploymentRoot);
    if (!validatedRoot.isEmpty())
    {
      return validatedRoot;
    }
  }
  return {};
}

#endif

}  // namespace

int main(int argc, char* argv[])
{
#ifdef Q_OS_WIN
  const bool librarySearchHardened = hardenDynamicLibrarySearch();
#endif
  QQuickStyle::setStyle(QStringLiteral("FluentWinUI3"));

  const StartupOptions startupOptions = parseStartupOptions(argc, argv);
  if (!startupOptions.errorMessage.isEmpty())
  {
    const QByteArray error = startupOptions.errorMessage.toLocal8Bit();
    std::fwrite(error.constData(), 1, static_cast<std::size_t>(error.size()), stderr);
    std::fputc('\n', stderr);
    return 2;
  }
  if (startupOptions.isolatedTestMode)
  {
    QStandardPaths::setTestModeEnabled(true);
  }

  QCoreApplication::setOrganizationName(QStringLiteral("DedupTools"));
  QCoreApplication::setApplicationName(
    startupOptions.isolatedTestMode
      ? QStringLiteral("FS Dedup Cleaner Test %1").arg(startupOptions.isolatedProfile)
      : QStringLiteral("FS Dedup Cleaner"));
  QCoreApplication::setApplicationVersion(QStringLiteral(FS_DEDUP_APPLICATION_VERSION));

  QApplication app(argc, argv);
  AppController::applySavedThemeModeFromSettings();

  SingleInstanceGate singleInstanceGate;
  QString singleInstanceError;
  const SingleInstanceGate::Role instanceRole =
    singleInstanceGate.initialize(QCoreApplication::applicationName(), &singleInstanceError);
  if (instanceRole == SingleInstanceGate::Role::SecondaryActivated)
  {
    return 0;
  }
  if (instanceRole == SingleInstanceGate::Role::Error)
  {
    const QByteArray error = singleInstanceError.toLocal8Bit();
    std::fputs("Failed to establish the per-user application instance: ", stderr);
    std::fwrite(error.constData(), 1, static_cast<std::size_t>(error.size()), stderr);
    std::fputc('\n', stderr);
    return 3;
  }
#ifdef Q_OS_WIN
  if (!singleInstanceGate.claimDataDirectory(
        dedup::appDataLocation(QStandardPaths::AppLocalDataLocation)))
  {
    MessageBoxW(
      nullptr,
      L"FS Dedup Cleaner is already running with different permissions, for example as "
      L"administrator. Close it first, then start the app again.",
      L"FS Dedup Cleaner",
      MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    return 0;
  }
#endif

  QString diagnosticsError;
  if (!dedup::diagnostics::initialize({}, &diagnosticsError))
  {
    const QByteArray fallback = diagnosticsError.toLocal8Bit();
    std::fputs("Failed to initialize local diagnostics: ", stderr);
    std::fwrite(fallback.constData(), 1, static_cast<std::size_t>(fallback.size()), stderr);
    std::fputc('\n', stderr);
  }
#ifdef Q_OS_WIN
  if (!setApplicationProcessPriorityNormal())
  {
    qCWarning(dedup::diagnostics::startup)
      << "Failed to set the application process to normal priority";
  }
#endif
  const auto diagnosticsShutdown = qScopeGuard([]() { dedup::diagnostics::shutdown(); });
  dedup::diagnostics::setCurrentOperationId(
    dedup::diagnostics::createOperationId(QStringLiteral("startup")));
  qCInfo(dedup::diagnostics::startup) << "Application startup began";
  if (startupOptions.isolatedTestMode)
  {
    qCWarning(dedup::diagnostics::startup)
      << "Isolated test mode enabled for profile" << startupOptions.isolatedProfile;
  }

#ifdef Q_OS_WIN
  const QString qtPluginRoot = trustedQtPluginRoot();
  if (qtPluginRoot.isEmpty())
  {
    qCCritical(dedup::diagnostics::startup)
      << "Required Qt platform and SQLite plugins are not deployed in a trusted application root";
    return -1;
  }
  QCoreApplication::setLibraryPaths({qtPluginRoot});
  if (!librarySearchHardened)
  {
    qCCritical(dedup::diagnostics::startup) << "Failed to fully harden the Windows DLL search path";
  }
#endif

  app.setWindowIcon(dedup::applicationIcon());

  AppController controller;
  TrayController trayController;
  WindowChromeController windowChrome;

  // Preview helpers yield to scan reads while a scan runs. The shared flag
  // outlives both the controller and the engine-owned provider.
  const auto previewBackgroundPriority = std::make_shared<std::atomic_bool>(false);
  QObject::connect(
    &controller,
    &AppController::scanningChanged,
    &controller,
    [previewBackgroundPriority, &controller]() {
      previewBackgroundPriority->store(controller.scanning(), std::memory_order_release);
    });

  QQmlApplicationEngine engine;
  auto thumbnailProvider = std::make_unique<ThumbnailProvider>(previewBackgroundPriority);
  engine.addImageProvider(QStringLiteral("thumbs"), thumbnailProvider.release());
  engine.rootContext()->setContextProperty(QStringLiteral("appController"), &controller);
  engine.rootContext()->setContextProperty(QStringLiteral("trayController"), &trayController);
  engine.rootContext()->setContextProperty(QStringLiteral("windowChrome"), &windowChrome);
  // The lambda below is the only log sink for QML warnings: Qt's own copy would
  // write each one a second time under the "default" category.
  engine.setOutputWarningsToStandardError(false);
  QObject::connect(&engine, &QQmlApplicationEngine::warnings, [](const QList<QQmlError>& warnings) {
    for (const QQmlError& warning : warnings)
    {
      // A failed preview is expected and the tile already shows it with a retry,
      // so it must not bury real warnings.
      if (warning.description().endsWith(ThumbnailProvider::previewUnavailableError()))
      {
        qCInfo(dedup::diagnostics::thumbnail).noquote() << "QML warning:" << warning.toString();
      }
      else
      {
        qCWarning(dedup::diagnostics::startup).noquote() << "QML warning:" << warning.toString();
      }
    }
  });
  QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, [](const QUrl& url) {
    qCCritical(dedup::diagnostics::startup).noquote()
      << "QML object creation failed:" << url.toString();
  });

  engine.loadFromModule(QStringLiteral("DedupApp"), QStringLiteral("Main"));
  if (engine.rootObjects().isEmpty())
  {
    qCWarning(dedup::diagnostics::startup)
      << "QML module load produced no root object; trying qrc fallback";
    engine.load(QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/Main.qml")));
  }

  if (engine.rootObjects().isEmpty())
  {
    qCCritical(dedup::diagnostics::startup)
      << "QML startup failed: no root object after module and qrc loads";
    return -1;
  }

  auto* rootWindow = qobject_cast<QWindow*>(engine.rootObjects().constFirst());
  if (rootWindow == nullptr)
  {
    qCCritical(dedup::diagnostics::startup) << "QML startup failed: root object is not a window";
    return -1;
  }
  if (auto* rootQuickWindow = qobject_cast<QQuickWindow*>(rootWindow); rootQuickWindow != nullptr)
  {
    windowChrome.attach(rootQuickWindow);
  }
  trayController.setWindow(rootWindow);
  singleInstanceGate.setActivationHandler([&trayController]() { trayController.restoreWindow(); });
  QObject::connect(
    &trayController,
    &TrayController::exitRequested,
    &controller,
    &AppController::requestApplicationExit);
  QObject::connect(
    &controller,
    &AppController::controlledShutdownReady,
    &app,
    [&trayController]() {
      trayController.prepareForClose();
      QCoreApplication::quit();
    });

  QMetaObject::invokeMethod(&controller, "startApplicationServices", Qt::QueuedConnection);
  qCInfo(dedup::diagnostics::startup) << "Application startup completed";
  dedup::diagnostics::clearCurrentOperationId();

  const int exitCode = app.exec();
  dedup::diagnostics::OperationScope shutdownOperation(
    dedup::diagnostics::createOperationId(QStringLiteral("shutdown")));
  qCInfo(dedup::diagnostics::startup) << "Application event loop stopped" << exitCode;
  return exitCode;
}
