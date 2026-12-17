#pragma once

#include "include/xmp3.h"

// Scan one bounded batch without changing the playback cursor. The total is
// XMP3_FRAMES_UNKNOWN until the scan reaches the end of the stream.
XMp3Result scan_mp3_duration(XMp3Handle decoder, XAudioU64 *total_frames);
