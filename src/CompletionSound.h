#pragma once

#include <QtCore/QByteArray>

namespace dedup {

// Short, quiet two-note chime (rising fourth, ~0.6 s) used to signal that a
// move-to-Recycle-Bin run has finished. Synthesized in code so it sounds the
// same on every machine and does not depend on the Windows sound scheme.
// Returns a complete 16-bit mono PCM RIFF/WAVE image.
QByteArray recycleCompletionChimeWave();

// Plays the chime asynchronously without blocking the caller. Does nothing
// when FS_DEDUP_MUTE_SOUNDS is set (automated test runs) or off Windows.
void playRecycleCompletionChime();

} // namespace dedup
