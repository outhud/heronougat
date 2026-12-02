/*
 * audio.primary.hero - Android 7.1 audio HAL (device API 2.0) for the HTC Hero (hero-art stage 12, D92).
 *
 * The sound card is htc-hero's MSM7K ADSP ALSA card on the 7.3 kernel (port-lts sound/arm/msm7k, htc-hero A1/A2):
 * card 0, device 0, S16_LE, 8-48 kHz, 1-2 channels both ways; playback periods up to one DSP slot (4800 bytes).
 * The speaker/earpiece/headset choice is the AMSS SND endpoint behind the "Audio Route" control; routing and volume
 * rules come from M12's plain-C hero_audio_policy.c and are applied by hero_audio_mixer.c (tinyalsa).
 *
 * Output: one primary stream, 44.1 kHz stereo, 4 periods of 1024 frames (4096 bytes; with 4 periods the DSP never
 * waits for the app, htc-hero A2 t5). The PCM opens on the first write after standby (the modem's start chain takes
 * ~120 ms; the kernel's write wait is 2 s) and closes on standby. A failed write closes the PCM and sleeps for the
 * buffer's duration, so AudioFlinger keeps its pace and the next write retries.
 * Input: any rate in the card's list, mono or stereo, 40 ms periods (>= 512 bytes), from the handset mic or the
 * headset mic. The HTC acoustic table must be loaded or the mic gives DC (htc-hero 12c): init.hero.rc does that.
 * Calls: set_mode/set_voice_volume/set_mic_mute drive the modem's voice path through the same policy (untested: no
 * SIM is served on 2G/3G, D91).
 */
#define LOG_TAG "audio_hw_hero"
/*#define LOG_NDEBUG 0*/

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <cutils/log.h>
#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#include "hero_audio_mixer.h"
#include "hero_audio_policy.h"

#define CARD			0
#define DEVICE			0
#define OUT_RATE		44100
#define OUT_PERIOD_FRAMES	1024
#define OUT_PERIODS		8	/* 186 ms. hero.audio.out_periods (2..16) read when the output stream opens. s12-l1: 4 (93 ms)
				 * stuttered audibly in the ringtone; 8 played it in real time, the owner: "much smoother" */
#define IN_PERIODS		4

struct hero_dev;

struct hero_out {
	struct audio_stream_out stream;
	pthread_mutex_t lock;
	struct hero_dev *dev;
	struct pcm *pcm;
	int standby;
	audio_devices_t devices;
	uint64_t frames;		/* frames written since open (presentation position) */
	unsigned write_errors, opens, underruns;
	unsigned start_threshold, stop_threshold;
	unsigned periods;		/* buffer = periods x OUT_PERIOD_FRAMES (driver max 64 KiB = 16) */
};

struct hero_in {
	struct audio_stream_in stream;
	pthread_mutex_t lock;
	struct hero_dev *dev;
	struct pcm *pcm;
	int standby;
	audio_devices_t device;
	unsigned rate, channels;
	uint64_t frames;
	unsigned read_errors, opens;
};

struct hero_dev {
	struct audio_hw_device hw;
	pthread_mutex_t lock;
	struct hero_mixer *mixer;
	struct hap_state st;
	int pcm_volume;			/* AUDPP Q13 gain of media playback, ro.hero.audio.pcm_volume */
	struct hero_out *out;
	struct hero_in *in;
};

/* ---- routing ---- */

static unsigned out_bits(audio_devices_t d)
{
	unsigned b = 0;
	if (d & AUDIO_DEVICE_OUT_EARPIECE)
		b |= HAP_OUT_EARPIECE;
	if (d & AUDIO_DEVICE_OUT_SPEAKER)
		b |= HAP_OUT_SPEAKER;
	if (d & AUDIO_DEVICE_OUT_WIRED_HEADSET)
		b |= HAP_OUT_HEADSET;
	if (d & AUDIO_DEVICE_OUT_WIRED_HEADPHONE)
		b |= HAP_OUT_HEADPHONE;
	if (d & AUDIO_DEVICE_OUT_ALL_SCO)
		b |= HAP_OUT_BT_SCO;
	return b;
}

