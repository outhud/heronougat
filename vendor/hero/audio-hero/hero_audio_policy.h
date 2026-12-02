/* hero_audio_policy.h - HTC Hero audio routing and volume policy (M12; copied from htc-hero gb/device/htc/hero/libaudio
 * for hero-art's 7.1 HAL, D92).
 *
 * Plain C, no Android headers: which modem SND endpoint (ALSA "Audio Route" item) to use for a
 * set of active outputs/inputs, call mode and mic mute, and how to map volumes onto the card's
 * controls. The same rules can back a later Android audio HAL (audio_hw.c) or be written out as
 * an ALSA UCM profile (verbs HiFi/VoiceCall, devices Speaker/Earpiece/Headset/Headphones).
 * The routing rules follow the AOSP msm7k libaudio (hardware/msm7k/libaudio doRouting()),
 * which is what the stock HTC libaudio does on this phone (12-0).
 */
#ifndef HERO_AUDIO_POLICY_H
#define HERO_AUDIO_POLICY_H

#ifdef __cplusplus
extern "C" {
#endif

/* outputs (bitmask) */
#define HAP_OUT_EARPIECE	0x01
#define HAP_OUT_SPEAKER		0x02
#define HAP_OUT_HEADSET		0x04	/* wired, with microphone */
#define HAP_OUT_HEADPHONE	0x08	/* wired, no microphone */
#define HAP_OUT_BT_SCO		0x10
/* inputs (one at a time) */
#define HAP_IN_NONE		0
#define HAP_IN_MIC		0x01	/* handset microphone */
#define HAP_IN_HEADSET_MIC	0x02
#define HAP_IN_BT_SCO		0x04

enum hap_mode { HAP_MODE_NORMAL, HAP_MODE_RINGTONE, HAP_MODE_IN_CALL, HAP_MODE_IN_COMMUNICATION };

struct hap_state {
	unsigned out_devices;	/* HAP_OUT_* of the active output */
	unsigned in_device;	/* HAP_IN_* of the active input, HAP_IN_NONE if none */
	enum hap_mode mode;
	int mic_mute;		/* user mute (only applies to the voice-call uplink) */
};

struct hap_route {
	const char *endpoint;	/* "Audio Route" enum text (card endpoint table) */
	int voice_rx_mute;	/* SND ear_mute: the voice-call downlink */
	int voice_tx_mute;	/* SND mic_mute: the voice-call uplink */
};

/* ALSA control names on the MSM7K card (port-3.4/m12/4001) */
#define HAP_CTL_ROUTE		"Audio Route"
#define HAP_CTL_VOICE_VOLUME	"Voice Volume"
#define HAP_CTL_VOICE_RX	"Voice Playback Switch"
#define HAP_CTL_VOICE_TX	"Voice Capture Switch"
#define HAP_CTL_PCM_VOLUME	"PCM Playback Volume"
#define HAP_VOICE_VOLUME_MAX	5	/* AMSS SND levels 0..5 (stock `snd` tool, msm7k libaudio) */
#define HAP_PCM_VOLUME_UNITY	8192	/* AUDPP Q13 gain */

/* endpoints (must match board-hero-audio.c) */
#define HAP_EP_HANDSET		"Handset"
#define HAP_EP_SPEAKER		"Speaker"
#define HAP_EP_HEADSET		"Headset"
#define HAP_EP_HEADSET_NO_MIC	"Headset No Mic"
#define HAP_EP_HEADSET_SPEAKER	"Headset+Speaker"
#define HAP_EP_BT		"Bluetooth"

void hap_route(const struct hap_state *s, struct hap_route *r);
/* voice (in-call) volume 0.0..1.0 -> "Voice Volume" level (msm7k: lrint(v * 5)) */
int hap_voice_volume(float v);
/* name of a route decision, for logs */
const char *hap_mode_name(enum hap_mode m);

#ifdef __cplusplus
}
#endif
#endif
