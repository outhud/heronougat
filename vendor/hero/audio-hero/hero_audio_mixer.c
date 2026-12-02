/* hero_audio_mixer.c - see hero_audio_mixer.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <tinyalsa/asoundlib.h>
#include "hero_audio_mixer.h"

struct hero_mixer {
	struct mixer *mixer;
	char route[32];
	int rx_mute, tx_mute, voice_volume, pcm_volume;
};

struct hero_mixer *hm_open(unsigned card)
{
	struct hero_mixer *m = calloc(1, sizeof(*m));
	if (!m)
		return NULL;
	m->mixer = mixer_open(card);
	if (!m->mixer) {
		free(m);
		return NULL;
	}
	m->rx_mute = m->tx_mute = m->voice_volume = m->pcm_volume = -1;
	return m;
}

void hm_close(struct hero_mixer *m)
{
	if (!m)
		return;
	mixer_close(m->mixer);
	free(m);
}

static struct mixer_ctl *ctl(struct hero_mixer *m, const char *name)
{
	return mixer_get_ctl_by_name(m->mixer, name);
}

int hm_apply_route(struct hero_mixer *m, const struct hap_route *r)
{
	struct mixer_ctl *c;
	int rc = 0;

	/* mutes first, then the device (each SND_SET_DEVICE carries all three) */
	if (r->voice_rx_mute != m->rx_mute && (c = ctl(m, HAP_CTL_VOICE_RX))) {
		if (mixer_ctl_set_value(c, 0, !r->voice_rx_mute) == 0)
			m->rx_mute = r->voice_rx_mute;
		else
			rc = -EIO;
	}
	if (r->voice_tx_mute != m->tx_mute && (c = ctl(m, HAP_CTL_VOICE_TX))) {
		if (mixer_ctl_set_value(c, 0, !r->voice_tx_mute) == 0)
			m->tx_mute = r->voice_tx_mute;
		else
			rc = -EIO;
	}
	if (strcmp(r->endpoint, m->route) && (c = ctl(m, HAP_CTL_ROUTE))) {
		if (mixer_ctl_set_enum_by_string(c, r->endpoint) == 0) {
			strncpy(m->route, r->endpoint, sizeof(m->route) - 1);
		} else {
			rc = -EIO;
		}
	}
	return rc;
}

int hm_set_voice_volume(struct hero_mixer *m, int level)
{
	struct mixer_ctl *c = ctl(m, HAP_CTL_VOICE_VOLUME);
	if (!c)
		return -ENODEV;
	if (level == m->voice_volume)
		return 0;
	if (mixer_ctl_set_value(c, 0, level))
		return -EIO;
	m->voice_volume = level;
	return 0;
}

int hm_set_pcm_volume(struct hero_mixer *m, int q13)
{
	struct mixer_ctl *c = ctl(m, HAP_CTL_PCM_VOLUME);
	if (!c)
		return -ENODEV;
	if (q13 == m->pcm_volume)
		return 0;
	if (mixer_ctl_set_value(c, 0, q13))
		return -EIO;
	m->pcm_volume = q13;
	return 0;
}
