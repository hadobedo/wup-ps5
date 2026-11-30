// SPDX-License-Identifier: GPL-3.0-or-later
// The picture and the sound, console -> GamePad, in two threads of their own:
//   video: the console's H.264 (Avcap2) -> FFmpeg's decoder -> swscale to 854x480 I420 -> libwupstream, which encodes
//          it again with x264 the way the GamePad's hardware decoder takes it (no slice headers, no planar prediction)
//          and sends it in step with the pad's screen refresh. The console's frames are never held up: the newest
//          picture replaces one that is still waiting.
//   audio: the console's game audio (float stereo, 48 kHz) -> 16-bit -> libwupstream.
// Without a capture (it failed to open, or it is gone) the GamePad gets a still "no picture" frame, so its decoder
// keeps running and the controller keeps working.
#ifndef WUP_PS5_STREAM_H
#define WUP_PS5_STREAM_H
#include "config.h"
#include "platform.h"
#include "wupstream.h"

typedef struct stream stream;
typedef struct {
    unsigned long frames_in, frames_decoded, decode_errors, keyframes_asked, audio_packets;
    double decode_ms;       // the average decode + scale time of the last frames
    double dec_avg, dec_max, scale_avg, scale_max;   // the console's decode, the scaler: ms, average and worst (the last 120)
    unsigned long frames_skipped, overflows, queue_max, au_max;   // the capture's frames not decoded (behind, or to a keyframe),
                                                     // times the decoder fell QMAX behind, the queue's peak, its biggest frame (bytes)
} stream_stats;

// c may be NULL (no capture): the GamePad then gets the "no picture" frame. 0, or < 0.
int stream_start(stream **out, cap *c, wupstream *w, const wup_config *cfg);
// 1 when the capture was lost (the caller may close it and start again with a new one).
int stream_capture_lost(const stream *s);
void stream_get_stats(const stream *s, stream_stats *out);
void stream_stop(stream *s);

#endif