static unsigned in_bits(audio_devices_t d)
{
	if ((d & AUDIO_DEVICE_IN_WIRED_HEADSET) == AUDIO_DEVICE_IN_WIRED_HEADSET)
		return HAP_IN_HEADSET_MIC;
	if ((d & AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET) == AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET)
		return HAP_IN_BT_SCO;
	if ((d & AUDIO_DEVICE_IN_BUILTIN_MIC) == AUDIO_DEVICE_IN_BUILTIN_MIC ||
	    (d & AUDIO_DEVICE_IN_BACK_MIC) == AUDIO_DEVICE_IN_BACK_MIC)
		return HAP_IN_MIC;
	return HAP_IN_NONE;
}

/* dev->lock held */
static void apply_route(struct hero_dev *dev, const char *why)
{
	struct hap_route r;
	int rc;

	if (!dev->mixer)
		return;
	hap_route(&dev->st, &r);
	rc = hm_apply_route(dev->mixer, &r);
	ALOGI("route (%s): out %#x in %#x mode %s -> %s rx_mute %d tx_mute %d%s", why, dev->st.out_devices,
	      dev->st.in_device, hap_mode_name(dev->st.mode), r.endpoint, r.voice_rx_mute, r.voice_tx_mute,
	      rc ? " (mixer error)" : "");
}

/* ---- output ---- */

static uint32_t out_get_sample_rate(const struct audio_stream *s __unused) { return OUT_RATE; }
static int out_set_sample_rate(struct audio_stream *s __unused, uint32_t r __unused) { return -ENOSYS; }
static size_t out_get_buffer_size(const struct audio_stream *s __unused) { return OUT_PERIOD_FRAMES * 4; }
static audio_channel_mask_t out_get_channels(const struct audio_stream *s __unused) { return AUDIO_CHANNEL_OUT_STEREO; }
static audio_format_t out_get_format(const struct audio_stream *s __unused) { return AUDIO_FORMAT_PCM_16_BIT; }
static int out_set_format(struct audio_stream *s __unused, audio_format_t f __unused) { return -ENOSYS; }

/* out->lock held */
static void out_close_pcm(struct hero_out *out)
{
	if (out->pcm) {
		pcm_close(out->pcm);
		out->pcm = NULL;
	}
	out->standby = 1;
}

static int out_standby(struct audio_stream *stream)
{
	struct hero_out *out = (struct hero_out *)stream;
	pthread_mutex_lock(&out->lock);
	if (!out->standby) {
		ALOGV("output standby");
		out_close_pcm(out);
	}
	pthread_mutex_unlock(&out->lock);
	return 0;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
	const struct hero_out *out = (const struct hero_out *)stream;
	dprintf(fd, "  hero out: devices %#x standby %d opens %u write_errors %u underruns %u frames %" PRIu64
		" start %u stop %u\n", out->devices, out->standby, out->opens, out->write_errors, out->underruns,
		out->frames, out->start_threshold, out->stop_threshold);
	return 0;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
	struct hero_out *out = (struct hero_out *)stream;
	struct hero_dev *dev = out->dev;
	struct str_parms *p = str_parms_create_str(kvpairs);
	int val;

	if (!p)
		return -ENOMEM;
	if (str_parms_get_int(p, AUDIO_PARAMETER_STREAM_ROUTING, &val) >= 0 && val != 0) {
		pthread_mutex_lock(&dev->lock);
		pthread_mutex_lock(&out->lock);
		out->devices = val;
		dev->st.out_devices = out_bits(val);
		apply_route(dev, "output");
		pthread_mutex_unlock(&out->lock);
		pthread_mutex_unlock(&dev->lock);
	}
	str_parms_destroy(p);
	return 0;
}

static char *out_get_parameters(const struct audio_stream *s __unused, const char *k __unused) { return strdup(""); }

static uint32_t out_get_latency(const struct audio_stream_out *s)
{
	return OUT_PERIOD_FRAMES * ((const struct hero_out *)s)->periods * 1000 / OUT_RATE;
}

static int out_set_volume(struct audio_stream_out *s __unused, float l __unused, float r __unused) { return -ENOSYS; }

/* out->lock held.
 * Thresholds (s12-a2: with tinyalsa's defaults, start at half a buffer and stop on an empty one, the DSP stream was
 * started 38 times in 7 s and took 17 periods: every underrun cost a ~120 ms modem restart). Read at each open, so a
 * test can compare them within one boot:
 *   hero.audio.start_full (1): start with a full buffer (as htc-hero A2's tinyplay runs), else tinyalsa's half buffer
 *   hero.audio.no_xrun (1): never stop on an underrun (stop_threshold = INT_MAX); the driver then waits for the app's
 *     next period (its ack refill) instead of a stop + DSP restart */
