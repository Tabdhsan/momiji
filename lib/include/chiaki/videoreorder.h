// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_VIDEOREORDER_H
#define CHIAKI_VIDEOREORDER_H

#include "common.h"
#include "takion.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Puts Takion video packets back into packet order before the video receiver sees them.
 *
 * Without it, a packet that arrives after one of the next frame is thrown away as an
 * "old frame packet" and its frame is flushed incomplete (often a FEC failure). Here such
 * a packet is waited for, briefly.
 *
 * Packets are released in order of their 16-bit packet index (which wraps).
 * A gap inside the frame of the next held packet is skipped at once, since the
 * frame processor takes a frame's units out of order and repairs holes with FEC.
 * When the gap may hold packets of an earlier frame the queue waits up to
 * CHIAKI_VIDEO_REORDER_HEAD_TIMEOUT_US, then skips it. A packet that arrives behind
 * the window but within capacity of its head, and was not released before, is released
 * at once, out of order. Repeats, packets more than capacity behind the head, and held
 * packets pushed out by a window wider than capacity are dropped and counted.
 *
 * Ported from VideoReorderQueue in chiaki-ng-core (libchiaking). Not thread-safe:
 * only the Takion thread uses it.
 */

#define CHIAKI_VIDEO_REORDER_CAPACITY 256
#define CHIAKI_VIDEO_REORDER_HEAD_TIMEOUT_US 4000

typedef struct chiaki_video_reorder_entry_t
{
	uint8_t *buf; // owned, NULL if the slot is empty
	ChiakiTakionAVPacket packet; // packet.data points into buf
} ChiakiVideoReorderEntry;

/**
 * Called for each released packet, in order. The packet's buffer is freed after the callback returns.
 */
typedef void (*ChiakiVideoReorderReleaseCb)(ChiakiTakionAVPacket *packet, void *user);

typedef struct chiaki_video_reorder_t
{
	ChiakiVideoReorderEntry slots[CHIAKI_VIDEO_REORDER_CAPACITY];
	bool released[CHIAKI_VIDEO_REORDER_CAPACITY];
	bool initialized;
	uint16_t begin;
	size_t count;
	bool head_waiting;
	uint64_t head_wait_start_us;
	uint16_t head_wait_sequence;

	ChiakiVideoReorderReleaseCb cb;
	void *cb_user;

	// Running totals
	uint64_t pushed; // packets pushed
	uint64_t reordered; // packets that came out of order and were put back in order
	uint64_t waits; // times the head gap was waited for
	uint64_t recovered; // head gaps that filled while being waited for (each one was an "old frame packet" before)
	uint64_t skipped; // packet indexes skipped over gaps
	uint64_t dropped; // repeats, too old, pushed out
	uint64_t late_released; // released out of order after the window moved past them
} ChiakiVideoReorder;

CHIAKI_EXPORT void chiaki_video_reorder_init(ChiakiVideoReorder *reorder, ChiakiVideoReorderReleaseCb cb, void *cb_user);
CHIAKI_EXPORT void chiaki_video_reorder_fini(ChiakiVideoReorder *reorder);

/**
 * Adds a packet and releases what is now in order.
 * @param buf ownership is taken. packet->data must point into it.
 */
CHIAKI_EXPORT void chiaki_video_reorder_push(ChiakiVideoReorder *reorder, uint8_t *buf, ChiakiTakionAVPacket *packet, uint64_t now_us);

/**
 * Releases what is in order, skipping a gap that has waited too long.
 */
CHIAKI_EXPORT void chiaki_video_reorder_flush(ChiakiVideoReorder *reorder, uint64_t now_us);

/**
 * @return monotonic microseconds when the head gap should be skipped, or 0 if nothing is waited for.
 */
CHIAKI_EXPORT uint64_t chiaki_video_reorder_deadline_us(ChiakiVideoReorder *reorder);

#ifdef __cplusplus
}
#endif

#endif // CHIAKI_VIDEOREORDER_H
