/*
 * MOC - music on console
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 */

/* PipeWire output driver.
 *
 * Three threads are involved:
 *
 *  - MOC's threads, which call the hw_funcs functions,
 *  - the PipeWire thread loop, which runs all event callbacks except
 *    process_cb() with the loop lock held, and
 *  - the PipeWire real-time data thread, which runs process_cb().
 *
 * Samples pass from play() to process_cb() through a lock-free ring buffer.
 * Everything else that is shared is protected by the loop lock or accessed
 * atomically. */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/utils/result.h>
#include <spa/utils/ringbuffer.h>

/*#define DEBUG*/

#include "common.h"
#include "audio.h"
#include "log.h"

/* How long to wait for the PipeWire daemon to respond (in seconds). */
#define RESPONSE_TIMEOUT	5

/* Drop the samples if the stream hasn't consumed anything for this long (in
 * milliseconds).  play() must not block for longer, because stopping the
 * output buffer waits for it. */
#define STALL_TIMEOUT		1000

/* Limits for a single sleep when waiting for space (in milliseconds). */
#define MIN_SLEEP		5
#define MAX_SLEEP		50

static struct pw_thread_loop *loop;
static struct pw_context *context;
static struct pw_core *core;
static struct pw_stream *stream;
static struct spa_hook core_listener;
static struct spa_hook stream_listener;

/* Parameters of the opened stream; rate is 0 if the device is closed. */
static struct sound_params params = { 0, 0, 0 };
static int bytes_per_frame;

/* The ring buffer.  Its size must be a power of 2. */
static struct spa_ringbuffer ring;
static char *ring_data;
static uint32_t ring_size;

/* Request to process_cb() to skip everything before flush_index. */
static uint32_t flush_index;
static int flush_pending;

/* Request to process_cb() to drain the stream when the ring is empty. */
static int draining;
static int drained;

/* Was anything played since the last reset? */
static int need_drain;

/* Set when the connection or the stream failed and must be reopened. */
static int broken;

/* Used to wait for the daemon to process our requests. */
static int sync_seq;
static int sync_done;

/* Is there any audio sink? */
static int sink_found;

/* Volume in %.  It's 'known' once the user or PipeWire has set it, and
 * 'dirty' if it has yet to be sent to the stream. */
static int volume = 100;
static int volume_known;
static int volume_dirty;

static void sleep_ms (const int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep (&ts, NULL);
}

/* PipeWire uses linear volume.  Use the same cubic scale as other mixers do
 * so that they show the same value as we do. */
static float volume_to_linear (const int vol)
{
	float v = vol / 100.0f;

	return v * v * v;
}

static int volume_from_linear (const float linear)
{
	int vol = lroundf (cbrtf (linear) * 100.0f);

	return CLAMP(0, vol, 100);
}

/* Send the volume to the stream.  Must be called with the loop locked. */
static void apply_volume ()
{
	int ix;
	float values[2];

	for (ix = 0; ix < params.channels; ix += 1)
		values[ix] = volume_to_linear (volume);

	if (pw_stream_set_control (stream, SPA_PROP_channelVolumes,
	                           params.channels, values, 0) >= 0)
		volume_dirty = 0;
}

static void core_done_cb (void *unused ATTR_UNUSED, uint32_t id, int seq)
{
	if (id == PW_ID_CORE && seq == sync_seq) {
		sync_done = 1;
		pw_thread_loop_signal (loop, false);
	}
}

static void core_error_cb (void *unused ATTR_UNUSED, uint32_t id,
                           int seq ATTR_UNUSED, int res,
                           const char *message LOGIT_ONLY)
{
	logit ("PipeWire error on object %u: %s (%s)", id, message,
	       spa_strerror (res));

	/* Other errors don't break the connection. */
	if (id == PW_ID_CORE && res == -EPIPE) {
		__atomic_store_n (&broken, 1, __ATOMIC_RELEASE);
		pw_thread_loop_signal (loop, false);
	}
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.done = core_done_cb,
	.error = core_error_cb
};

static void registry_global_cb (void *unused1 ATTR_UNUSED,
                                uint32_t id ATTR_UNUSED,
                                uint32_t permissions ATTR_UNUSED,
                                const char *type,
                                uint32_t version ATTR_UNUSED,
                                const struct spa_dict *props)
{
	const char *media_class;

	if (!props || strcmp (type, PW_TYPE_INTERFACE_Node))
		return;

	media_class = spa_dict_lookup (props, PW_KEY_MEDIA_CLASS);
	if (media_class && (!strcmp (media_class, "Audio/Sink")
	                    || !strcmp (media_class, "Audio/Duplex")))
		sink_found = 1;
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = registry_global_cb
};

