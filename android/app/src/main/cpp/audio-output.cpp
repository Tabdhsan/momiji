// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include "audio-output.h"

#include "circular-buf.hpp"

#include <chiaki/log.h>
#include <chiaki/thread.h>
#include <chiaki/time.h>

#include <oboe/Oboe.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#define BUFFER_CHUNK_SIZE 1024
#define BUFFER_CHUNKS_COUNT 32

// The audio comes at the console's pace but plays at the device's, which can be a little slower,
// e.g. over HDMI. Then the buffer slowly fills up during a session, and the sound falls behind the
// picture, up to the buffer's whole size (about 170 ms), where the newest audio gets dropped.
// What is still queued when the buffer is at its lowest over CATCH_UP_WINDOW_MS is never needed:
// once that is more than CATCH_UP_KEEP_MS + CATCH_UP_SLACK_MS, it's skipped down to CATCH_UP_KEEP_MS.
#define CATCH_UP_WINDOW_MS 4000
#define CATCH_UP_KEEP_MS 20
#define CATCH_UP_SLACK_MS 20

// Gentle catch-up, ported from AudioPlayout of chiaki-ng-core: judged on the lowest fill over a
// shorter window, from RESAMPLE_ABOVE_PERCENT of CATCH_UP_KEEP_MS the callback reads
// RESAMPLE_PER_MILLE more frames than it plays and interpolates linearly between them (0.5 % faster,
// under 9 cents, no seams) until the buffer is back at CATCH_UP_KEEP_MS. A delay that a late burst
// left behind is played away in a few seconds instead of waiting for the 4 s window's skip.
#define RESAMPLE_WINDOW_MS 500
#define RESAMPLE_ABOVE_PERCENT 110
#define RESAMPLE_PER_MILLE 5
// The largest callback the resampler handles, in frames; bigger ones play normally
#define RESAMPLE_MAX_FRAMES 4096
#define AUDIO_LOG_INTERVAL_US 10000000

using AudioBuffer = CircularBuffer<BUFFER_CHUNKS_COUNT, BUFFER_CHUNK_SIZE>;

class AudioOutput;

class AudioOutputCallback: public oboe::AudioStreamCallback
{
private:
	AudioOutput *audio_output;

public:
	AudioOutputCallback(AudioOutput *audio_output) : audio_output(audio_output) {}
	oboe::DataCallbackResult onAudioReady(oboe::AudioStream *stream, void *audioData, int32_t numFrames) override;
	void onErrorBeforeClose(oboe::AudioStream *stream, oboe::Result error) override;
	void onErrorAfterClose(oboe::AudioStream *stream, oboe::Result error) override;
};

struct AudioOutput
{
	ChiakiLog *log;
	oboe::ManagedStream stream;
	AudioOutputCallback stream_callback;
	AudioBuffer buf;
	uint32_t channels = 0;
	uint32_t rate = 0;
	// AAudio streams get disconnected over and over on some devices (e.g. Rockchip TV boxes
	// that play on HDMI and the speaker at once), OpenSL ES goes through AudioTrack, which copes
	bool use_opensl = false;
	// Picked by the app, e.g. HDMI instead of a controller's headphone jack, see android_chiaki_audio_output_set_device()
	int32_t device_id = oboe::kUnspecified;
	std::mutex stream_mutex;
	// Oboe's error thread might still use a replaced stream, so they are only deleted with the AudioOutput
	std::vector<oboe::ManagedStream> old_streams;

	// Bytes in buf. Signed, as the stream's callback can count a pop before the frame's push is counted.
	std::atomic<int64_t> queued{0};
	// The lowest the buffer got in the current window, and how long the window is so far.
	// Only the stream's callback uses these.
	int64_t window_lowest = INT64_MAX;
	int64_t window_frames = 0;
	// The lowest over the last window, for the statistics
	std::atomic<int32_t> lowest_ms{0};
	// Skipped by the callback, logged from the decoder's thread, as the callback shouldn't write files
	std::atomic<int32_t> skipped_ms{0};
	std::atomic<int32_t> skipped_from_ms{0};

	// Gentle catch-up, only used by the stream's callback
	int64_t resample_window_lowest = INT64_MAX;
	int64_t resample_window_frames = 0;
	bool catching_up = false;
	double resample_extra = 0.0; // fractional extra frames owed
	std::vector<int16_t> resample_scratch;
	// Frames played away by catching up, for the log line
	std::atomic<int64_t> caught_up_frames{0};
	// Logged from the decoder's thread
	uint64_t log_last_us = 0;
	int64_t log_caught_up_frames = 0;

