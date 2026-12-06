// The real Apple Music chain, played end to end on this machine: the real
// guest daemon (qemu, warm session, Apple's own servers) signs the dispatch,
// decrypts every sample over the loopback door, and the player's own
// producer + buffered ALAC decoder turn it into PCM. No mocks anywhere.
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/amplocal.h"
#include "src/system/decode/decode.h"
#include "src/system/core/config.h"
#include "src/system/net/http.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);

	// A previous run's daemon outlives the harness (setsid, no pdeathsig) and
	// keeps port 10020: clear the field before this one takes it.
	int dk = system("pkill -f ampdaemon-auth >/dev/null 2>&1");
	(void)dk;
	sleep(1);

	char ini[128];
	snprintf(ini, sizeof(ini), "/tmp/ampplay-host.ini");
	unlink(ini);
	(void)config_init(ini);
	config_set_int("applemusic", "translate", 1);
	// Overridable: AMP_HOST_TREE (the guest tree on this host),
	// AMP_HOST_QUALITY (2 = Lossless, 3 = Hi-Res), AMP_HOST_ADAM (the track).
	config_set("applemusic", "translate_root",
			   getenv("AMP_HOST_TREE") ? getenv("AMP_HOST_TREE") : "/tmp/guest-host/.ampguest");
	config_set_int("applemusic", "decrypt_port", 10020);
	config_set_int("applemusic", "quality",
				   getenv("AMP_HOST_QUALITY") ? atoi(getenv("AMP_HOST_QUALITY")) : 2);
	config_set("applemusic", "storefront", "jp");
	// The play report is refused by the feed today and the refusal aborts the
	// daemon: AMP_HOST_REPORT=0 keeps the daemon alive across track ends.
	config_set_int("applemusic", "report_playback",
				   getenv("AMP_HOST_REPORT") ? atoi(getenv("AMP_HOST_REPORT")) : 1);
	config_set_int("applemusic", "translate_debug", 0); // no -strace: speed

	ampapi_song_t track = {0};
	snprintf(track.id, sizeof(track.id), "%s",
			 getenv("AMP_HOST_ADAM") ? getenv("AMP_HOST_ADAM") : "1624611021"); // 24/96
	snprintf(track.title, sizeof(track.title), "Wasureji no Kotonoha");
	snprintf(track.artist, sizeof(track.artist), "Test");
	snprintf(track.album, sizeof(track.album), "Test Album");
	track.duration_ms = 235918;

	char paths[1][AMP_PATH_MAX], error[512] = "";
	const char *pointers[1];
	int queued = 0, selected = 0;
	if (!ampstream_queue(&track, 1, 0, paths, pointers, &queued, &selected, error,
						sizeof(error))) {
		fprintf(stderr, "queue failed: %s\n", error);
		return 1;
	}
	printf("queued: %s\n", paths[0]);

	ampstream_prepare(paths[0], sizeof(paths[0]));
	decoder_t *dec = decoder_open(paths[0], decode_detect_format(paths[0]));
	if (!dec) {
		char why[192];
		ampstream_take_error(why, sizeof(why));
		fprintf(stderr, "decoder_open failed: %s\n", why[0] ? why : "(no error)");
		return 1;
	}
	printf("codec=%s rate=%d ch=%d bits=%d\n", decoder_codec_name(dec),
		   decoder_sample_rate(dec), decoder_channels(dec), decoder_source_bits(dec));

	FILE *out = fopen("/tmp/ampplay-host.pcm", "wb");
	assert(out);
	short pcm[4096 * 2];
	unsigned long long frames = 0, last = 0;
	double sumsq = 0, delta = 0;
	long long prev = 0, prev_prev = 0;
	for (;;) {
		if (!decoder_wait_buffered(dec, NULL)) {
			break;
		}
		uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
		if (!got) {
			break;
		}
		fwrite(pcm, sizeof(short), (size_t)got * 2, out);
		for (uint64_t i = 0; i < got * 2; i++) {
			sumsq += (double)pcm[i] * pcm[i];
			if (frames + i / 2 > 0) {
				delta += fabs((double)pcm[i] - (i % 2 ? prev : prev_prev));
			}
			if (i % 2) {
				prev_prev = prev;
			}
			prev = pcm[i];
		}
		frames += got;
		if (frames - last >= 96000ULL * 10) {
			printf("  ... %llu frames (%.1f s)\n", frames, frames / 96000.0);
			last = frames;
		}
	}
	fclose(out);
	char why[192];
	bool failed = decoder_buffered_failed(dec);
	ampstream_take_error(why, sizeof(why));
	printf("done: %llu frames = %.3f s, failed=%d err=%s\n", frames, frames / 96000.0,
		   failed, why);
	printf("audio: rms=%.0f (full scale 32767), mean |delta|=%.1f\n",
		   sqrt(sumsq / (frames * 2 + 1)), delta / (frames * 2));
	decoder_close(dec);
	ampstream_reset();
	amplocal_shutdown();
	return failed ? 1 : 0;
}
