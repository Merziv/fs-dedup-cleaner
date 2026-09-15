#include "CompletionSound.h"

#include <QtCore/QtEndian>
#include <QtCore/QtGlobal>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace dedup {
namespace {

constexpr int kSampleRate = 44100;
constexpr double kDurationSeconds = 0.62;
constexpr double kPeakLevel = 0.30;
constexpr double kAttackSeconds = 0.006;
constexpr double kFadeOutSeconds = 0.04;
constexpr double kPi = 3.14159265358979323846;

struct ChimeNote
{
  double frequency;
  double startSeconds;
  double decaySeconds;
};

// E5 then A5: a soft rising fourth reads as "done" without sounding like an
// alert or an error.
constexpr std::array<ChimeNote, 2> kNotes{{
  {659.255, 0.0, 0.14},
  {880.000, 0.12, 0.20},
}};

void appendLittleEndian32(QByteArray& out, const quint32 value)
{
  char bytes[4];
  qToLittleEndian(value, bytes);
  out.append(bytes, 4);
}

void appendLittleEndian16(QByteArray& out, const quint16 value)
{
  char bytes[2];
  qToLittleEndian(value, bytes);
  out.append(bytes, 2);
}

} // namespace

QByteArray recycleCompletionChimeWave()
{
  const int sampleCount = static_cast<int>(kSampleRate * kDurationSeconds);
  std::vector<double> samples(static_cast<std::size_t>(sampleCount), 0.0);

  for (const ChimeNote& note : kNotes)
  {
    const int firstSample = static_cast<int>(note.startSeconds * kSampleRate);
    for (int index = firstSample; index < sampleCount; ++index)
    {
      const double t = static_cast<double>(index - firstSample) / kSampleRate;
      const double attackPhase = std::min(t / kAttackSeconds, 1.0);
      const double attack = std::pow(std::sin(0.5 * kPi * attackPhase), 2.0);
      const double envelope = attack * std::exp(-t / note.decaySeconds);
      // A quickly fading second partial gives a mallet-like onset while the
      // tail stays a pure, unobtrusive tone.
      const double overtone =
        0.18 * std::exp(-t / (note.decaySeconds * 0.35))
        * std::sin(2.0 * kPi * 2.0 * note.frequency * t);
      samples[static_cast<std::size_t>(index)] +=
        envelope * (std::sin(2.0 * kPi * note.frequency * t) + overtone);
    }
  }

  const int fadeSamples = static_cast<int>(kFadeOutSeconds * kSampleRate);
  for (int offset = 0; offset < fadeSamples; ++offset)
  {
    const double phase = static_cast<double>(offset) / fadeSamples;
    samples[static_cast<std::size_t>(sampleCount - 1 - offset)] *=
      std::pow(std::sin(0.5 * kPi * phase), 2.0);
  }

  double peak = 0.0;
  for (const double sample : samples)
  {
    peak = std::max(peak, std::abs(sample));
  }
  const double scale = peak > 0.0 ? kPeakLevel / peak : 0.0;

  constexpr quint16 channels = 1;
  constexpr quint16 bitsPerSample = 16;
  constexpr quint16 blockAlign = channels * bitsPerSample / 8;
  const quint32 dataBytes = static_cast<quint32>(sampleCount) * blockAlign;

  QByteArray wave;
  wave.reserve(static_cast<qsizetype>(44 + dataBytes));
  wave.append("RIFF", 4);
  appendLittleEndian32(wave, 36 + dataBytes);
  wave.append("WAVE", 4);
  wave.append("fmt ", 4);
  appendLittleEndian32(wave, 16);
  appendLittleEndian16(wave, 1);
  appendLittleEndian16(wave, channels);
  appendLittleEndian32(wave, kSampleRate);
  appendLittleEndian32(wave, kSampleRate * blockAlign);
  appendLittleEndian16(wave, blockAlign);
  appendLittleEndian16(wave, bitsPerSample);
  wave.append("data", 4);
  appendLittleEndian32(wave, dataBytes);
  for (const double sample : samples)
  {
    const double clamped = std::clamp(sample * scale, -1.0, 1.0);
    appendLittleEndian16(
      wave, static_cast<quint16>(static_cast<qint16>(std::lround(clamped * 32767.0))));
  }
  return wave;
}

void playRecycleCompletionChime()
{
  if (qEnvironmentVariableIsSet("FS_DEDUP_MUTE_SOUNDS"))
  {
    return;
  }
#ifdef Q_OS_WIN
  // SND_ASYNC + SND_MEMORY requires the image to outlive playback.
  static const QByteArray wave = recycleCompletionChimeWave();
  ::PlaySoundW(
    reinterpret_cast<LPCWSTR>(wave.constData()),
    nullptr,
    SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
#endif
}

} // namespace dedup