	AudioOutput() : stream_callback(this) {}
};

// ao->stream_mutex must be locked
static void open_stream(AudioOutput *ao)
{
	if(ao->stream)
	{
		ao->stream->close();
		ao->old_streams.push_back(std::move(ao->stream));
	}

	oboe::AudioStreamBuilder builder;
	// Shared: exclusive streams are refused or dropped by some HDMI outputs, e.g. on TV boxes
	builder.setPerformanceMode(oboe::PerformanceMode::LowLatency)
		->setSharingMode(oboe::SharingMode::Shared)
		->setUsage(oboe::Usage::Game)
		->setFormat(oboe::AudioFormat::I16)
		->setChannelCount(ao->channels)
		->setSampleRate(ao->rate)
		->setCallback(&ao->stream_callback);
	if(ao->device_id != oboe::kUnspecified)
		builder.setDeviceId(ao->device_id); // OpenSL ES can't pick the device
	else if(ao->use_opensl)
		builder.setAudioApi(oboe::AudioApi::OpenSLES);

	auto result = builder.openManagedStream(ao->stream);
	if(result == oboe::Result::OK)
		CHIAKI_LOGI(ao->log, "Audio Output opened Oboe stream on device %d", (int)ao->stream->getDeviceId());
	else
	{
		CHIAKI_LOGE(ao->log, "Audio Output failed to open Oboe stream: %s", oboe::convertToText(result));
		return;
	}

	result = ao->stream->start();
	if(result == oboe::Result::OK)
		CHIAKI_LOGI(ao->log, "Audio Output started Oboe stream");
	else
		CHIAKI_LOGE(ao->log, "Audio Output failed to start Oboe stream: %s", oboe::convertToText(result));
}

extern "C" void *android_chiaki_audio_output_new(ChiakiLog *log)
{
	auto r = new AudioOutput();
	r->log = log;
	return r;
}

extern "C" void android_chiaki_audio_output_free(void *audio_output)
{
	if(!audio_output)
		return;
	auto ao = reinterpret_cast<AudioOutput *>(audio_output);
	ao->stream = nullptr;
	ao->old_streams.clear();
	delete ao;
}

extern "C" void android_chiaki_audio_output_settings(uint32_t channels, uint32_t rate, void *audio_output)
{
	auto ao = reinterpret_cast<AudioOutput *>(audio_output);
	std::lock_guard<std::mutex> lock(ao->stream_mutex);
	ao->channels = channels;
	ao->rate = rate;
	// Before the stream starts its callback
	ao->resample_scratch.assign(static_cast<size_t>(RESAMPLE_MAX_FRAMES + RESAMPLE_MAX_FRAMES / 100 + 2) * channels, 0);
	open_stream(ao);
}

extern "C" void android_chiaki_audio_output_set_device(int32_t device_id, void *audio_output)
{
	auto ao = reinterpret_cast<AudioOutput *>(audio_output);
	std::lock_guard<std::mutex> lock(ao->stream_mutex);
	if(device_id == ao->device_id)
		return;
	ao->device_id = device_id;
	if(!ao->channels)
		return; // the stream isn't open yet
	CHIAKI_LOGI(ao->log, "Audio Output switching to device %d", (int)device_id);
	open_stream(ao);
}

extern "C" void android_chiaki_audio_output_frame(int16_t *buf, size_t samples_count, void *audio_output)
{
	auto ao = reinterpret_cast<AudioOutput *>(audio_output);

	size_t buf_size = samples_count * sizeof(int16_t);
	size_t pushed = ao->buf.Push(reinterpret_cast<uint8_t *>(buf), buf_size);
	ao->queued.fetch_add(static_cast<int64_t>(pushed), std::memory_order_relaxed);
	if(pushed < buf_size)
		CHIAKI_LOGW(ao->log, "Audio Output Buffer Overflow!");

	int32_t skipped_ms = ao->skipped_ms.exchange(0, std::memory_order_relaxed);
	if(skipped_ms)
		CHIAKI_LOGI(ao->log, "Audio Output was %d ms behind, skipped %d ms to catch up",
				(int)ao->skipped_from_ms.load(std::memory_order_relaxed), (int)skipped_ms);

	uint64_t now = chiaki_time_now_monotonic_us();
	if(!ao->log_last_us)
		ao->log_last_us = now;
	else if(now - ao->log_last_us >= AUDIO_LOG_INTERVAL_US && ao->rate)
	{
		int64_t caught_up = ao->caught_up_frames.load(std::memory_order_relaxed);
		CHIAKI_LOGI(ao->log, "Audio Output: buffer lowest %d ms, played %.1f ms away by catching up",
				(int)ao->lowest_ms.load(std::memory_order_relaxed),
				(caught_up - ao->log_caught_up_frames) * 1000.0 / ao->rate);
		ao->log_caught_up_frames = caught_up;
		ao->log_last_us = now;
	}
}

