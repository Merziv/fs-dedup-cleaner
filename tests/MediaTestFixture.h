#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>

namespace dedup::test {

inline QString createH264VideoFixture(QTemporaryDir* directory)
{
  if (directory == nullptr || !directory->isValid())
  {
    return {};
  }

  // One solid-color 3840x2160 H.264 frame in a deterministic MP4 container.
  // The compressed inline form keeps the test independent of an installed
  // encoder while still exercising Qt's FFmpeg backend and its real memory
  // requirements. qUncompress expects the big-endian size prefix produced by
  // qCompress.
  const QByteArray compressed = QByteArray::fromBase64(QByteArrayLiteral(
    "AABk0Hja7dTPi+REFAfw6hlW97AwDsxhhQFLnONMT5L+wThsYNdhsQ8qe9AFYTFUJ5VJ6CSVqaru6d6TBw/"
    "ixZtevYqgHgRBETx49uyKB73IiqD+B+2r9DTds7p79eA380lSlXpVlbyqHsYYT+"
    "2szo0qGdtg7k5nICaxX9Zdn7HN7VKpCWOsKCdZwi4dmw+bs8Wc1dG6HPVo/SZ74rFBblgtRlS+Z0fNnJv/HM3N/eR5/"
    "m3eLTqv1k11TybW0H1XFsauelyM2/RtfVEmuaACL5NHv/"
    "1mc77xXVM5yJJCL1smeSLXI+9SXQ1ElRTSxbSiMq9SKuxMymbQ9dfcSxZtu4mW6dpnXBvrgi/KreeMHRZU/"
    "tpYk6zFfOIW7TGpoA+nzx5QYbCM2HmF4vtB22v7ns+LfDgN+t31Ltfnc7r6FHXSeunbzvwX9uwp3X9kf7W2Pt92i+"
    "LSxTa2rgcftdiV7PuNe29Th2dqYeqLV3DnztDqRX43r02XQxvb5J6t4ppdsUufFF9+"
    "vhqH2u4vmsT7q2exWlu7W65xnFi3Zm+Wsrm74/n19aE11aKui/Vv3c8Xm2DvY6tUk3/"
    "RdG7ySIlKLxLluf2TakkLLD4sKYg26+tPXZnP7/x0+7dvfn0w+PKD/R/4gxf++NNlkx/wWGnJ/"
    "X6P607g93gniDvDI48aBm0KOHz1zu2XD7r81t0TikxkTA0nqp4VMrU88LzOQeAFPXqYWVsfHx6en5+"
    "33fZShajaSp8eulnamS0LilG1zVVljnkshiIOPU5bKPR5IoeFikehd0x/"
    "XFSimBnparyUIW1vbsZDKnm8NjMKp2ukk9BvexRCF17mU5lEbizXI9KiOpWh3+"
    "dxplUpIurqc6tlUeSGIo6mR0lsqRCflXRNpEjuq0qGgb/"
    "v+zwVxka1GeU1dboY4KyOVJoa6TrZTFMHE3b6vFBqJDKqRcuHfW6KPJarBx6vdDNHnJfCuvfIKyt1ISiIng+"
    "LsRazKFZlLZo3ouTQ/5W8oiEoUAsXk2pRSjfUucxPM1tTaSRn1BwGvWXR/"
    "WBpcBPLSsZjN1TT3eVES5O5TMdhrFNe0laXLpVUCTu9tsfP3Oyh1+"
    "5TsXbDNHcxDfsvUsFYWYddnteUVVo7SnqXVugs9Bj9kKKOfPed4+332NMPf2Zvvfb/Or76/"
    "VMAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA+O989je8RIkp"));
  const QByteArray bytes = qUncompress(compressed);
  if (bytes.size() != 25808)
  {
    return {};
  }

  const QString path = QDir(directory->path()).filePath(QStringLiteral("source-4k.mp4"));
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush())
  {
    return {};
  }
  file.close();
  return path;
}

}  // namespace dedup::test
