/* The compat implementations: the libavutil/libavcodec entry points the
 * vendored decoder calls, over the player's own allocations. Everything here
 * is single-threaded by construction (ec3dec.c drives the decoder). */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avcodec.h"
#include "decode.h"
#include "libavutil/avassert.h"
#include "libavutil/channel_layout.h"
#include "libavutil/common.h"
#include "libavutil/error.h"
#include "libavutil/intmath.h"
#include "libavutil/log.h"
#include "libavutil/macros.h"
#include "libavutil/mem.h"
#include "libavutil/samplefmt.h"

/* ---- libavutil/log: the decoder's voice, off by default ------------------ */

static int ec3_log_level = 0; /* 0 = quiet; 1+ mirrors AV_LOG_* to stderr */

void ec3_set_log_level(int level) { ec3_log_level = level; }

static const char *const log_names[] = {"quiet", "panic", "fatal", "error",
										"warning", "info", "verbose", "debug", "trace"};

void av_log(void *avcl, int level, const char *fmt, ...)
{
	(void)avcl;
	if (level > ec3_log_level) {
		return;
	}
	const char *tag = level >= 0 && level < (int)(sizeof(log_names) / sizeof(log_names[0]))
						  ? log_names[level]
						  : "?";
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "ec3[%s]: ", tag);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

void av_log_set_callback(void (*cb)(void *, int, const char *, va_list)) { (void)cb; }

/* ---- libavutil/mem ------------------------------------------------------- */

void av_free(void *ptr) { free(ptr); }
void av_freep(void *arg) {
	void *val = *(void **)arg;
	*(void **)arg = NULL;
	free(val);
}
void *av_malloc(size_t size) { return size ? malloc(size) : NULL; }
void *av_mallocz(size_t size) {
	void *p = size ? calloc(1, size) : NULL;
	return p;
}
void *av_malloc_array(size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return av_malloc(nmemb * size);
}
void *av_mallocz_array(size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return av_mallocz(nmemb * size);
}
void *av_realloc_array(void *ptr, size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return realloc(ptr, nmemb * size);
}
void *av_realloc(void *ptr, size_t size) { return realloc(ptr, size ? size : 1); }
void av_memcpy_backptr(uint8_t *dst, int back, int cnt) {
	const uint8_t *src = dst - back;
	if (back == 1) {
		memset(dst, *src, cnt);
		return;
	}
	for (int i = 0; i < cnt; i++) {
		dst[i] = src[i];
	}
}

/* ---- libavutil/intmath --------------------------------------------------- */

int av_log2(unsigned v) { return v ? 31 - __builtin_clz(v) : 0; }
int av_log2_16bit(unsigned v) { return av_log2(v | 0x8000) - 15; }
int av_ctzll(long long v) { return v ? __builtin_ctzll(v) : 64; }

int av_get_bytes_per_sample(enum AVSampleFormat fmt) {
	switch (fmt) {
	case AV_SAMPLE_FMT_U8:
	case AV_SAMPLE_FMT_U8P: return 1;
	case AV_SAMPLE_FMT_S16: return 2;
	case AV_SAMPLE_FMT_S32:
	case AV_SAMPLE_FMT_FLT: return 4;
	case AV_SAMPLE_FMT_DBL:
	case AV_SAMPLE_FMT_S64: return 8;
	default: return 0;
	}
}

/* ---- libavutil/cpu: the portable C paths everywhere ---------------------- */

int av_get_cpu_flags(void) { return 0; }
void av_force_cpu_flags(int flags) { (void)flags; }
void av_set_cpu_flags_mask(int mask) { (void)mask; }
int av_parse_cpu_caps(unsigned *flags, const char *s) {
	(void)s;
	*flags = 0;
	return 0;
}
size_t av_cpu_max_align(void) { return 32; }

/* ---- libavutil/thread: the one-time init --------------------------------- */

/* ff_thread_once is a macro in internal.h over pthread; nothing here. */

/* ---- the channel-layout subset ------------------------------------------- */

int av_channel_layout_from_mask(AVChannelLayout *layout, uint64_t mask) {
	layout->order = AV_CHANNEL_ORDER_NATIVE;
	layout->nb_channels = __builtin_popcountll(mask);
	layout->u.mask = mask;
	return 0;
}

int av_channel_layout_compare(const AVChannelLayout *a, const AVChannelLayout *b) {
	if (a->order != b->order || a->nb_channels != b->nb_channels) {
		return 1;
	}
	if (a->order == AV_CHANNEL_ORDER_NATIVE) {
		return a->u.mask != b->u.mask;
	}
	return 1;
}

int av_channel_layout_index_from_channel(const AVChannelLayout *layout,
										 enum AVChannel channel) {
	if (layout->order != AV_CHANNEL_ORDER_NATIVE || (unsigned)channel >= 64) {
		return -1;
	}
	uint64_t mask = layout->u.mask & ((1ULL << channel) - 1);
	return __builtin_popcountll(mask);
}

void av_channel_layout_uninit(AVChannelLayout *layout) {
	if (layout && layout->order == AV_CHANNEL_ORDER_CUSTOM) {
		av_freep(&layout->u.map);
	}
	if (layout) {
		memset(layout, 0, sizeof(*layout));
	}
}

/* ---- the frame buffer the decoder writes into ----------------------------- */

int av_samples_get_buffer_size(int *linesize, int nb_channels, int nb_samples,
							   enum AVSampleFormat format, int align) {
	int line_sz = nb_channels * nb_samples * av_get_bytes_per_sample(format);
	if (linesize) {
		*linesize = line_sz;
	}
	(void)align;
	return line_sz;
}

int ff_get_buffer(AVCodecContext *avctx, AVFrame *frame, int flags) {
	(void)flags;
	int bytes = av_samples_get_buffer_size(NULL, avctx->ch_layout.nb_channels,
										   frame->nb_samples, avctx->sample_fmt, 0);
	if (bytes <= 0) {
		return -1;
	}
	for (int ch = 0; ch < avctx->ch_layout.nb_channels && ch < AV_NUM_DATA_POINTERS; ch++) {
		frame->data[ch] = av_mallocz(bytes / avctx->ch_layout.nb_channels + 1);
		if (!frame->data[ch]) {
			return -1;
		}
		frame->linesize[ch] = bytes / avctx->ch_layout.nb_channels;
	}
	return 0;
}

int av_downmix_info_update_side_data(AVCodecContext *avctx, AVFrame *frame) {
	(void)avctx;
	(void)frame;
	return 0;
}

int ff_side_data_update_matrix_encoding(AVFrame *frame, int matrix_encoding) {
	(void)frame;
	(void)matrix_encoding;
	return 0;
}