extern "C" int32_t android_chiaki_audio_output_buffered_ms(void *audio_output)
{
	auto ao = reinterpret_cast<AudioOutput *>(audio_output);
	return ao->lowest_ms.load(std::memory_order_relaxed);
}

/**
 * Called by the stream's callback instead of a plain Pop() while catching up: fills num_frames
 * from a few more frames of the buffer, interpolated. Returns false (nothing taken) if it can't.
 */
static bool resample_pop(AudioOutput *ao, oboe::AudioStream *stream, int16_t *out, int32_t num_frames)
{
	int32_t channels = stream->getChannelCount();
	int64_t bytes_per_frame = stream->getBytesPerFrame();
	if(num_frames < 2 || num_frames > RESAMPLE_MAX_FRAMES || channels <= 0
			|| ao->resample_scratch.size() < static_cast<size_t>(RESAMPLE_MAX_FRAMES + RESAMPLE_MAX_FRAMES / 100 + 2) * channels)
		return false;
	ao->resample_extra += num_frames * RESAMPLE_PER_MILLE / 1000.0;
	int32_t extra = static_cast<int32_t>(ao->resample_extra);
	if(extra < 1)
		return false; // nothing to take away this time, a plain pop
	int32_t in_frames = num_frames + extra;
	int64_t queued = ao->queued.load(std::memory_order_relaxed);
	if(queued < in_frames * bytes_per_frame)
		return false;
	auto scratch = ao->resample_scratch.data();
	size_t want = static_cast<size_t>(in_frames * bytes_per_frame);
	size_t got = ao->buf.Pop(reinterpret_cast<uint8_t *>(scratch), want);
	ao->queued.fetch_sub(static_cast<int64_t>(got), std::memory_order_relaxed);
	int32_t got_frames = static_cast<int32_t>(got / bytes_per_frame);
	if(got_frames < 2)
	{
		memset(out, 0, static_cast<size_t>(num_frames * bytes_per_frame));
		return true;
	}
	// Spread got_frames over num_frames, the first and last kept as they are
	double step = static_cast<double>(got_frames - 1) / (num_frames - 1);
	for(int32_t i = 0; i < num_frames; i++)
	{
		double pos = i * step;
		int32_t idx = static_cast<int32_t>(pos);
		if(idx >= got_frames - 1)
			idx = got_frames - 2;
		double frac = pos - idx;
		const int16_t *a = scratch + idx * channels;
		const int16_t *b = a + channels;
		for(int32_t c = 0; c < channels; c++)
			out[i * channels + c] = static_cast<int16_t>(a[c] + (b[c] - a[c]) * frac);
	}
	ao->resample_extra -= got_frames - num_frames;
	if(ao->resample_extra < 0)
		ao->resample_extra = 0;
	ao->caught_up_frames.fetch_add(got_frames - num_frames, std::memory_order_relaxed);
	return true;
}

// Decides when to start and stop catching up gently, see RESAMPLE_WINDOW_MS
static void resample_judge(AudioOutput *ao, oboe::AudioStream *stream, int32_t num_frames)
{
	int64_t bytes_per_frame = stream->getBytesPerFrame();
	int64_t bytes_per_ms = static_cast<int64_t>(stream->getSampleRate()) * bytes_per_frame / 1000;
	if(bytes_per_frame <= 0 || bytes_per_ms <= 0)
		return;
	int64_t queued = std::max<int64_t>(0, ao->queued.load(std::memory_order_relaxed));
	int64_t target = bytes_per_ms * CATCH_UP_KEEP_MS;
	if(ao->catching_up && queued <= target)
	{
		ao->catching_up = false;
		ao->resample_extra = 0;
	}
	ao->resample_window_lowest = std::min(ao->resample_window_lowest, queued);
	ao->resample_window_frames += num_frames;
	if(ao->resample_window_frames * 1000 < static_cast<int64_t>(stream->getSampleRate()) * RESAMPLE_WINDOW_MS)
		return;
	int64_t lowest = ao->resample_window_lowest;
	ao->resample_window_lowest = INT64_MAX;
	ao->resample_window_frames = 0;
	if(lowest * 100 > target * RESAMPLE_ABOVE_PERCENT)
		ao->catching_up = true;
}