static int out_open_pcm(struct hero_out *out)
{
	struct pcm_config cfg = {
		.channels = 2, .rate = OUT_RATE, .period_size = OUT_PERIOD_FRAMES, .period_count = out->periods,
		.format = PCM_FORMAT_S16_LE,
	};
	if (property_get_bool("hero.audio.start_full", true))
		cfg.start_threshold = OUT_PERIOD_FRAMES * out->periods;
	if (property_get_bool("hero.audio.no_xrun", true))
		cfg.stop_threshold = INT_MAX;
	out->start_threshold = cfg.start_threshold;
	out->stop_threshold = cfg.stop_threshold;
	/* NORESTART: pcm_write returns -EPIPE on an underrun, so it is counted (out_write restarts) */
	out->pcm = pcm_open(CARD, DEVICE, PCM_OUT | PCM_MONOTONIC | PCM_NORESTART, &cfg);
	if (!out->pcm || !pcm_is_ready(out->pcm)) {
		ALOGE("pcm_open out: %s", out->pcm ? pcm_get_error(out->pcm) : "no memory");
		if (out->pcm)
			pcm_close(out->pcm);
		out->pcm = NULL;
		return -ENODEV;
	}
	out->opens++;
	ALOGI("output open #%u: start_threshold %u stop_threshold %u (0 = tinyalsa default)", out->opens,
	      out->start_threshold, out->stop_threshold);
	out->standby = 0;
	return 0;
}

static ssize_t out_write(struct audio_stream_out *stream, const void *buffer, size_t bytes)
{
	struct hero_out *out = (struct hero_out *)stream;
	struct hero_dev *dev = out->dev;
	int rc = 0;

	/* the route first (dev before out), so the first period plays on the right endpoint */
	pthread_mutex_lock(&dev->lock);
	pthread_mutex_lock(&out->lock);
	if (out->standby) {
		dev->st.out_devices = out_bits(out->devices);
		apply_route(dev, "output start");
		if (dev->mixer)
			hm_set_pcm_volume(dev->mixer, dev->pcm_volume);
		rc = out_open_pcm(out);
	}
	pthread_mutex_unlock(&dev->lock);
	if (rc == 0) {
		rc = pcm_write(out->pcm, buffer, bytes);
		if (rc == -EPIPE) {	/* underrun: count it, then restart (prepare + write) */
			if (out->underruns++ < 20)
				ALOGW("underrun %u", out->underruns);
			rc = pcm_write(out->pcm, buffer, bytes);
		}
		if (rc) {
			if (out->write_errors++ < 20)
				ALOGE("pcm_write %zu bytes: %s", bytes, pcm_get_error(out->pcm));
			out_close_pcm(out);
		}
	}
	if (rc == 0)
		out->frames += bytes / 4;
	pthread_mutex_unlock(&out->lock);
	if (rc)	/* keep AudioFlinger's pace: as if the buffer had played */
		usleep(bytes * 1000000ULL / 4 / OUT_RATE);
	return bytes;
}

static int out_get_render_position(const struct audio_stream_out *s __unused, uint32_t *f __unused) { return -EINVAL; }
static int out_add_effect(const struct audio_stream *s __unused, effect_handle_t e __unused) { return 0; }
static int out_remove_effect(const struct audio_stream *s __unused, effect_handle_t e __unused) { return 0; }
static int out_get_next_write_timestamp(const struct audio_stream_out *s __unused, int64_t *t __unused) { return -EINVAL; }

static int out_get_presentation_position(const struct audio_stream_out *stream, uint64_t *frames,
					 struct timespec *timestamp)
{
	struct hero_out *out = (struct hero_out *)stream;
	unsigned int avail;
	int rc = -ENODATA;

	if (!property_get_bool("hero.audio.tstamp", true))	/* A/B: without SYNC_PTR timestamp calls */
		return -ENODATA;
	pthread_mutex_lock(&out->lock);
	if (out->pcm && pcm_get_htimestamp(out->pcm, &avail, timestamp) == 0) {
		uint64_t queued = (uint64_t)OUT_PERIOD_FRAMES * out->periods - avail;
		if (out->frames >= queued) {
			*frames = out->frames - queued;
			rc = 0;
		}
	}
	pthread_mutex_unlock(&out->lock);
	return rc;
}

