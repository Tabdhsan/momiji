// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/videoreorder.h>
#include <chiaki/seqnum.h>

#include <stdlib.h>
#include <string.h>

#define CAP CHIAKI_VIDEO_REORDER_CAPACITY

static inline ChiakiVideoReorderEntry *slot(ChiakiVideoReorder *r, uint16_t sequence)
{
	return &r->slots[sequence % CAP];
}

static inline bool *released(ChiakiVideoReorder *r, uint16_t sequence)
{
	return &r->released[sequence % CAP];
}

static void entry_free(ChiakiVideoReorderEntry *entry)
{
	free(entry->buf);
	entry->buf = NULL;
}

static void release_entry(ChiakiVideoReorder *r, ChiakiVideoReorderEntry *entry)
{
	if(r->cb)
		r->cb(&entry->packet, r->cb_user);
	entry_free(entry);
}

static void release_now(ChiakiVideoReorder *r, uint8_t *buf, ChiakiTakionAVPacket *packet)
{
	if(r->cb)
		r->cb(packet, r->cb_user);
	free(buf);
}

CHIAKI_EXPORT void chiaki_video_reorder_init(ChiakiVideoReorder *reorder, ChiakiVideoReorderReleaseCb cb, void *cb_user)
{
	memset(reorder, 0, sizeof(*reorder));
	reorder->cb = cb;
	reorder->cb_user = cb_user;
}

CHIAKI_EXPORT void chiaki_video_reorder_fini(ChiakiVideoReorder *reorder)
{
	for(size_t i=0; i<CAP; i++)
		entry_free(&reorder->slots[i]);
}

// Clears the released marks of the indexes about to be skipped, so a late arrival is still let through
static void forget(ChiakiVideoReorder *r, size_t length)
{
	for(size_t i=0; i<length; i++)
		*released(r, (uint16_t)(r->begin + i)) = false;
}

static void insert(ChiakiVideoReorder *r, uint16_t sequence, uint8_t *buf, ChiakiTakionAVPacket *packet)
{
	uint16_t end = (uint16_t)(r->begin + r->count);
	uint16_t offset = (uint16_t)(sequence - r->begin);
	if(offset < r->count)
	{
		ChiakiVideoReorderEntry *e = slot(r, sequence);
		if(e->buf)
		{
			r->dropped++;
			free(buf);
			return;
		}
		// Filled a hole in the window: a packet that came out of order is back in order
		r->reordered++;
		e->buf = buf;
		e->packet = *packet;
		return;
	}

	// Behind the window. Within capacity of the head it was skipped over or pushed out, not
	// released, so it goes on at once and the frame processor takes it if its frame is still open.
	uint16_t behind = (uint16_t)(r->begin - sequence);
	if(behind != 0 && behind <= CAP)
	{
		if(*released(r, sequence))
		{
			r->dropped++;
			free(buf);
			return;
		}
		*released(r, sequence) = true;
		r->late_released++;
		release_now(r, buf, packet);
		return;
	}
	if(chiaki_seq_num_16_gt(r->begin, sequence))
	{
		r->dropped++;
		free(buf);
		return;
	}
	if(sequence != end && !chiaki_seq_num_16_gt(sequence, end))
	{
		if(r->count != 0)
		{
			r->dropped++;
			free(buf);
			return;
		}
		memset(r->released, 0, sizeof(r->released));
		r->begin = sequence;
	}
	size_t distance = (size_t)(uint16_t)(sequence - r->begin) + 1;
	if(distance > CAP)
	{
		size_t required = distance - CAP;
		for(size_t i=0; i<required && r->count != 0; i++)
		{
			ChiakiVideoReorderEntry *e = slot(r, r->begin);
			if(e->buf)
			{
				entry_free(e);
				r->dropped++;
			}
			*released(r, r->begin) = false;
			r->begin++;
			r->count--;
		}
		if(r->count == 0)
		{
			memset(r->released, 0, sizeof(r->released));
			r->begin = sequence;
		}
	}
	size_t new_count = (size_t)(uint16_t)(sequence - r->begin) + 1;
	for(size_t i=r->count; i<new_count; i++)
	{
		ChiakiVideoReorderEntry *e = slot(r, (uint16_t)(r->begin + i));
		if(e->buf)
			entry_free(e);
	}
	r->count = new_count;
	ChiakiVideoReorderEntry *e = slot(r, sequence);
	e->buf = buf;
	e->packet = *packet;
}

