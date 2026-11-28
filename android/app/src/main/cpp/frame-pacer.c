// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include "frame-pacer.h"

#include <android/looper.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MS_NS 1000000ULL

// A gap this long between two decoded frames is a burst
#define BURST_GAP_NS (50 * MS_NS)
// Auto goes to level 1 after this many bursts within GROW_WINDOW_NS, at most once per GROW_SPACING_NS
#define GROW_BURSTS 3
#define GROW_WINDOW_NS (2000 * MS_NS)
#define GROW_SPACING_NS (250 * MS_NS)
// and back to level 0 after this long without a burst
#define CALM_NS (4000 * MS_NS)
// How long two or more frames may keep waiting before the oldest is dropped
#define AUTO_BACKLOG_NS (250 * MS_NS)
#define SMOOTH_BACKLOG_NS (1000 * MS_NS)
#define LOG_INTERVAL_NS (10000 * MS_NS)

typedef void (*FrameCallback64)(int64_t frame_time_nanos, void *data);
typedef void *(*ChoreographerGetInstance)(void);
typedef void (*ChoreographerPostFrameCallback64)(void *choreographer, FrameCallback64 callback, void *data);
typedef int32_t (*NativeWindowSetFrameRate)(ANativeWindow *window, float frame_rate, int8_t compatibility);
typedef int32_t (*NativeWindowSetFrameRateWithChangeStrategy)(ANativeWindow *window, float frame_rate, int8_t compatibility, int8_t change_frame_rate_strategy);

static ChoreographerGetInstance choreographer_get_instance;
static ChoreographerPostFrameCallback64 choreographer_post_frame_callback64;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static const char *mode_name(FramePacingMode mode)
{
	switch(mode)
	{
		case FRAME_PACING_AUTO: return "auto";
		case FRAME_PACING_SMOOTH: return "smooth";
		default: return "off";
	}
}

void frame_pacer_init(FramePacer *pacer, ChiakiLog *log, FramePacingMode mode, unsigned int smooth_depth, unsigned int fps)
{
	memset(pacer, 0, sizeof(*pacer));
	pacer->log = log;
	pacer->mode = mode;
	if(smooth_depth < 2)
		smooth_depth = 2;
	if(smooth_depth > FRAME_PACER_CAPACITY - 1)
		smooth_depth = FRAME_PACER_CAPACITY - 1;
	pacer->smooth_depth = smooth_depth;
	pacer->interval_ns = 1000000000ULL / (fps ? fps : 60);
	pacer->refresh_ns = pacer->interval_ns;
	chiaki_mutex_init(&pacer->mutex, false);
}

void frame_pacer_fini(FramePacer *pacer)
{
	frame_pacer_stop(pacer);
	chiaki_mutex_fini(&pacer->mutex);
}

// pacer->mutex must be locked for everything below

static bool paced(FramePacer *pacer)
{
	return pacer->mode == FRAME_PACING_SMOOTH || (pacer->mode == FRAME_PACING_AUTO && pacer->level > 0);
}

static unsigned int depth(FramePacer *pacer)
{
	return pacer->mode == FRAME_PACING_SMOOTH ? pacer->smooth_depth : pacer->level + 1;
}

static void burst(FramePacer *pacer, uint64_t now)
{
	pacer->bursts[pacer->burst_next] = now;
	pacer->burst_next = (pacer->burst_next + 1) % GROW_BURSTS;
	if(pacer->burst_count < GROW_BURSTS)
		pacer->burst_count++;
	// burst_next now points at the oldest of the last GROW_BURSTS bursts
	bool repeated = pacer->burst_count == GROW_BURSTS && now - pacer->bursts[pacer->burst_next] <= GROW_WINDOW_NS;
	bool spaced = !pacer->last_change_ns || now - pacer->last_change_ns >= GROW_SPACING_NS;
	if(repeated && spaced && pacer->level < 1)
	{
		pacer->level++;
		pacer->last_change_ns = now;
	}
	pacer->last_burst_ns = now;
}

static void settle(FramePacer *pacer, uint64_t now)
{
	if(pacer->level == 0 || !pacer->last_burst_ns)
		return;
	uint64_t since = pacer->last_burst_ns > pacer->last_change_ns ? pacer->last_burst_ns : pacer->last_change_ns;
	if(now > since && now - since >= CALM_NS)
	{
		pacer->level--;
		pacer->last_change_ns = now;
	}
}

static void arrived(FramePacer *pacer, uint64_t now)
{
	if(pacer->arrival_count)
	{
		uint64_t gap = now - pacer->arrivals[0];
		bool crowded = pacer->arrival_count >= 2 && now - pacer->arrivals[1] < pacer->interval_ns;
		if(gap >= BURST_GAP_NS || crowded)
			burst(pacer, now);
	}
	memmove(&pacer->arrivals[1], &pacer->arrivals[0], sizeof(pacer->arrivals[0]) * (FRAME_PACER_ARRIVALS - 1));
	pacer->arrivals[0] = now;
	if(pacer->arrival_count < FRAME_PACER_ARRIVALS)
		pacer->arrival_count++;
	settle(pacer, now);
}

