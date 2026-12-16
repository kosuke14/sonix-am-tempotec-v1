#include "jocdec.h"

#include <stdlib.h>
#include <string.h>

#ifdef SONIX_HAVE_OPENJOC

#include "openjoc.h"

// The device has glibc 2.22; Rust's std asks for getrandom@GLIBC_2.25 on
// Linux. Syscall 4353 is getrandom on MIPS o32 and has been there since
// Linux 3.17, so the old libc's missing wrapper is the only gap. Binding our
// own definition to the new symbol name resolves the reference inside the
// executable and keeps the device's glibc out of it.
#if defined(__mips__) && !defined(HOST_BUILD)
#include <unistd.h>
#include <sys/syscall.h>
#ifndef SYS_getrandom
#define SYS_getrandom 4353
#endif
long getrandom(void *buf, size_t len, unsigned int flags) {
	return syscall(SYS_getrandom, buf, len, flags);
}
#endif

#define JOC_MAX_CHANNELS 64

struct jocdec {
	openjoc_decoder *dec;
	unsigned channels;
	int rate;
	float wl[JOC_MAX_CHANNELS];
	float wr[JOC_MAX_CHANNELS];
	short *queue; // interleaved stereo, frames * 2 shorts
	size_t frames;
	size_t cap;
	bool failed;
	bool drained;
	bool folded;
};

bool jocdec_available(void) { return true; }

bool joc_probe_au(const uint8_t *au, size_t len) {
	if (!au || len == 0) {
		return false;
	}
	openjoc_classifier *c = NULL;
	if (openjoc_classifier_create(&c) != OPENJOC_STATUS_OK || !c) {
		return false;
	}
	openjoc_classification cls = OPENJOC_CLASSIFICATION_UNKNOWN;
	openjoc_status st = openjoc_classifier_send_chunk(c, au, len, &cls);
	// The classifier emits a decision when the next AU boundary is seen; for
	// a single complete AU, finish() asks it to decide now.
	if (st == OPENJOC_STATUS_OK && cls == OPENJOC_CLASSIFICATION_UNKNOWN) {
		st = openjoc_classifier_finish(c, &cls);
	}
	openjoc_classifier_destroy(c);
	return st == OPENJOC_STATUS_OK && cls == OPENJOC_CLASSIFICATION_CONFIRMED_JOC;
}

// Maps one OpenJOC speaker label to the stereo pair. The bed keeps its Dolby
// proportions; top channels enter at -6 dB so height reaches the stereo mix
// without swamping the bed. LFE is left out, as in the ordinary downmix.
static void joc_channel_weights(const char *label, float *wl, float *wr) {
	*wl = 0.0f;
	*wr = 0.0f;
	if (!label) {
		*wl = *wr = 0.5f;
		return;
	}
	if (strcmp(label, "FL") == 0 || strcmp(label, "L") == 0) {
		*wl = 1.0f;
	} else if (strcmp(label, "FR") == 0 || strcmp(label, "R") == 0) {
		*wr = 1.0f;
	} else if (strcmp(label, "FC") == 0 || strcmp(label, "C") == 0) {
		*wl = *wr = 0.70710678f;
	} else if (strcmp(label, "LFE") == 0) {
		// excluded
	} else if (strcmp(label, "Ls") == 0 || strcmp(label, "SL") == 0 || strcmp(label, "BL") == 0 ||
			   strcmp(label, "Lb") == 0 || strcmp(label, "Lrs") == 0 || strcmp(label, "Lw") == 0) {
		*wl = 0.70710678f;
	} else if (strcmp(label, "Rs") == 0 || strcmp(label, "SR") == 0 || strcmp(label, "BR") == 0 ||
			   strcmp(label, "Rb") == 0 || strcmp(label, "Rrs") == 0 || strcmp(label, "Rw") == 0) {
		*wr = 0.70710678f;
	} else if (strcmp(label, "TFL") == 0 || strcmp(label, "TBL") == 0 || strcmp(label, "Ltf") == 0 ||
			   strcmp(label, "Ltm") == 0 || strcmp(label, "Ltr") == 0) {
		*wl = 0.5f;
	} else if (strcmp(label, "TFR") == 0 || strcmp(label, "TBR") == 0 || strcmp(label, "Rtf") == 0 ||
			   strcmp(label, "Rtm") == 0 || strcmp(label, "Rtr") == 0) {
		*wr = 0.5f;
	} else if (strcmp(label, "TFC") == 0 || strcmp(label, "TC") == 0) {
		*wl = *wr = 0.5f;
	} else if (strchr(label, 'L') || strchr(label, 'l')) {
		*wl = 0.5f;
	} else if (strchr(label, 'R') || strchr(label, 'r')) {
		*wr = 0.5f;
	} else {
		*wl = *wr = 0.5f;
	}
}