static void state_changed_cb (void *unused ATTR_UNUSED,
                              enum pw_stream_state old ATTR_UNUSED,
                              enum pw_stream_state state,
                              const char *err LOGIT_ONLY)
{
	logit ("PipeWire stream state: %s", pw_stream_state_as_string (state));

	if (state == PW_STREAM_STATE_ERROR) {
		logit ("PipeWire stream error: %s", err ? err : "unknown");
		__atomic_store_n (&broken, 1, __ATOMIC_RELEASE);
	}

	/* The session manager may have restored a volume it remembers, so our
	 * volume can be set only after that. */
	if (state == PW_STREAM_STATE_STREAMING && volume_dirty)
		apply_volume ();

	pw_thread_loop_signal (loop, false);
}

static void control_info_cb (void *unused ATTR_UNUSED, uint32_t id,
                             const struct pw_stream_control *control)
{
	if (id != SPA_PROP_channelVolumes || control->n_values == 0)
		return;

	/* Don't lose the volume which still waits to be set. */
	if (volume_dirty)
		return;

	volume = volume_from_linear (control->values[0]);
	volume_known = 1;
}

/* Called from the real-time thread. */
static void process_cb (void *unused ATTR_UNUSED)
{
	struct pw_buffer *buf;
	struct spa_data *d;
	uint32_t index, frames, size, to_copy;
	int32_t fill;

	fill = spa_ringbuffer_get_read_index (&ring, &index);

	if (__atomic_exchange_n (&flush_pending, 0, __ATOMIC_ACQUIRE)) {
		int32_t to_skip = flush_index - index;

		/* Never go back if we have already read past that point. */
		if (to_skip > 0) {
			index += to_skip;
			spa_ringbuffer_read_update (&ring, index);
			fill = spa_ringbuffer_get_read_index (&ring, &index);
		}
	}

	if (fill <= 0) {
		int expected = 1;

		/* 2 means that the drain was already requested. */
		if (__atomic_compare_exchange_n (&draining, &expected, 2, 0,
		                                 __ATOMIC_ACQ_REL,
		                                 __ATOMIC_ACQUIRE))
			pw_stream_flush (stream, true);
		if (expected != 0)
			return;
		fill = 0;
	}

	buf = pw_stream_dequeue_buffer (stream);
	if (!buf)
		return;

	d = &buf->buffer->datas[0];
	if (!d->data) {
		pw_stream_queue_buffer (stream, buf);
		return;
	}

	frames = d->maxsize / bytes_per_frame;
	if (buf->requested)
		frames = SPA_MIN(frames, buf->requested);
	size = frames * bytes_per_frame;

	to_copy = SPA_MIN(size, (uint32_t)fill);
	if (to_copy) {
		spa_ringbuffer_read_data (&ring, ring_data, ring_size,
		                          index & (ring_size - 1),
		                          d->data, to_copy);
		spa_ringbuffer_read_update (&ring, index + to_copy);
	}

	/* Fill with silence what we don't have. */
	if (to_copy < size)
		memset ((char *)d->data + to_copy,
		        (params.fmt & SFMT_MASK_FORMAT) == SFMT_U8 ? 0x80 : 0,
		        size - to_copy);

	d->chunk->offset = 0;
	d->chunk->stride = bytes_per_frame;
	d->chunk->size = size;

	pw_stream_queue_buffer (stream, buf);
}

static void drained_cb (void *unused ATTR_UNUSED)
{
	drained = 1;
	pw_thread_loop_signal (loop, false);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = state_changed_cb,
	.control_info = control_info_cb,
	.process = process_cb,
	.drained = drained_cb
};

/* Disconnect from the daemon.  Must be called with the loop locked. */
static void disconnect_core ()
{
	if (core) {
		spa_hook_remove (&core_listener);
		pw_core_disconnect (core);
		core = NULL;
	}
}

/* Connect to the daemon.  Must be called with the loop locked.
 * Return 0 on error. */
static int connect_core ()
{
	core = pw_context_connect (context, NULL, 0);
	if (!core) {
		logit ("Can't connect to PipeWire: %s", spa_strerror (-errno));
		return 0;
	}

	spa_zero (core_listener);
	pw_core_add_listener (core, &core_listener, &core_events, NULL);
	__atomic_store_n (&broken, 0, __ATOMIC_RELEASE);

	return 1;
}