static void note_present(FramePacer *pacer, uint64_t present_ns, uint64_t decoded_ns)
{
	if(pacer->last_present_ns && present_ns > pacer->last_present_ns)
	{
		uint64_t gap = present_ns - pacer->last_present_ns;
		if(gap > 41 * MS_NS)
			pacer->stats_gap_3++;
		else if(gap > 25 * MS_NS)
			pacer->stats_gap_2++;
		if(gap > pacer->stats_gap_max_ns)
			pacer->stats_gap_max_ns = gap;
	}
	pacer->last_present_ns = present_ns;
	if(present_ns > decoded_ns)
	{
		uint64_t wait = present_ns - decoded_ns;
		pacer->stats_wait_sum_ns += wait;
		if(wait > pacer->stats_wait_max_ns)
			pacer->stats_wait_max_ns = wait;
	}
	pacer->stats_presented++;
}

static void drop_oldest(FramePacer *pacer)
{
	if(!pacer->count)
		return;
	AMediaCodec_releaseOutputBuffer(pacer->codec, pacer->frames[0].index, false);
	pacer->count--;
	memmove(&pacer->frames[0], &pacer->frames[1], sizeof(pacer->frames[0]) * pacer->count);
}

typedef struct
{
	bool log;
	char line[320];
} PendingLog;

static void stats_maybe_log(FramePacer *pacer, uint64_t now, PendingLog *out)
{
	out->log = false;
	if(!pacer->stats_since_ns)
	{
		pacer->stats_since_ns = now;
		return;
	}
	if(now - pacer->stats_since_ns < LOG_INTERVAL_NS)
		return;
	uint32_t presented = pacer->stats_presented;
	snprintf(out->line, sizeof(out->line),
			"Frame pacing: mode %s, level %u, %u frames shown (%u paced), dropped %u overflow + %u catch-up, "
			"queue avg %.2f, added wait avg %.1f ms max %.1f ms; gaps between shown frames 25-41 ms: %u, >41 ms: %u, max %.1f ms; "
			"time paced %.0f%%, refresh %.2f ms",
			mode_name(pacer->mode), pacer->level, presented, pacer->stats_paced,
			pacer->stats_dropped_overflow, pacer->stats_dropped_catch_up,
			pacer->stats_depth_samples ? (double)pacer->stats_depth_sum / pacer->stats_depth_samples : 0.0,
			presented ? pacer->stats_wait_sum_ns / 1e6 / presented : 0.0, pacer->stats_wait_max_ns / 1e6,
			pacer->stats_gap_2, pacer->stats_gap_3, pacer->stats_gap_max_ns / 1e6,
			pacer->mode == FRAME_PACING_SMOOTH ? 100.0 :
				(pacer->stats_level_ns[0] + pacer->stats_level_ns[1] ? 100.0 * pacer->stats_level_ns[1] / (pacer->stats_level_ns[0] + pacer->stats_level_ns[1]) : 0.0),
			pacer->refresh_ns / 1e6);
	out->log = true;
	pacer->stats_since_ns = now;
	pacer->stats_presented = pacer->stats_paced = 0;
	pacer->stats_dropped_overflow = pacer->stats_dropped_catch_up = 0;
	pacer->stats_wait_sum_ns = pacer->stats_wait_max_ns = 0;
	pacer->stats_depth_sum = 0;
	pacer->stats_depth_samples = 0;
	pacer->stats_gap_2 = pacer->stats_gap_3 = 0;
	pacer->stats_gap_max_ns = 0;
	pacer->stats_level_ns[0] = pacer->stats_level_ns[1] = 0;
}

