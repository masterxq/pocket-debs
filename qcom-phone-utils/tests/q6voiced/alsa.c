/* SPDX-License-Identifier: MIT */
/* Stands in for ALSA (LD_PRELOAD): prints what is opened and closed, and fails to open while the file $ALSA_BROKEN is there. */
#include <alsa/asoundlib.h>
#include <stdio.h>
#include <unistd.h>

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream, int mode)
{
	if (!access(getenv("ALSA_BROKEN"), F_OK))
		return -16;
	*pcm = (void *)(stream == SND_PCM_STREAM_CAPTURE ? "tx" : "rx");
	printf("TEST open %s %s\n", (char *)*pcm, name);
	fflush(stdout);
	return 0;
}

int snd_pcm_close(snd_pcm_t *pcm)
{
	printf("TEST close %s\n", (char *)pcm);
	fflush(stdout);
	return 0;
}

int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t **params)
{
	*params = malloc(8);
	return 0;
}

int snd_pcm_sw_params_get_boundary(const snd_pcm_sw_params_t *params, snd_pcm_uframes_t *boundary)
{
	*boundary = 1 << 30;
	return 0;
}

size_t snd_pcm_sw_params_sizeof(void) { return 64; }
int snd_pcm_set_params(snd_pcm_t *pcm, snd_pcm_format_t format, snd_pcm_access_t access, unsigned int channels, unsigned int rate,
		       int soft_resample, unsigned int latency) { return 0; }
int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) { return 0; }
int snd_pcm_sw_params_set_stop_threshold(snd_pcm_t *pcm, snd_pcm_sw_params_t *params, snd_pcm_uframes_t v) { return 0; }
int snd_pcm_sw_params_set_silence_threshold(snd_pcm_t *pcm, snd_pcm_sw_params_t *params, snd_pcm_uframes_t v) { return 0; }
int snd_pcm_sw_params_set_silence_size(snd_pcm_t *pcm, snd_pcm_sw_params_t *params, snd_pcm_uframes_t v) { return 0; }
int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) { return 0; }
int snd_pcm_start(snd_pcm_t *pcm) { return 0; }
int snd_pcm_prepare(snd_pcm_t *pcm) { return 0; }