CHIAKI_EXPORT void chiaki_video_reorder_push(ChiakiVideoReorder *reorder, uint8_t *buf, ChiakiTakionAVPacket *packet, uint64_t now_us)
{
	ChiakiVideoReorder *r = reorder;
	uint16_t sequence = packet->packet_index;
	r->pushed++;
	if(!r->initialized)
	{
		// Start the window at the first packet of this packet's frame
		r->begin = (uint16_t)(sequence - packet->unit_index);
		r->count = 0;
		r->head_waiting = false;
		r->head_wait_sequence = r->begin;
		r->initialized = true;
	}
	insert(r, sequence, buf, packet);
	chiaki_video_reorder_flush(r, now_us);
}

CHIAKI_EXPORT void chiaki_video_reorder_flush(ChiakiVideoReorder *reorder, uint64_t now_us)
{
	ChiakiVideoReorder *r = reorder;
	bool progressed = true;
	while(progressed)
	{
		progressed = false;
		while(r->count != 0 && slot(r, r->begin)->buf)
		{
			ChiakiVideoReorderEntry *e = slot(r, r->begin);
			*released(r, r->begin) = true;
			r->begin++;
			r->count--;
			// the callback may not touch the queue, so releasing after moving the window is fine
			release_entry(r, e);
			progressed = true;
		}
		if(progressed && r->head_waiting)
		{
			r->head_waiting = false;
			r->recovered++;
		}
		if(r->count == 0)
			break;

		// A gap inside the frame of the next held packet is skipped at once: the frame
		// processor fills a frame's units by index and repairs holes with FEC, so waiting
		// only delays that frame. Only a gap that may hold the tail of an earlier frame is waited for.
		size_t gap = 0;
		while(gap < r->count && !slot(r, (uint16_t)(r->begin + gap))->buf)
			gap++;
		if(gap < r->count && slot(r, (uint16_t)(r->begin + gap))->packet.unit_index >= gap)
		{
			forget(r, gap);
			r->begin = (uint16_t)(r->begin + gap);
			r->count -= gap;
			r->skipped += gap;
			r->head_waiting = false;
			progressed = true;
			continue;
		}
		if(r->head_waiting && r->begin != r->head_wait_sequence)
		{
			if(chiaki_seq_num_16_gt(r->begin, r->head_wait_sequence))
				r->head_wait_sequence = r->begin;
			else
			{
				r->head_wait_start_us = now_us;
				r->head_wait_sequence = r->begin;
				break;
			}
		}
		if(!r->head_waiting)
		{
			r->head_waiting = true;
			r->head_wait_start_us = now_us;
			r->head_wait_sequence = r->begin;
			r->waits++;
			break;
		}
		if(now_us < r->head_wait_start_us || now_us - r->head_wait_start_us <= CHIAKI_VIDEO_REORDER_HEAD_TIMEOUT_US)
			break;
		size_t skip = 0;
		while(skip < r->count && !slot(r, (uint16_t)(r->begin + skip))->buf)
			skip++;
		if(skip >= r->count)
			break;
		forget(r, skip);
		r->begin = (uint16_t)(r->begin + skip);
		r->count -= skip;
		r->skipped += skip;
		r->head_waiting = false;
		progressed = true;
	}
}

CHIAKI_EXPORT uint64_t chiaki_video_reorder_deadline_us(ChiakiVideoReorder *reorder)
{
	if(reorder->count == 0 || !reorder->head_waiting)
		return 0;
	return reorder->head_wait_start_us + CHIAKI_VIDEO_REORDER_HEAD_TIMEOUT_US + 1;
}