static void vsync_callback(int64_t frame_time_nanos, void *data)
{
	FramePacer *pacer = data;
	PendingLog pending_log = { 0 };
	chiaki_mutex_lock(&pacer->mutex);
	if(pacer->stop || !pacer->codec)
	{
		chiaki_mutex_unlock(&pacer->mutex);
		return;
	}
	uint64_t vsync = (uint64_t)frame_time_nanos;

	if(pacer->last_vsync_ns && vsync > pacer->last_vsync_ns)
	{
		uint64_t d = vsync - pacer->last_vsync_ns;
		// Learn the refresh period from callbacks that didn't skip a vsync
		if(d < pacer->refresh_ns * 3 / 2 && d > pacer->refresh_ns / 2)
			pacer->refresh_ns = (pacer->refresh_ns * 15 + d) / 16;
		pacer->stats_level_ns[pacer->level ? 1 : 0] += d < 250 * MS_NS ? d : 250 * MS_NS;
	}
	pacer->last_vsync_ns = vsync;
	settle(pacer, vsync);

	if(pacer->count)
	{
		if(!paced(pacer))
		{
			// Auto just went back to unpaced: show the newest now, drop the rest
			while(pacer->count > 1)
			{
				drop_oldest(pacer);
				pacer->stats_dropped_overflow++;
			}
			uint64_t now = now_ns();
			AMediaCodec_releaseOutputBuffer(pacer->codec, pacer->frames[0].index, true);
			note_present(pacer, now, pacer->frames[0].decoded_ns);
			pacer->count = 0;
		}
		else
		{
			pacer->stats_depth_sum += pacer->count;
			pacer->stats_depth_samples++;

			// A backlog of two or more that outlives its allowance loses its oldest frame
			if(pacer->count >= 2)
			{
				uint64_t allowance = pacer->mode == FRAME_PACING_SMOOTH ? SMOOTH_BACKLOG_NS : AUTO_BACKLOG_NS;
				if(!pacer->backlog_since_ns)
					pacer->backlog_since_ns = vsync;
				else if(vsync - pacer->backlog_since_ns >= allowance)
				{
					drop_oldest(pacer);
					pacer->stats_dropped_catch_up++;
					pacer->backlog_since_ns = 0;
				}
			}
			else
				pacer->backlog_since_ns = 0;

			// Shown on the next vsync, no faster than the stream's cadence (with a quarter interval for jitter)
			uint64_t target = vsync + pacer->refresh_ns;
			if(!pacer->last_present_ns || target < pacer->last_present_ns
					|| target - pacer->last_present_ns >= pacer->interval_ns * 3 / 4)
			{
				FramePacerFrame frame = pacer->frames[0];
				pacer->count--;
				memmove(&pacer->frames[0], &pacer->frames[1], sizeof(pacer->frames[0]) * pacer->count);
				// Not before halfway to the next vsync: the display takes it on the first vsync after,
				// and never two in one refresh
				AMediaCodec_releaseOutputBufferAtTime(pacer->codec, frame.index, (int64_t)(vsync + pacer->refresh_ns / 2));
				note_present(pacer, target, frame.decoded_ns);
				pacer->stats_paced++;
			}
		}
	}
	else
		pacer->backlog_since_ns = 0;

	stats_maybe_log(pacer, vsync, &pending_log);

	void *choreographer = choreographer_get_instance();
	if(choreographer)
		choreographer_post_frame_callback64(choreographer, vsync_callback, pacer);
	chiaki_mutex_unlock(&pacer->mutex);

	if(pending_log.log)
		CHIAKI_LOGI(pacer->log, "%s", pending_log.line);
}

