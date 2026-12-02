/* hero_audio_mixer.h - apply hero_audio_policy decisions to the MSM7K ALSA card via tinyalsa (M12).
 * Plain C (tinyalsa only); usable from any HAL generation or a test tool. */
#ifndef HERO_AUDIO_MIXER_H
#define HERO_AUDIO_MIXER_H
#include "hero_audio_policy.h"
#ifdef __cplusplus
extern "C" {
#endif
struct hero_mixer;
struct hero_mixer *hm_open(unsigned card);
void hm_close(struct hero_mixer *m);
/* returns 0, or -errno; only touches controls whose value changes */
int hm_apply_route(struct hero_mixer *m, const struct hap_route *r);
int hm_set_voice_volume(struct hero_mixer *m, int level);
int hm_set_pcm_volume(struct hero_mixer *m, int q13);
#ifdef __cplusplus
}
#endif
#endif
