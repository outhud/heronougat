/* hero_audio_policy.c - see hero_audio_policy.h */
#include "hero_audio_policy.h"

static const char *out_route(unsigned out)
{
	if (out & HAP_OUT_BT_SCO)
		return HAP_EP_BT;
	if ((out & (HAP_OUT_HEADSET | HAP_OUT_HEADPHONE)) && (out & HAP_OUT_SPEAKER))
		return HAP_EP_HEADSET_SPEAKER;	/* ringtones/alarms with a headset in */
	/* hero-art D92: headphones (no mic) use "Headset" too: AMSS "Headset No Mic" (id 8) plays nothing on the Hero
	 * and was dropped from the 7.3 DT (htc-hero A2, ba44d08) */
	if (out & HAP_OUT_HEADPHONE)
		return HAP_EP_HEADSET;
	if (out & HAP_OUT_HEADSET)
		return HAP_EP_HEADSET;
	if (out & HAP_OUT_SPEAKER)
		return HAP_EP_SPEAKER;
	return HAP_EP_HANDSET;		/* earpiece, or nothing asked */
}

void hap_route(const struct hap_state *s, struct hap_route *r)
{
	/* An active input decides the device pair (SND devices are RX+TX pairs): the headset mic
	 * forces a headset endpoint, the handset mic follows the output (speakerphone or handset). */
	if (s->in_device & HAP_IN_BT_SCO)
		r->endpoint = HAP_EP_BT;
	else if (s->in_device & HAP_IN_HEADSET_MIC)
		r->endpoint = (s->out_devices & HAP_OUT_SPEAKER) && (s->out_devices & HAP_OUT_HEADSET)
			      ? HAP_EP_HEADSET_SPEAKER : HAP_EP_HEADSET;
	else if (s->in_device & HAP_IN_MIC)
		r->endpoint = (s->out_devices & HAP_OUT_SPEAKER) ? HAP_EP_SPEAKER :
			      (s->out_devices & (HAP_OUT_HEADSET | HAP_OUT_HEADPHONE)) ? out_route(s->out_devices)
			      : (s->mode == HAP_MODE_IN_CALL ? HAP_EP_HANDSET : HAP_EP_SPEAKER);
	else
		r->endpoint = out_route(s->out_devices);
	/* SND ear_mute/mic_mute act on the voice-call paths only (12b b2: media playback and AUDREC
	 * recording keep running when set; 12d g3: capture level -27.1/-27.2/-27.2 dBFS with the
	 * uplink mute off/on/off). Downlink muted outside a call as stock does; the uplink mute
	 * follows the user's mic mute in a call only. */
	r->voice_rx_mute = s->mode != HAP_MODE_IN_CALL;
	r->voice_tx_mute = s->mode == HAP_MODE_IN_CALL && s->mic_mute;
}

int hap_voice_volume(float v)
{
	if (v < 0.0f)
		v = 0.0f;
	if (v > 1.0f)
		v = 1.0f;
	return (int)(v * HAP_VOICE_VOLUME_MAX + 0.5f);
}

const char *hap_mode_name(enum hap_mode m)
{
	switch (m) {
	case HAP_MODE_NORMAL: return "normal";
	case HAP_MODE_RINGTONE: return "ringtone";
	case HAP_MODE_IN_CALL: return "in_call";
	case HAP_MODE_IN_COMMUNICATION: return "in_communication";
	}
	return "?";
}
