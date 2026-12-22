#pragma once

#include <QtCore/QByteArray>

namespace dedup {

// Two-note chime (rising fourth, ~0.6 s) for a finished move to the Recycle Bin. Synthesized, so it
// does not depend on the Windows sound scheme. Returns a complete 16-bit mono PCM RIFF/WAVE image.
QByteArray recycleCompletionChimeWave();

// Plays the chime without blocking the caller. Does nothing when FS_DEDUP_MUTE_SOUNDS is set
// (automated tests) or off Windows.
void playRecycleCompletionChime();

} // namespace dedup