static void *vsync_thread_func(void *user)
{
	FramePacer *pacer = user;
	if(chiaki_thread_set_current_nice(-8) != CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGW(pacer->log, "Frame pacer failed to raise its thread priority");

	ALooper *looper = ALooper_prepare(0);
	chiaki_mutex_lock(&pacer->mutex);
	if(pacer->stop)
	{
		chiaki_mutex_unlock(&pacer->mutex);
		return NULL;
	}
	ALooper_acquire(looper);
	pacer->looper = looper;
	void *choreographer = choreographer_get_instance();
	if(choreographer)
		choreographer_post_frame_callback64(choreographer, vsync_callback, pacer);
	else
		CHIAKI_LOGE(pacer->log, "Frame pacer got no AChoreographer");
	chiaki_mutex_unlock(&pacer->mutex);

	while(true)
	{
		chiaki_mutex_lock(&pacer->mutex);
		bool stop = pacer->stop;
		chiaki_mutex_unlock(&pacer->mutex);
		if(stop)
			break;
		ALooper_pollOnce(-1, NULL, NULL, NULL);
	}

	chiaki_mutex_lock(&pacer->mutex);
	pacer->looper = NULL;
	chiaki_mutex_unlock(&pacer->mutex);
	ALooper_release(looper);
	return NULL;
}

static void set_frame_rate(FramePacer *pacer, ANativeWindow *window)
{
	if(!window)
		return;
	void *lib = dlopen("libandroid.so", RTLD_NOW);
	if(!lib)
		return;
	float fps = 1e9f / (float)pacer->interval_ns;
	// Android 12+: also allow a display mode change that isn't seamless, e.g. 59.94 Hz -> 60 Hz,
	// which otherwise repeats a frame every 17 s
	NativeWindowSetFrameRateWithChangeStrategy with_strategy = dlsym(lib, "ANativeWindow_setFrameRateWithChangeStrategy");
	NativeWindowSetFrameRate plain = dlsym(lib, "ANativeWindow_setFrameRate");
	int32_t r = -1;
	if(with_strategy)
		r = with_strategy(window, fps, 1 /* FIXED_SOURCE */, 1 /* ALWAYS */);
	else if(plain)
		r = plain(window, fps, 1 /* FIXED_SOURCE */);
	CHIAKI_LOGI(pacer->log, "Frame pacer asked the display for %.2f fps: %d", fps, (int)r);
}

// Pacing off: no thread, frames are only counted for the log line
static void start_unpaced(FramePacer *pacer, AMediaCodec *codec)
{
	chiaki_mutex_lock(&pacer->mutex);
	pacer->mode = FRAME_PACING_OFF;
	pacer->codec = codec;
	pacer->stop = false;
	pacer->count = 0;
	pacer->last_present_ns = 0;
	chiaki_mutex_unlock(&pacer->mutex);
}

void frame_pacer_start(FramePacer *pacer, AMediaCodec *codec, ANativeWindow *window)
{
	if(pacer->thread_running)
		return;
	if(pacer->mode == FRAME_PACING_OFF)
	{
		start_unpaced(pacer, codec);
		return;
	}
	if(!choreographer_get_instance || !choreographer_post_frame_callback64)
	{
		void *lib = dlopen("libandroid.so", RTLD_NOW);
		if(lib)
		{
			choreographer_get_instance = (ChoreographerGetInstance)dlsym(lib, "AChoreographer_getInstance");
			choreographer_post_frame_callback64 = (ChoreographerPostFrameCallback64)dlsym(lib, "AChoreographer_postFrameCallback64");
		}
	}
	if(!choreographer_get_instance || !choreographer_post_frame_callback64)
	{
		CHIAKI_LOGW(pacer->log, "Frame pacer needs AChoreographer_postFrameCallback64 (Android 10), pacing stays off");
		start_unpaced(pacer, codec);
		return;
	}

	set_frame_rate(pacer, window);

	chiaki_mutex_lock(&pacer->mutex);
	pacer->codec = codec;
	pacer->stop = false;
	pacer->count = 0;
	pacer->last_vsync_ns = 0;
	pacer->last_present_ns = 0;
	pacer->backlog_since_ns = 0;
	chiaki_mutex_unlock(&pacer->mutex);

	if(chiaki_thread_create(&pacer->thread, vsync_thread_func, pacer) != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(pacer->log, "Frame pacer failed to create its thread, pacing stays off");
		start_unpaced(pacer, codec);
		return;
	}
	chiaki_thread_set_name(&pacer->thread, "Chiaki Pacer");
	pacer->thread_running = true;
	CHIAKI_LOGI(pacer->log, "Frame pacing on: mode %s, smooth depth %u, stream interval %.2f ms",
			mode_name(pacer->mode), pacer->smooth_depth, pacer->interval_ns / 1e6);
}

void frame_pacer_stop(FramePacer *pacer)
{
	chiaki_mutex_lock(&pacer->mutex);
	pacer->stop = true;
	if(pacer->looper)
		ALooper_wake(pacer->looper);
	chiaki_mutex_unlock(&pacer->mutex);
	if(pacer->thread_running)
	{
		chiaki_thread_join(&pacer->thread, NULL);
		pacer->thread_running = false;
	}

	chiaki_mutex_lock(&pacer->mutex);
	while(pacer->count)
		drop_oldest(pacer);
	pacer->codec = NULL;
	chiaki_mutex_unlock(&pacer->mutex);
}

bool frame_pacer_frame(FramePacer *pacer, size_t index)
{
	uint64_t now = now_ns();
	chiaki_mutex_lock(&pacer->mutex);
	if(!pacer->codec || pacer->stop)
	{
		chiaki_mutex_unlock(&pacer->mutex);
		return false;
	}
	arrived(pacer, now);
	if(!paced(pacer))
	{
		// Unpaced: as before, to the screen right away (older ones left from pacing are dropped)
		while(pacer->count)
		{
			drop_oldest(pacer);
			pacer->stats_dropped_overflow++;
		}
		AMediaCodec_releaseOutputBuffer(pacer->codec, index, true);
		note_present(pacer, now, now);
	}
	else
	{
		unsigned int limit = depth(pacer);
		while(pacer->count >= limit)
		{
			drop_oldest(pacer);
			pacer->stats_dropped_overflow++;
		}
		pacer->frames[pacer->count].index = index;
		pacer->frames[pacer->count].decoded_ns = now;
		pacer->count++;
	}
	PendingLog pending_log = { 0 };
	if(!pacer->thread_running)
		stats_maybe_log(pacer, now, &pending_log);
	chiaki_mutex_unlock(&pacer->mutex);
	if(pending_log.log)
		CHIAKI_LOGI(pacer->log, "%s", pending_log.line);
	return true;
}