// Called by the stream's callback after it took its audio
static void catch_up(AudioOutput *ao, oboe::AudioStream *stream, int32_t num_frames)
{
	int64_t bytes_per_frame = stream->getBytesPerFrame();
	int64_t bytes_per_ms = static_cast<int64_t>(stream->getSampleRate()) * bytes_per_frame / 1000;
	if(bytes_per_frame <= 0 || bytes_per_ms <= 0)
		return;
	int64_t queued = std::max<int64_t>(0, ao->queued.load(std::memory_order_relaxed));
	ao->window_lowest = std::min(ao->window_lowest, queued);
	ao->window_frames += num_frames;
	if(ao->window_frames * 1000 < static_cast<int64_t>(stream->getSampleRate()) * CATCH_UP_WINDOW_MS)
		return;

	int64_t lowest = ao->window_lowest;
	ao->window_lowest = INT64_MAX;
	ao->window_frames = 0;
	ao->lowest_ms.store(static_cast<int32_t>(lowest / bytes_per_ms), std::memory_order_relaxed);
	if(lowest <= bytes_per_ms * (CATCH_UP_KEEP_MS + CATCH_UP_SLACK_MS))
		return;

	int64_t skip = (lowest - bytes_per_ms * CATCH_UP_KEEP_MS) / bytes_per_frame * bytes_per_frame;
	uint8_t scratch[BUFFER_CHUNK_SIZE];
	int64_t skipped = 0;
	while(skipped < skip)
	{
		size_t popped = ao->buf.Pop(scratch, static_cast<size_t>(std::min<int64_t>(sizeof(scratch), skip - skipped)));
		if(!popped)
			break;
		skipped += static_cast<int64_t>(popped);
	}
	ao->queued.fetch_sub(skipped, std::memory_order_relaxed);
	ao->skipped_from_ms.store(static_cast<int32_t>(lowest / bytes_per_ms), std::memory_order_relaxed);
	ao->skipped_ms.fetch_add(static_cast<int32_t>(skipped / bytes_per_ms), std::memory_order_relaxed);
}

oboe::DataCallbackResult AudioOutputCallback::onAudioReady(oboe::AudioStream *stream, void *audio_data, int32_t num_frames)
{
	if(stream->getFormat() != oboe::AudioFormat::I16)
	{
		CHIAKI_LOGE(audio_output->log, "Oboe stream has invalid format in callback");
		return oboe::DataCallbackResult::Stop;
	}

	int32_t bytes_per_frame = stream->getBytesPerFrame();
	size_t buf_size_requested = static_cast<size_t>(bytes_per_frame * num_frames);
	auto buf = reinterpret_cast<uint8_t *>(audio_data);

	size_t buf_size_delivered;
	if(audio_output->catching_up && resample_pop(audio_output, stream, reinterpret_cast<int16_t *>(audio_data), num_frames))
		buf_size_delivered = buf_size_requested;
	else
	{
		buf_size_delivered = audio_output->buf.Pop(buf, buf_size_requested);
		audio_output->queued.fetch_sub(static_cast<int64_t>(buf_size_delivered), std::memory_order_relaxed);
	}
	resample_judge(audio_output, stream, num_frames);
	catch_up(audio_output, stream, num_frames);

	if(buf_size_delivered < buf_size_requested)
	{
		CHIAKI_LOGV(audio_output->log, "Audio Output Buffer Underflow!");
		memset(buf + buf_size_delivered, 0, buf_size_requested - buf_size_delivered);
	}

	return oboe::DataCallbackResult::Continue;
}

void AudioOutputCallback::onErrorBeforeClose(oboe::AudioStream *stream, oboe::Result error)
{
	CHIAKI_LOGE(audio_output->log, "Oboe reported error before close: %s", oboe::convertToText(error));
}

void AudioOutputCallback::onErrorAfterClose(oboe::AudioStream *stream, oboe::Result error)
{
	CHIAKI_LOGE(audio_output->log, "Oboe reported error after close: %s", oboe::convertToText(error));
	std::lock_guard<std::mutex> lock(audio_output->stream_mutex);
	if(stream != audio_output->stream.get())
		return; // already replaced by android_chiaki_audio_output_set_device()
	// The output device changed (e.g. HDMI audio was rerouted), which closes the stream.
	// Oboe calls this on its own thread, where opening a new stream is allowed.
	if(error == oboe::Result::ErrorDisconnected)
	{
		CHIAKI_LOGI(audio_output->log, "Audio Output reopening Oboe stream with OpenSL ES after disconnect");
		audio_output->use_opensl = true;
		open_stream(audio_output);
	}
}