/* ---- input ---- */

static int in_rate_ok(unsigned r)
{
	switch (r) {
	case 8000: case 11025: case 16000: case 22050: case 32000: case 44100: case 48000:
		return 1;
	}
	return 0;
}

static size_t in_period_frames(unsigned rate, unsigned ch)
{
	size_t f = rate / 25;			/* 40 ms */
	size_t min = 512 / (2 * ch);		/* the card's period_bytes_min */
	if (f < min)
		f = min;
	return (f + 15) & ~15;
}

static uint32_t in_get_sample_rate(const struct audio_stream *s) { return ((const struct hero_in *)s)->rate; }
static int in_set_sample_rate(struct audio_stream *s __unused, uint32_t r __unused) { return -ENOSYS; }
static size_t in_get_buffer_size(const struct audio_stream *s)
{
	const struct hero_in *in = (const struct hero_in *)s;
	return in_period_frames(in->rate, in->channels) * in->channels * 2;
}
static audio_channel_mask_t in_get_channels(const struct audio_stream *s)
{
	return ((const struct hero_in *)s)->channels == 2 ? AUDIO_CHANNEL_IN_STEREO : AUDIO_CHANNEL_IN_MONO;
}
static audio_format_t in_get_format(const struct audio_stream *s __unused) { return AUDIO_FORMAT_PCM_16_BIT; }
static int in_set_format(struct audio_stream *s __unused, audio_format_t f __unused) { return -ENOSYS; }

static int in_standby(struct audio_stream *stream)
{
	struct hero_in *in = (struct hero_in *)stream;
	struct hero_dev *dev = in->dev;

	pthread_mutex_lock(&dev->lock);
	pthread_mutex_lock(&in->lock);
	if (!in->standby) {
		if (in->pcm)
			pcm_close(in->pcm);
		in->pcm = NULL;
		in->standby = 1;
		dev->st.in_device = HAP_IN_NONE;
		apply_route(dev, "input stop");
	}
	pthread_mutex_unlock(&in->lock);
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
	const struct hero_in *in = (const struct hero_in *)stream;
	dprintf(fd, "  hero in: device %#x rate %u ch %u standby %d opens %u read_errors %u frames %" PRIu64 "\n",
		in->device, in->rate, in->channels, in->standby, in->opens, in->read_errors, in->frames);
	return 0;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
	struct hero_in *in = (struct hero_in *)stream;
	struct hero_dev *dev = in->dev;
	struct str_parms *p = str_parms_create_str(kvpairs);
	int val;

	if (!p)
		return -ENOMEM;
	if (str_parms_get_int(p, AUDIO_PARAMETER_STREAM_ROUTING, &val) >= 0 && val != 0) {
		pthread_mutex_lock(&dev->lock);
		pthread_mutex_lock(&in->lock);
		in->device = val;
		if (!in->standby) {
			dev->st.in_device = in_bits(val);
			apply_route(dev, "input");
		}
		pthread_mutex_unlock(&in->lock);
		pthread_mutex_unlock(&dev->lock);
	}
	str_parms_destroy(p);
	return 0;
}

static char *in_get_parameters(const struct audio_stream *s __unused, const char *k __unused) { return strdup(""); }
static int in_set_gain(struct audio_stream_in *s __unused, float g __unused) { return 0; }
static uint32_t in_get_input_frames_lost(struct audio_stream_in *s __unused) { return 0; }

