// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_JNI_FRAME_PACER_H
#define CHIAKI_JNI_FRAME_PACER_H

#include <chiaki/log.h>
#include <chiaki/thread.h>

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct AMediaCodec AMediaCodec;
typedef struct ANativeWindow ANativeWindow;
typedef struct ALooper ALooper;

/**
 * Presents decoded frames on vsync at the stream's cadence, from a small jitter buffer, instead of
 * as soon as each is decoded. A Wi-Fi stall followed by a burst then plays out evenly instead of
 * as a freeze and a jump. Costs up to a few frames of delay, so it's a setting.
 *
 * Ported from FramePacer (Sources/Video/FramePacing.hpp) of the iOS client, for a 60 Hz display:
 * - Off: as before, each frame goes to the screen as soon as it is decoded.
 * - Auto: like Off while frames come steadily. After repeated bursts (a gap of 50 ms or more, or
 *   three frames inside one frame interval, three times within 2 s) it keeps up to 2 frames and shows
 *   one per vsync, no faster than the stream's cadence; back to Off after 4 s without a burst.
 * - Smooth: always keeps up to depth frames and shows one per vsync.
 * A backlog of two or more frames that lasts longer than an allowance (Auto 0.25 s, Smooth 1 s)
 * loses its oldest frame, so smoothing never builds up delay for long.
 *
 * Vsync comes from AChoreographer on a thread of its own; frames are handed to the display with
 * AMediaCodec_releaseOutputBufferAtTime() for the next vsync.
 */

typedef enum {
	FRAME_PACING_OFF = 0,
	FRAME_PACING_AUTO = 1,
	FRAME_PACING_SMOOTH = 2
} FramePacingMode;

#define FRAME_PACER_CAPACITY 6
#define FRAME_PACER_ARRIVALS 4

typedef struct frame_pacer_frame_t
{
	size_t index; // output buffer index
	uint64_t decoded_ns; // CLOCK_MONOTONIC, when it came out of the decoder
} FramePacerFrame;

typedef struct frame_pacer_t
{
	ChiakiLog *log;
	FramePacingMode mode;
	unsigned int smooth_depth;
	uint64_t interval_ns; // the stream's frame interval

	ChiakiMutex mutex;
	AMediaCodec *codec; // guarded by mutex, NULL while stopped
	FramePacerFrame frames[FRAME_PACER_CAPACITY];
	unsigned int count;

	// Vsync thread
	bool thread_running;
	bool stop; // guarded by mutex
	ChiakiThread thread;
	ALooper *looper; // guarded by mutex
	uint64_t last_vsync_ns;
	uint64_t refresh_ns; // estimated vsync period

	// Pacing state, guarded by mutex
	unsigned int level; // Auto: 0 unpaced, 1 paced
	uint64_t arrivals[FRAME_PACER_ARRIVALS]; // newest first
	unsigned int arrival_count;
	uint64_t bursts[3];
	unsigned int burst_next;
	unsigned int burst_count;
	uint64_t last_burst_ns;
	uint64_t last_change_ns;
	uint64_t last_present_ns; // target time of the last presented frame
	uint64_t backlog_since_ns;

	// Statistics since the last log line, guarded by mutex
	uint64_t stats_since_ns;
	uint32_t stats_presented;
	uint32_t stats_paced;
	uint32_t stats_dropped_overflow;
	uint32_t stats_dropped_catch_up;
	uint64_t stats_wait_sum_ns;
	uint64_t stats_wait_max_ns;
	uint64_t stats_depth_sum; // frames waiting, summed over vsyncs while paced
	uint32_t stats_depth_samples;
	uint32_t stats_gap_2; // gaps between presented frames of about 2 refreshes (25 to 41 ms)
	uint32_t stats_gap_3; // and of 3 or more (over 41 ms)
	uint64_t stats_gap_max_ns;
	uint64_t stats_level_ns[2]; // Auto: time at level 0 and 1
} FramePacer;

void frame_pacer_init(FramePacer *pacer, ChiakiLog *log, FramePacingMode mode, unsigned int smooth_depth, unsigned int fps);
void frame_pacer_fini(FramePacer *pacer);

/**
 * Starts the vsync thread for this codec (not with pacing off). Without AChoreographer (before Android 10), pacing stays off.
 * @param window to ask for a display mode that suits the stream's frame rate, may be NULL
 */
void frame_pacer_start(FramePacer *pacer, AMediaCodec *codec, ANativeWindow *window);

/**
 * Stops the vsync thread and gives the waiting frames back to the codec unseen. Call before stopping the codec.
 */
void frame_pacer_stop(FramePacer *pacer);

/**
 * Hands a decoded frame to the pacer, which releases it now or later. Called from the decoder's output thread.
 * With pacing off it is released at once, as before, and only counted for the log line.
 * @return false if the pacer isn't started, then the caller releases the frame
 */
bool frame_pacer_frame(FramePacer *pacer, size_t index);

#endif