/* Is there a sink to play to?  PipeWire is often used only for video, in
 * which case it's running but we would play to nowhere.  Must be called with
 * the loop locked. */
static int find_sink ()
{
	struct pw_registry *registry;
	struct spa_hook registry_listener;

	registry = pw_core_get_registry (core, PW_VERSION_REGISTRY, 0);
	if (!registry)
		return 0;

	sink_found = 0;
	spa_zero (registry_listener);
	pw_registry_add_listener (registry, &registry_listener,
	                          &registry_events, NULL);

	/* All existing objects are announced before the reply to this. */
	sync_done = 0;
	sync_seq = pw_core_sync (core, PW_ID_CORE, 0);

	while (!sync_done && !broken) {
		if (pw_thread_loop_timed_wait (loop, RESPONSE_TIMEOUT) != 0)
			break;
	}

	spa_hook_remove (&registry_listener);
	pw_proxy_destroy ((struct pw_proxy *)registry);

	return sink_found;
}

static void pipewire_shutdown ()
{
	if (loop) {
		pw_thread_loop_lock (loop);
		disconnect_core ();
		pw_thread_loop_unlock (loop);
		pw_thread_loop_stop (loop);
	}

	if (context) {
		pw_context_destroy (context);
		context = NULL;
	}

	if (loop) {
		pw_thread_loop_destroy (loop);
		loop = NULL;
	}

	pw_deinit ();
}

static int pipewire_init (struct output_driver_caps *caps)
{
	int ok = 0;

	pw_init (NULL, NULL);

	loop = pw_thread_loop_new ("moc-pipewire", NULL);
	if (loop)
		context = pw_context_new (pw_thread_loop_get_loop (loop), NULL, 0);
	if (!context || pw_thread_loop_start (loop) < 0) {
		error ("Can't initialize PipeWire");
		pipewire_shutdown ();
		return 0;
	}

	pw_thread_loop_lock (loop);
	if (!connect_core ())
		error ("Can't connect to PipeWire; is it running?");
	else if (!find_sink ())
		error ("PipeWire has no audio output");
	else
		ok = 1;
	pw_thread_loop_unlock (loop);

	if (!ok) {
		pipewire_shutdown ();
		return 0;
	}

	caps->formats = SFMT_S8 | SFMT_U8 | SFMT_S16 | SFMT_S32 | SFMT_FLOAT
	                | SFMT_NE;
	caps->min_channels = 1;
	caps->max_channels = 2;

	logit ("Connected to PipeWire, library version %s",
	       pw_get_library_version ());

	return 1;
}

static enum spa_audio_format sfmt_to_spa (const long fmt)
{
	switch (fmt & SFMT_MASK_FORMAT) {
	case SFMT_S8:
		return SPA_AUDIO_FORMAT_S8;
	case SFMT_U8:
		return SPA_AUDIO_FORMAT_U8;
	case SFMT_S16:
		return SPA_AUDIO_FORMAT_S16;
	case SFMT_S32:
		return SPA_AUDIO_FORMAT_S32;
	case SFMT_FLOAT:
		return SPA_AUDIO_FORMAT_F32;
	default:
		return SPA_AUDIO_FORMAT_UNKNOWN;
	}
}

/* Create and connect the stream using params.  Must be called with the loop
 * locked.  Return 0 on error. */
