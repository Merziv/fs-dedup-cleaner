#include "SourceVolumeHealthHelperProtocol.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QScopeGuard>

#include <cstdio>

namespace {

QByteArray readRequest()
{
  QByteArray bytes;
  bytes.reserve(4096);
  char buffer[4096];
  while (true)
  {
    const std::size_t read = std::fread(buffer, 1, sizeof(buffer), stdin);
    if (read > 0)
    {
      if (bytes.size() + static_cast<qsizetype>(read)
          > dedup::kSourceVolumeHealthHelperMaxRequestBytes)
      {
        return {};
      }
      bytes.append(buffer, static_cast<qsizetype>(read));
    }
    if (read < sizeof(buffer))
    {
      if (std::ferror(stdin) != 0)
      {
        return {};
      }
      break;
    }
  }
  return bytes.trimmed();
}

bool writeResponse(const dedup::SourceVolumeHealthHelperResponse& response)
{
  const auto encoded = dedup::encodeSourceVolumeHealthHelperResponse(response);
  if (!encoded)
  {
    return false;
  }
  const QByteArray line = *encoded + QByteArrayLiteral("\n");
  return std::fwrite(line.constData(), 1, static_cast<std::size_t>(line.size()), stdout)
           == static_cast<std::size_t>(line.size())
         && std::fflush(stdout) == 0;
}

}  // namespace

int main(int argc, char* argv[])
{
  QCoreApplication application(argc, argv);
  const auto request = dedup::decodeSourceVolumeHealthHelperRequest(readRequest());
  dedup::SourceVolumeHealthHelperResponse response;
  if (!request)
  {
    response.errorMessage = request.error();
    writeResponse(response);
    return 2;
  }

  // queryCached has a bounded WMI enumeration deadline.  The parent process
  // independently enforces the same wall limit and owns the kill-on-close
  // job, so an uncooperative COM call cannot keep the GUI alive indefinitely.
  response.probe = dedup::SourceVolumeHealthProbe::queryCached(
    request->locators,
    std::chrono::milliseconds(request->timeoutMs),
    std::chrono::milliseconds(0));
  response.errorMessage = response.probe.errorMessage;
  response.success = true;
  response.timedOut = response.errorMessage.contains(QStringLiteral("timed out"), Qt::CaseInsensitive);
  return writeResponse(response) ? 0 : 3;
}