static ssize_t in_read(struct audio_stream_in *stream, void *buffer, size_t bytes)
{
	struct hero_in *in = (struct hero_in *)stream;
	struct hero_dev *dev = in->dev;
	int rc = 0;

	pthread_mutex_lock(&dev->lock);
	pthread_mutex_lock(&in->lock);
	if (in->standby) {
		struct pcm_config cfg = {
			.channels = in->channels, .rate = in->rate,
			.period_size = in_period_frames(in->rate, in->channels), .period_count = IN_PERIODS,
			.format = PCM_FORMAT_S16_LE,
		};
		dev->st.in_device = in_bits(in->device);
		apply_route(dev, "input start");
		in->pcm = pcm_open(CARD, DEVICE, PCM_IN, &cfg);
		if (!in->pcm || !pcm_is_ready(in->pcm)) {
			ALOGE("pcm_open in (%u Hz, %u ch): %s", in->rate, in->channels,
			      in->pcm ? pcm_get_error(in->pcm) : "no memory");
			if (in->pcm)
				pcm_close(in->pcm);
			in->pcm = NULL;
			rc = -ENODEV;
		} else {
			in->standby = 0;
			in->opens++;
		}
	}
	pthread_mutex_unlock(&dev->lock);
	if (rc == 0) {
		rc = pcm_read(in->pcm, buffer, bytes);
		if (rc) {
			if (in->read_errors++ < 20)
				ALOGE("pcm_read %zu bytes: %s", bytes, pcm_get_error(in->pcm));
			pcm_close(in->pcm);
			in->pcm = NULL;
			in->standby = 1;
		} else {
			in->frames += bytes / (2 * in->channels);
		}
	}
	pthread_mutex_unlock(&in->lock);
	if (rc) {	/* silence at the stream's pace */
		memset(buffer, 0, bytes);
		usleep(bytes * 1000000ULL / (2 * in->channels) / in->rate);
	}
	return bytes;
}

static int in_add_effect(const struct audio_stream *s __unused, effect_handle_t e __unused) { return 0; }
static int in_remove_effect(const struct audio_stream *s __unused, effect_handle_t e __unused) { return 0; }

/* ---- device ---- */

static int adev_open_output_stream(struct audio_hw_device *hw, audio_io_handle_t handle __unused,
				   audio_devices_t devices, audio_output_flags_t flags __unused,
				   struct audio_config *config, struct audio_stream_out **stream_out,
				   const char *address __unused)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	struct hero_out *out;

	*stream_out = NULL;
	if (dev->out)
		return -ENOSYS;		/* one output: the primary */
	if ((config->sample_rate && config->sample_rate != OUT_RATE) ||
	    (config->channel_mask && config->channel_mask != AUDIO_CHANNEL_OUT_STEREO) ||
	    (config->format && config->format != AUDIO_FORMAT_PCM_16_BIT)) {
		config->sample_rate = OUT_RATE;
		config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
		config->format = AUDIO_FORMAT_PCM_16_BIT;
		return -EINVAL;
	}
	out = calloc(1, sizeof(*out));
	if (!out)
		return -ENOMEM;
	out->stream.common.get_sample_rate = out_get_sample_rate;
	out->stream.common.set_sample_rate = out_set_sample_rate;
	out->stream.common.get_buffer_size = out_get_buffer_size;
	out->stream.common.get_channels = out_get_channels;
	out->stream.common.get_format = out_get_format;
	out->stream.common.set_format = out_set_format;
	out->stream.common.standby = out_standby;
	out->stream.common.dump = out_dump;
	out->stream.common.set_parameters = out_set_parameters;
	out->stream.common.get_parameters = out_get_parameters;
	out->stream.common.add_audio_effect = out_add_effect;
	out->stream.common.remove_audio_effect = out_remove_effect;
	out->stream.get_latency = out_get_latency;
	out->stream.set_volume = out_set_volume;
	out->stream.write = out_write;
	out->stream.get_render_position = out_get_render_position;
	out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
	out->stream.get_presentation_position = out_get_presentation_position;
	pthread_mutex_init(&out->lock, NULL);
	out->dev = dev;
	out->standby = 1;
	out->periods = property_get_int32("hero.audio.out_periods", OUT_PERIODS);
	if (out->periods < 2 || out->periods > 16)
		out->periods = OUT_PERIODS;
	out->devices = devices ? devices : AUDIO_DEVICE_OUT_SPEAKER;
	config->sample_rate = OUT_RATE;
	config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
	config->format = AUDIO_FORMAT_PCM_16_BIT;
	pthread_mutex_lock(&dev->lock);
	dev->out = out;
	pthread_mutex_unlock(&dev->lock);
	*stream_out = &out->stream;
	ALOGI("output stream: %u Hz stereo, %u x %u frames, devices %#x", OUT_RATE, out->periods, OUT_PERIOD_FRAMES,
	      out->devices);
	return 0;
}

static void adev_close_output_stream(struct audio_hw_device *hw, struct audio_stream_out *stream)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	struct hero_out *out = (struct hero_out *)stream;

	out_standby(&stream->common);
	pthread_mutex_lock(&dev->lock);
	if (dev->out == out)
		dev->out = NULL;
	pthread_mutex_unlock(&dev->lock);
	pthread_mutex_destroy(&out->lock);
	free(out);
}