static int start_stream ()
{
	struct pw_properties *props;
	struct spa_audio_info_raw info;
	struct spa_pod_builder builder;
	const struct spa_pod *pods[1];
	uint8_t pod_buf[1024];
	enum pw_stream_state state;

	props = pw_properties_new (PW_KEY_MEDIA_TYPE, "Audio",
	                           PW_KEY_MEDIA_CATEGORY, "Playback",
	                           PW_KEY_MEDIA_ROLE, "Music",
	                           PW_KEY_APP_NAME, "Music On Console",
	                           PW_KEY_NODE_NAME, "moc",
	                           NULL);
	if (!props)
		return 0;

	/* Let PipeWire switch the device to our rate if it's allowed to. */
	pw_properties_setf (props, PW_KEY_NODE_RATE, "1/%d", params.rate);

	stream = pw_stream_new (core, "Music On Console", props);
	if (!stream)
		return 0;

	spa_zero (stream_listener);
	pw_stream_add_listener (stream, &stream_listener, &stream_events, NULL);

	spa_zero (info);
	info.format = sfmt_to_spa (params.fmt);
	info.rate = params.rate;
	info.channels = params.channels;
	if (params.channels == 1)
		info.position[0] = SPA_AUDIO_CHANNEL_MONO;
	else {
		info.position[0] = SPA_AUDIO_CHANNEL_FL;
		info.position[1] = SPA_AUDIO_CHANNEL_FR;
	}

	spa_pod_builder_init (&builder, pod_buf, sizeof (pod_buf));
	pods[0] = spa_format_audio_raw_build (&builder, SPA_PARAM_EnumFormat,
	                                      &info);

	spa_ringbuffer_init (&ring);
	flush_pending = 0;
	draining = 0;
	drained = 0;
	need_drain = 0;
	volume_dirty = volume_known;

	if (pw_stream_connect (stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
	                       PW_STREAM_FLAG_AUTOCONNECT
	                       | PW_STREAM_FLAG_MAP_BUFFERS
	                       | PW_STREAM_FLAG_RT_PROCESS,
	                       pods, 1) < 0)
		return 0;

	while (!broken) {
		state = pw_stream_get_state (stream, NULL);
		if (state == PW_STREAM_STATE_PAUSED
		    || state == PW_STREAM_STATE_STREAMING)
			return 1;
		if (pw_thread_loop_timed_wait (loop, RESPONSE_TIMEOUT) != 0) {
			logit ("Timeout when connecting the stream");
			break;
		}
	}

	return 0;
}

/* Must be called with the loop locked. */
static void destroy_stream ()
{
	if (stream) {
		spa_hook_remove (&stream_listener);
		pw_stream_destroy (stream);
		stream = NULL;
	}
}

/* (Re)connect everything that is needed to play.  Return 0 on error. */
static int connect_stream ()
{
	int ok;

	pw_thread_loop_lock (loop);

	destroy_stream ();
	if (broken)
		disconnect_core ();

	ok = (core || connect_core ()) && start_stream ();
	if (!ok) {
		destroy_stream ();
		__atomic_store_n (&broken, 1, __ATOMIC_RELEASE);
	}

	pw_thread_loop_unlock (loop);

	return ok;
}

static void pipewire_close ();

static int pipewire_open (struct sound_params *sound_params)
{
	uint32_t wanted;

	assert (!stream);

	if (sfmt_to_spa (sound_params->fmt) == SPA_AUDIO_FORMAT_UNKNOWN) {
		char fmt_name[SFMT_STR_MAX];

		error ("Unsupported sound format: %s.",
		       sfmt_str (sound_params->fmt, fmt_name, sizeof (fmt_name)));
		return 0;
	}

	params = *sound_params;
	bytes_per_frame = params.channels * sfmt_Bps (params.fmt);

	/* Keep at least 1/4s: more than the largest usual PipeWire quantum. */
	wanted = (uint32_t)params.rate * bytes_per_frame / 4;
	for (ring_size = 4096; ring_size < wanted; ring_size *= 2)
		;
	ring_data = xmalloc (ring_size);

	if (!connect_stream ()) {
		error ("Can't open PipeWire stream");
		pipewire_close ();
		return 0;
	}

	logit ("PipeWire stream opened, buffer: %u bytes", ring_size);

	return 1;
}

/* Number of bytes in the ring buffer that will be played. */
static int ring_fill ()
{
	uint32_t index;
	int32_t fill;

	fill = spa_ringbuffer_get_write_index (&ring, &index);
	if (__atomic_load_n (&flush_pending, __ATOMIC_ACQUIRE))
		fill = index - flush_index;

	return MAX(fill, 0);
}

/* Play what is left in the buffers. */
static void drain ()
{
	int bps = params.rate * bytes_per_frame;
	int left_ms = (int64_t)ring_fill () * 1000 / bps + STALL_TIMEOUT / 2;

	__atomic_store_n (&draining, 1, __ATOMIC_RELEASE);

	pw_thread_loop_lock (loop);
	if (pw_stream_get_state (stream, NULL) == PW_STREAM_STATE_STREAMING) {
		struct timespec abstime;

		pw_thread_loop_get_time (loop, &abstime,
		                         left_ms * (int64_t)1000000);
		while (!drained && !broken) {
			if (pw_thread_loop_timed_wait_full (loop, &abstime) != 0) {
				logit ("Timeout when draining the stream");
				break;
			}
		}
	}
	pw_thread_loop_unlock (loop);
}

static void pipewire_close ()
{
	if (stream && need_drain
	    && !__atomic_load_n (&broken, __ATOMIC_ACQUIRE))
		drain ();

	pw_thread_loop_lock (loop);
	destroy_stream ();
	pw_thread_loop_unlock (loop);

	free (ring_data);
	ring_data = NULL;
	params.rate = 0;

	logit ("PipeWire stream closed");
}