jocdec_t *jocdec_open(void) {
	// The X1600 is a single-core 1 GHz MIPS32r2. OpenJOC's f64 reference
	// transforms are too slow for realtime JOC playback there; its existing
	// single-precision TDAC/QMF paths are about 4x faster and match the
	// reference to f32 precision. Enable them before the first session is
	// created (each crate caches the setting in a OnceLock).
	setenv("OPENJOC_FAST_DSP", "1", 1);
	// Fold the 15 reconstruction rows into the device's two output channels in
	// the QMF domain, so only two QMF synthesis passes run per access unit.
	setenv("OPENJOC_STEREO_FOLD", "1", 1);
	openjoc_decoder_config cfg;
	if (openjoc_decoder_config_init_v1_7(&cfg) != OPENJOC_STATUS_OK) {
		return NULL;
	}
	// A virtual 5.1.4 speaker field captures the height objects too; the
	// device only has two speakers, so the result is folded down below.
	cfg.render_mode = OPENJOC_RENDER_SPEAKER;
	cfg.speaker_layout = "5.1.4";
	cfg.downmix = OPENJOC_DOWNMIX_AUTO;
	cfg.validation_profile = OPENJOC_VALIDATION_AUTO;
	// E-AC-3 dialnorm is a broadcast calibration gain; on a portable player it
	// can attenuate music by tens of dB. Use the unity (analog) branch so the
	// stereo fold stays at a normal listening level and avoids the f64
	// calibration pass over the base planes.
	cfg.dialnorm_mode = OPENJOC_DIALNORM_ANALOG;

	openjoc_decoder *sd = NULL;
	if (openjoc_decoder_create(&cfg, &sd) != OPENJOC_STATUS_OK || !sd) {
		return NULL;
	}
	openjoc_output_info info;
	if (openjoc_output_info_init(&info) != OPENJOC_STATUS_OK ||
		openjoc_decoder_get_output_info(sd, &info) != OPENJOC_STATUS_OK ||
		info.channel_count == 0 || info.channel_count > JOC_MAX_CHANNELS) {
		openjoc_decoder_destroy(sd);
		return NULL;
	}
	jocdec_t *d = calloc(1, sizeof(*d));
	if (!d) {
		openjoc_decoder_destroy(sd);
		return NULL;
	}
	d->dec = sd;
	d->channels = info.channel_count;
	d->rate = (int)info.sample_rate;
	d->folded = info.channel_count == 2;
	for (unsigned c = 0; c < d->channels; c++) {
		joc_channel_weights(openjoc_decoder_get_channel_label(sd, c), &d->wl[c], &d->wr[c]);
	}
	return d;
}

void jocdec_close(jocdec_t *d) {
	if (!d) {
		return;
	}
	if (d->dec) {
		openjoc_decoder_destroy(d->dec);
	}
	free(d->queue);
	free(d);
}

static bool jocdec_ensure(jocdec_t *d, size_t frames) {
	if (frames <= d->cap) {
		return true;
	}
	size_t want = d->cap ? d->cap * 2 : 2048;
	while (want < frames) {
		want *= 2;
	}
	short *grown = realloc(d->queue, want * 2 * sizeof(short));
	if (!grown) {
		return false;
	}
	d->queue = grown;
	d->cap = want;
	return true;
}