static int adev_set_parameters(struct audio_hw_device *hw __unused, const char *kvpairs)
{
	ALOGV("set_parameters %s", kvpairs);
	return 0;
}

static char *adev_get_parameters(const struct audio_hw_device *hw __unused, const char *k __unused) { return strdup(""); }
static int adev_init_check(const struct audio_hw_device *hw)
{
	return ((const struct hero_dev *)hw)->mixer ? 0 : -ENODEV;
}

static int adev_set_voice_volume(struct audio_hw_device *hw, float volume)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	pthread_mutex_lock(&dev->lock);
	if (dev->mixer)
		hm_set_voice_volume(dev->mixer, hap_voice_volume(volume));
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

static int adev_set_master_volume(struct audio_hw_device *hw __unused, float v __unused) { return -ENOSYS; }
static int adev_get_master_volume(struct audio_hw_device *hw __unused, float *v __unused) { return -ENOSYS; }
static int adev_set_master_mute(struct audio_hw_device *hw __unused, bool m __unused) { return -ENOSYS; }
static int adev_get_master_mute(struct audio_hw_device *hw __unused, bool *m __unused) { return -ENOSYS; }

static int adev_set_mode(struct audio_hw_device *hw, audio_mode_t mode)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	enum hap_mode m = mode == AUDIO_MODE_IN_CALL ? HAP_MODE_IN_CALL :
			  mode == AUDIO_MODE_RINGTONE ? HAP_MODE_RINGTONE :
			  mode == AUDIO_MODE_IN_COMMUNICATION ? HAP_MODE_IN_COMMUNICATION : HAP_MODE_NORMAL;
	pthread_mutex_lock(&dev->lock);
	if (dev->st.mode != m) {
		dev->st.mode = m;
		apply_route(dev, "mode");
	}
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *hw, bool state)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	pthread_mutex_lock(&dev->lock);
	dev->st.mic_mute = state;
	apply_route(dev, "mic mute");
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *hw, bool *state)
{
	*state = ((const struct hero_dev *)hw)->st.mic_mute;
	return 0;
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *hw __unused,
					 const struct audio_config *config)
{
	unsigned ch = audio_channel_count_from_in_mask(config->channel_mask);
	if (!in_rate_ok(config->sample_rate) || ch < 1 || ch > 2 || config->format != AUDIO_FORMAT_PCM_16_BIT)
		return 0;
	return in_period_frames(config->sample_rate, ch) * ch * 2;
}

static int adev_open_input_stream(struct audio_hw_device *hw, audio_io_handle_t handle __unused,
				  audio_devices_t devices, struct audio_config *config,
				  struct audio_stream_in **stream_in, audio_input_flags_t flags __unused,
				  const char *address __unused, audio_source_t source __unused)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	struct hero_in *in;
	unsigned ch = audio_channel_count_from_in_mask(config->channel_mask);

	*stream_in = NULL;
	if (!in_rate_ok(config->sample_rate) || ch < 1 || ch > 2 || config->format != AUDIO_FORMAT_PCM_16_BIT) {
		config->sample_rate = in_rate_ok(config->sample_rate) ? config->sample_rate : 16000;
		config->channel_mask = AUDIO_CHANNEL_IN_MONO;
		config->format = AUDIO_FORMAT_PCM_16_BIT;
		return -EINVAL;
	}
	if (dev->in)
		return -ENOSYS;		/* one capture at a time (one AUDREC session on the DSP) */
	in = calloc(1, sizeof(*in));
	if (!in)
		return -ENOMEM;
	in->stream.common.get_sample_rate = in_get_sample_rate;
	in->stream.common.set_sample_rate = in_set_sample_rate;
	in->stream.common.get_buffer_size = in_get_buffer_size;
	in->stream.common.get_channels = in_get_channels;
	in->stream.common.get_format = in_get_format;
	in->stream.common.set_format = in_set_format;
	in->stream.common.standby = in_standby;
	in->stream.common.dump = in_dump;
	in->stream.common.set_parameters = in_set_parameters;
	in->stream.common.get_parameters = in_get_parameters;
	in->stream.common.add_audio_effect = in_add_effect;
	in->stream.common.remove_audio_effect = in_remove_effect;
	in->stream.set_gain = in_set_gain;
	in->stream.read = in_read;
	in->stream.get_input_frames_lost = in_get_input_frames_lost;
	pthread_mutex_init(&in->lock, NULL);
	in->dev = dev;
	in->standby = 1;
	in->rate = config->sample_rate;
	in->channels = ch;
	in->device = devices;
	pthread_mutex_lock(&dev->lock);
	dev->in = in;
	pthread_mutex_unlock(&dev->lock);
	*stream_in = &in->stream;
	ALOGI("input stream: %u Hz, %u ch, device %#x", in->rate, in->channels, devices);
	return 0;
}