static int pipewire_play (const char *buff, const size_t size)
{
	int bps = params.rate * bytes_per_frame;
	int stalled = 0;
	size_t pos = 0;

	assert (ring_data != NULL);

	/* Returning an error would terminate the server, so if PipeWire is
	 * gone (it may have been restarted) drop the sound and keep trying. */
	if (__atomic_load_n (&broken, __ATOMIC_ACQUIRE)) {
		logit ("Connection to PipeWire is lost, reconnecting");
		if (!connect_stream ()) {
			sleep_ms (STALL_TIMEOUT);
			return size;
		}
	}

	while (pos < size) {
		uint32_t index, space, to_write;
		int32_t fill;

		fill = spa_ringbuffer_get_write_index (&ring, &index);
		space = ring_size - SPA_CLAMP(fill, 0, (int32_t)ring_size);
		to_write = SPA_MIN(space, size - pos);
		to_write -= to_write % bytes_per_frame;

		if (to_write) {
			spa_ringbuffer_write_data (&ring, ring_data, ring_size,
			                           index & (ring_size - 1),
			                           buff + pos, to_write);
			spa_ringbuffer_write_update (&ring, index + to_write);
			pos += to_write;
			need_drain = 1;
			stalled = 0;
		}
		else {
			int ms = (int64_t)(size - pos) * 1000 / bps;

			if (stalled >= STALL_TIMEOUT
			    || __atomic_load_n (&broken, __ATOMIC_ACQUIRE)) {
				logit ("PipeWire doesn't play, dropping %zu bytes",
				       size - pos);
				break;
			}

			ms = CLAMP(MIN_SLEEP, ms, MAX_SLEEP);
			sleep_ms (ms);
			stalled += ms;
		}
	}

	return size;
}

static int pipewire_read_mixer ()
{
	int vol;

	pw_thread_loop_lock (loop);
	vol = volume;
	pw_thread_loop_unlock (loop);

	return vol;
}

static void pipewire_set_mixer (int vol)
{
	pw_thread_loop_lock (loop);
	volume = CLAMP(0, vol, 100);
	volume_known = 1;
	volume_dirty = 1;
	if (stream && pw_stream_get_state (stream, NULL)
	              == PW_STREAM_STATE_STREAMING)
		apply_volume ();
	pw_thread_loop_unlock (loop);
}

static int pipewire_get_buff_fill ()
{
	struct pw_time t;
	int64_t fill;

	if (!ring_data)
		return 0;

	fill = ring_fill ();

	pw_thread_loop_lock (loop);
	spa_zero (t);
	if (stream && pw_stream_get_time_n (stream, &t, sizeof (t)) == 0) {
		fill += t.queued + t.buffered * bytes_per_frame;
		if (t.rate.denom && t.delay > 0)
			fill += t.delay * t.rate.num * params.rate
			        / t.rate.denom * bytes_per_frame;
	}
	pw_thread_loop_unlock (loop);

	return fill;
}

static int pipewire_reset ()
{
	uint32_t index;

	if (!ring_data)
		return 1;

	/* Only the reader may move the read index, so just ask for it. */
	spa_ringbuffer_get_write_index (&ring, &index);
	flush_index = index;
	__atomic_store_n (&flush_pending, 1, __ATOMIC_RELEASE);
	need_drain = 0;

	return 1;
}

static int pipewire_get_rate ()
{
	/* PipeWire does any resampling that is needed. */
	return params.rate;
}

static void pipewire_toggle_mixer_channel ()
{
}

static char *pipewire_get_mixer_channel_name ()
{
	return xstrdup ("PipeWire");
}

void pipewire_funcs (struct hw_funcs *funcs)
{
	funcs->init = pipewire_init;
	funcs->shutdown = pipewire_shutdown;
	funcs->open = pipewire_open;
	funcs->close = pipewire_close;
	funcs->play = pipewire_play;
	funcs->read_mixer = pipewire_read_mixer;
	funcs->set_mixer = pipewire_set_mixer;
	funcs->get_buff_fill = pipewire_get_buff_fill;
	funcs->reset = pipewire_reset;
	funcs->get_rate = pipewire_get_rate;
	funcs->toggle_mixer_channel = pipewire_toggle_mixer_channel;
	funcs->get_mixer_channel_name = pipewire_get_mixer_channel_name;
}