// Moves every frame OpenJOC currently has into the stereo queue.
static void jocdec_pump(jocdec_t *d) {
	openjoc_pcm_frame frame;
	if (openjoc_pcm_frame_init(&frame) != OPENJOC_STATUS_OK) {
		d->failed = true;
		return;
	}
	openjoc_status st;
	while ((st = openjoc_decoder_receive_frame(d->dec, &frame)) ==
		   OPENJOC_STATUS_FRAME_AVAILABLE) {
		if (frame.sample_count == 0 || frame.channel_count == 0 || !frame.data) {
			continue;
		}
		if (d->rate <= 0 && frame.sample_rate > 0) {
			d->rate = (int)frame.sample_rate;
		}
		if (!jocdec_ensure(d, d->frames + frame.sample_count)) {
			d->failed = true;
			return;
		}
		unsigned ch = frame.channel_count < JOC_MAX_CHANNELS ? frame.channel_count : JOC_MAX_CHANNELS;
		short *out = d->queue + d->frames * 2;
		for (size_t i = 0; i < frame.sample_count; i++) {
			float l = 0.0f, r = 0.0f;
			const float *p = frame.data + i * frame.channel_count;
			if (d->folded && frame.channel_count == 2) {
				// OpenJOC already folded the field to stereo with the
				// headroom applied.
				l = p[0];
				r = p[1];
			} else {
				for (unsigned c = 0; c < ch; c++) {
					l += p[c] * d->wl[c];
					r += p[c] * d->wr[c];
				}
				// Half gain leaves headroom for the summed channels.
				l *= 0.5f;
				r *= 0.5f;
			}
			if (l > 1.0f) {
				l = 1.0f;
			} else if (l < -1.0f) {
				l = -1.0f;
			}
			if (r > 1.0f) {
				r = 1.0f;
			} else if (r < -1.0f) {
				r = -1.0f;
			}
			out[i * 2] = (short)(int)(l * 32768.0f + (l >= 0 ? 0.5f : -0.5f));
			out[i * 2 + 1] = (short)(int)(r * 32768.0f + (r >= 0 ? 0.5f : -0.5f));
		}
		d->frames += frame.sample_count;
	}
	if (st != OPENJOC_STATUS_NEED_MORE_INPUT && st != OPENJOC_STATUS_END_OF_STREAM &&
		st != OPENJOC_STATUS_OK) {
		d->failed = true;
	}
}

bool jocdec_send(jocdec_t *d, const uint8_t *data, size_t len) {
	if (!d || d->failed || !data || len == 0) {
		return false;
	}
	openjoc_status st = openjoc_decoder_send_packet(d->dec, data, len, OPENJOC_NO_PTS, 0);
	if (st != OPENJOC_STATUS_OK && st != OPENJOC_STATUS_FRAME_AVAILABLE &&
		st != OPENJOC_STATUS_NEED_MORE_INPUT) {
		d->failed = true;
		return false;
	}
	jocdec_pump(d);
	return !d->failed;
}

void jocdec_drain(jocdec_t *d) {
	if (!d || d->failed || d->drained) {
		return;
	}
	d->drained = true;
	openjoc_status st = openjoc_decoder_drain(d->dec);
	if (st != OPENJOC_STATUS_OK && st != OPENJOC_STATUS_FRAME_AVAILABLE &&
		st != OPENJOC_STATUS_END_OF_STREAM && st != OPENJOC_STATUS_NEED_MORE_INPUT) {
		d->failed = true;
		return;
	}
	jocdec_pump(d);
}

int jocdec_read(jocdec_t *d, short *out, int max_frames) {
	if (!d || !out || max_frames <= 0 || d->frames == 0) {
		return 0;
	}
	size_t take = (size_t)max_frames < d->frames ? (size_t)max_frames : d->frames;
	memcpy(out, d->queue, take * 2 * sizeof(short));
	if (take < d->frames) {
		memmove(d->queue, d->queue + take * 2, (d->frames - take) * 2 * sizeof(short));
	}
	d->frames -= take;
	return (int)take;
}

int jocdec_sample_rate(const jocdec_t *d) { return d ? d->rate : 0; }

#else // !SONIX_HAVE_OPENJOC

bool jocdec_available(void) { return false; }
bool joc_probe_au(const uint8_t *au, size_t len) {
	(void)au;
	(void)len;
	return false;
}
jocdec_t *jocdec_open(void) { return NULL; }
void jocdec_close(jocdec_t *d) { (void)d; }
bool jocdec_send(jocdec_t *d, const uint8_t *data, size_t len) {
	(void)d;
	(void)data;
	(void)len;
	return false;
}
void jocdec_drain(jocdec_t *d) { (void)d; }
int jocdec_read(jocdec_t *d, short *out, int max_frames) {
	(void)d;
	(void)out;
	(void)max_frames;
	return 0;
}
int jocdec_sample_rate(const jocdec_t *d) {
	(void)d;
	return 0;
}

#endif // SONIX_HAVE_OPENJOC