static void adev_close_input_stream(struct audio_hw_device *hw, struct audio_stream_in *stream)
{
	struct hero_dev *dev = (struct hero_dev *)hw;
	struct hero_in *in = (struct hero_in *)stream;

	in_standby(&stream->common);
	pthread_mutex_lock(&dev->lock);
	if (dev->in == in)
		dev->in = NULL;
	pthread_mutex_unlock(&dev->lock);
	pthread_mutex_destroy(&in->lock);
	free(in);
}

static int adev_dump(const audio_hw_device_t *hw, int fd)
{
	const struct hero_dev *dev = (const struct hero_dev *)hw;
	dprintf(fd, "hero audio: mixer %s, out %#x in %#x mode %s mic_mute %d pcm_volume %d\n",
		dev->mixer ? "ok" : "MISSING", dev->st.out_devices, dev->st.in_device, hap_mode_name(dev->st.mode),
		dev->st.mic_mute, dev->pcm_volume);
	return 0;
}

static int adev_close(hw_device_t *device)
{
	struct hero_dev *dev = (struct hero_dev *)device;
	if (dev->mixer)
		hm_close(dev->mixer);
	pthread_mutex_destroy(&dev->lock);
	free(dev);
	return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
	struct hero_dev *dev;

	if (strcmp(name, AUDIO_HARDWARE_INTERFACE))
		return -EINVAL;
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return -ENOMEM;
	dev->hw.common.tag = HARDWARE_DEVICE_TAG;
	dev->hw.common.version = AUDIO_DEVICE_API_VERSION_2_0;	/* routing via set_parameters, no patches */
	dev->hw.common.module = (struct hw_module_t *)module;
	dev->hw.common.close = adev_close;
	dev->hw.init_check = adev_init_check;
	dev->hw.set_voice_volume = adev_set_voice_volume;
	dev->hw.set_master_volume = adev_set_master_volume;
	dev->hw.get_master_volume = adev_get_master_volume;
	dev->hw.set_master_mute = adev_set_master_mute;
	dev->hw.get_master_mute = adev_get_master_mute;
	dev->hw.set_mode = adev_set_mode;
	dev->hw.set_mic_mute = adev_set_mic_mute;
	dev->hw.get_mic_mute = adev_get_mic_mute;
	dev->hw.set_parameters = adev_set_parameters;
	dev->hw.get_parameters = adev_get_parameters;
	dev->hw.get_input_buffer_size = adev_get_input_buffer_size;
	dev->hw.open_output_stream = adev_open_output_stream;
	dev->hw.close_output_stream = adev_close_output_stream;
	dev->hw.open_input_stream = adev_open_input_stream;
	dev->hw.close_input_stream = adev_close_input_stream;
	dev->hw.dump = adev_dump;
	pthread_mutex_init(&dev->lock, NULL);
	dev->st.out_devices = HAP_OUT_SPEAKER;
	dev->st.in_device = HAP_IN_NONE;
	dev->st.mode = HAP_MODE_NORMAL;
	dev->pcm_volume = property_get_int32("ro.hero.audio.pcm_volume", HAP_PCM_VOLUME_UNITY);
	dev->mixer = hm_open(CARD);
	if (!dev->mixer) {
		ALOGE("no MSM7K card %d (msm7k_audio.enable=1 on the cmdline?): audio disabled", CARD);
	} else {
		pthread_mutex_lock(&dev->lock);
		apply_route(dev, "open");
		hm_set_pcm_volume(dev->mixer, dev->pcm_volume);
		pthread_mutex_unlock(&dev->lock);
	}
	*device = &dev->hw.common;
	return 0;
}

static struct hw_module_methods_t hal_module_methods = {
	.open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = AUDIO_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = AUDIO_HARDWARE_MODULE_ID,
		.name = "HTC Hero audio HAL (MSM7K ADSP card, tinyalsa)",
		.author = "hero-art (from htc-hero M12)",
		.methods = &hal_module_methods,
	},
};
