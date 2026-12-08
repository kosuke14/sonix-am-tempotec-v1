#include "ampkeep.h"

#include "amphls.h"
#include "ampfp4.h"
#include "amplocal.h"
#include "ampwrapper.h"
#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/gui/shell/gui.h"
#include "src/system/net/http.h"
#include "src/system/streaming/podcastdl.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// The Apple twin of streamkeep's copy: the hard part is that there is no
// file to copy. Every piece of the finished track arrives encrypted, so the
// download is an assembly line: dispatch -> playlist -> init rewrite ->
// segment fetch -> sample decrypt (guest daemon or the public prefetch key)
// -> splice back -> append. See ampkeep.h for the destination layout.

#define AMPKEEP_PART_SUFFIX ".part"
// One batch of ciphertext runs; 128 samples is the WV2D frame budget, and a
// segment's worth of protected ranges stays far under this.
#define AMPKEEP_BATCH_MAX 128
#define AMPKEEP_CONCAT_SIZE (4 * 1024 * 1024)
// A media segment is a few seconds of AAC -- a few hundred kilobytes -- or
// fifteen seconds of 24-bit ALAC: 5.8 MB at 96 kHz. Downloads run one
// segment at a time, so a generous ceiling keeps every fetch bounded.
#define AMPKEEP_SEG_MAX (8 * 1024 * 1024)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool running;
static char last_error_text[192];

static void remember_error(const char *message) {
	pthread_mutex_lock(&lock);
	snprintf(last_error_text, sizeof(last_error_text), "%s", message ? message : "");
	pthread_mutex_unlock(&lock);
}

bool ampkeep_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = running;
	pthread_mutex_unlock(&lock);
	return busy;
}

bool ampkeep_last_error(char *out, size_t out_size) {
	pthread_mutex_lock(&lock);
	bool have = last_error_text[0] != '\0';
	if (have) {
		snprintf(out, out_size, "%s", last_error_text);
		last_error_text[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}

// ---------------------------------------------------------------------------
// small pieces
// ---------------------------------------------------------------------------

// Every folder on the way to the path, made. The card may never have held an
// Apple Music album, so <sd>/Music/Apple Music/<artist>/<album> is four
// levels of nothing. The path itself is the file and stops one level short.
static bool make_dirs(const char *path) {
	char work[768];
	snprintf(work, sizeof(work), "%s", path);
	char *leaf = strrchr(work, '/');
	if (!leaf || leaf == work) {
		return false;
	}
	*leaf = '\0';
	for (char *p = work + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		if (mkdir(work, 0755) != 0 && errno != EEXIST) {
			return false;
		}
		*p = '/';
	}
	return mkdir(work, 0755) == 0 || errno == EEXIST;
}

// <card>/Music/Apple Music/<artist>/<album>/<nn> <title>.m4a
static bool destination_path(const ampapi_song_t *song, char *out, size_t size) {
	const char *sd = storage_sd_root();
	if (!sd || !sd[0]) {
		out[0] = '\0';
		return false;
	}
	char name_artist[160], name_album[160], name_title[160];
	podcastdl_safe_name(song->artist[0] ? song->artist : "Unknown artist", "Unknown",
						name_artist, sizeof(name_artist));
	podcastdl_safe_name(song->album[0] ? song->album : "Unknown album", "Unknown",
						name_album, sizeof(name_album));
	podcastdl_safe_name(song->title[0] ? song->title : "Track", "Track", name_title,
						sizeof(name_title));
	snprintf(out, size, "%s/Music/Apple Music/%s/%s/%s.m4a", sd, name_artist, name_album,
			 name_title);
	return out[0] != '\0';
}

// songList[0]'s master playlist URL out of the playback dispatch -- the same
// walk ampstream.c does on the streaming path.
static bool playback_url(const char *json_text, char *url, size_t size, char *error,
						 size_t error_size) {
	json_doc_t doc;
	if (!json_parse(json_text, &doc)) {
		snprintf(error, error_size, "amp_playback_failed");
		return false;
	}
	int songs = json_path(&doc, json_root(&doc), "songList");
	int first = songs >= 0 ? json_at(&doc, songs, 0) : -1;
	bool ok = first >= 0 && json_obj_str(&doc, first, "hls-playlist-url", url, size) && url[0];
	if (!ok) {
		snprintf(error, error_size, "amp_playback_failed");
	}
	json_free(&doc);
	return ok;
}

// One bounded HTTP fetch into a malloc'd buffer.
static bool fetch_url_range(const char *url, const char *content_type, const char *extra_headers,
							size_t cap, uint8_t **out, size_t *out_len, char *error,
							size_t error_size);

static bool fetch_url(const char *url, const char *content_type, size_t cap, uint8_t **out,
					  size_t *out_len, char *error, size_t error_size) {
	return fetch_url_range(url, content_type, NULL, cap, out, out_len, error, error_size);
}

// The same fetch with an optional Range header: the init segment of an
// Apple playlist is a byte range of the _m.mp4 like every media slice --
// a plain GET returns the whole file, fragments and all.
static bool fetch_url_range(const char *url, const char *content_type, const char *extra_headers,
							size_t cap, uint8_t **out, size_t *out_len, char *error,
							size_t error_size) {
	http_req_t req = {.method = "GET",
					  .content_type = content_type,
					  .extra_headers = extra_headers,
					  .no_https_downgrade = true};
	int status = 0;
	if (!http_request(url, &req, (char **)out, out_len, cap, 30, &status) ||
		(status != 200 && status != 206)) {
		snprintf(error, error_size, "amp_fetch_http_%d", status);
		return false;
	}
	return *out != NULL;
}

// ---------------------------------------------------------------------------
// the plain init segment: swap the encrypted sample entry for a bare mp4a
// ---------------------------------------------------------------------------

// Box walkers for the init segment. The entry we are after:
//   moov/trak/mdia/minf/stbl/stsd/<entry>  -- an 'mp4a' whose children carry
//   'sinfr' (Apple's FairPlay scheme info) instead of an 'esds'. The rewrite
//   keeps the entry's 36 fixed bytes and appends a plain esds built from the
//   AudioSpecificConfig ampfp4 already parsed. Sample sizes and offsets are
//   untouched: the media segments splice back byte-for-byte.
typedef struct {
	const uint8_t *data;
	size_t len;
} box_t;

__attribute__((unused)) static bool box_at(const uint8_t *p, size_t avail, box_t *out, size_t *consumed) {
	if (avail < 8) {
		return false;
	}
	uint32_t size = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
					p[3];
	if (size < 8 || size > avail) {
		return false;
	}
	out->data = p;
	out->len = size;
	*consumed = size;
	return memcmp(p + 4, "moov", 4) == 0 || memcmp(p + 4, "trak", 4) == 0 ||
		   memcmp(p + 4, "mdia", 4) == 0 || memcmp(p + 4, "minf", 4) == 0 ||
		   memcmp(p + 4, "stbl", 4) == 0 || memcmp(p + 4, "stsd", 4) == 0;
}

// Finds the first sample entry inside stsd (children start after the
// full-box header and the entry count).
static bool stsd_entry(const box_t *stsd, box_t *entry) {
	// stsd payload: version/flags (4), entry_count (4), then entries. The
	// first entry is the sample entry -- "encv" for a FairPlay stream, so
	// the container-whitelist box_at() would reject it; the size field is
	// trusted after the ampfp4 parse already validated the box tree.
	if (stsd->len < 24) {
		return false;
	}
	uint32_t size = ((uint32_t)stsd->data[16] << 24) |
					((uint32_t)stsd->data[17] << 16) |
					((uint32_t)stsd->data[18] << 8) |
					stsd->data[19];
	if (size < 8 || (size_t)size + 16 > stsd->len) {
		return false;
	}
	entry->data = stsd->data + 16;
	entry->len = size;
	return true;
}

// Appends the esds box for `asc` to a growable buffer: the plain description
// the decoder reads once the FairPlay scheme info is gone.
static void append_esds(uint8_t **buf, size_t *len, size_t *cap, const unsigned char *asc,
						int asc_len, int track_id) {
	// DecoderSpecificInfo (tag 0x05) wraps the ASC.
	size_t dsi_len = (size_t)asc_len;
	// DecoderConfigDescriptor (tag 0x04): header fields + the DSI child.
	size_t dcd_len = 13 + 2 + dsi_len;
	// ES_Descriptor (tag 0x03): ES_ID + flags + the DCD child.
	size_t es_len = 3 + 2 + dcd_len;
	// esds box: header + version/flags + the ES descriptor.
	size_t need = 8 + 4 + 2 + es_len + 8; // +8 slack for length overflows
	if (*len + need > *cap) {
		*cap = (*len + need) * 2;
		*buf = realloc(*buf, *cap);
	}
	uint8_t *p = *buf + *len;
	uint8_t *at = p;
	uint32_t box_size = (uint32_t)(8 + 4 + 2 + es_len);
	*at++ = (uint8_t)(box_size >> 24);
	*at++ = (uint8_t)(box_size >> 16);
	*at++ = (uint8_t)(box_size >> 8);
	*at++ = (uint8_t)box_size;
	memcpy(at, "esds", 4);
	at += 4;
	*at++ = 0; // version/flags
	*at++ = 0;
	*at++ = 0;
	*at++ = 0;
	*at++ = 0x03;							  // ES_Descriptor tag
	*at++ = (uint8_t)es_len;				  // one length byte: all inside
	*at++ = (uint8_t)(track_id >> 8);		  // ES_ID
	*at++ = (uint8_t)track_id;
	*at++ = 0;								  // flags
	*at++ = 0x04;							  // DecoderConfigDescriptor tag
	*at++ = (uint8_t)dcd_len;
	*at++ = 0x40;							  // objectTypeIndication: MPEG-4 Audio
	*at++ = 0x15;							  // streamType: audio << 2 | reserved
	*at++ = 0; *at++ = 0; *at++ = 0;		  // bufferSizeDB
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // maxBitrate
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // avgBitrate
	*at++ = 0x05;							  // DecoderSpecificInfo tag
	*at++ = (uint8_t)dsi_len;
	memcpy(at, asc, (size_t)asc_len);
	*len += (size_t)(box_size);
	(void)p;
}

// Rewrites the init segment: the audio sample entry loses its FairPlay
// children and gains a plain esds. Everything else (ftyp, mvhd, the track
// header, the tfdt machinery the segments rely on) is copied verbatim.
static bool plain_init(const uint8_t *init, size_t init_len, const ampfp4_init_t *parsed,
					   const ampapi_song_t *song, uint8_t **out, size_t *out_len,
					   char *error, size_t error_size) {
	(void)song;
	/* ampfp4_parse_init already walked trak/mdia/minf/stbl and recorded
	 * where the stsd box lives -- the top-level walk here could never
	 * see it (the stsd sits five boxes deep). The recorded offset points
	 * at the stsd payload (after the 8-byte box header); the box_t here
	 * wants the box, header included. */
	if (parsed->stsd_offset < 8 || parsed->stsd_len < 8 ||
		parsed->stsd_offset + parsed->stsd_len > init_len) {
		snprintf(error, error_size, "amp_init_no_stsd");
		return false;
	}
	box_t stsd = {init + parsed->stsd_offset - 8, parsed->stsd_len + 8};
	box_t entry;
	if (!stsd_entry(&stsd, &entry) || entry.len < 36) {
		snprintf(error, error_size, "amp_init_no_entry");
		return false;
	}

	// The rewritten entry: same 8+36 header bytes, plain esds child.
	size_t entry_header = 36; // box header + AudioSampleEntry fixed fields
	uint8_t *children = NULL;
	size_t children_len = 0, children_cap = 0;
	if (parsed->is_alac) {
		// The ALAC stream: the plain sample entry carries the 24-byte
		// ALACSpecificConfig in an `alac` box (version/flags + config),
		// not an esds.
		size_t alac_box_len = 8 + 4 + 24;
		children = malloc(alac_box_len);
		if (!children) {
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		children_len = alac_box_len;
		uint32_t be = (uint32_t)alac_box_len;
		children[0] = (uint8_t)(be >> 24);
		children[1] = (uint8_t)(be >> 16);
		children[2] = (uint8_t)(be >> 8);
		children[3] = (uint8_t)be;
		memcpy(children + 4, "alac", 4);
		memset(children + 8, 0, 4); // version/flags
		memcpy(children + 12, parsed->alac_cookie, 24);
	} else {
		append_esds(&children, &children_len, &children_cap, parsed->asc,
					parsed->asc_len, parsed->track_id);
	}
	size_t new_entry_len = entry_header + children_len;

	// The stsd carries two descriptions on Apple's streams: the prefetch
	// one (entry.data) and the FairPlay one right behind it. The plain
	// rewrite keeps exactly one entry, so the second description's bytes
	// leave with it.
	// The delta comes from the stsd box itself: the new box = the header(8)
	// + the ver/flags(4) + the count(4) + the one plain entry; the old box =
	// stsd.len (the header + the ver/flags + the count + the N entries).
	size_t new_stsd_len = 8 + 8 + new_entry_len;
	int64_t delta = (int64_t)new_stsd_len - (int64_t)stsd.len;

	size_t new_len = init_len + (size_t)delta;
	uint8_t *buf = malloc(new_len);
	if (!buf) {
		free(children);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	const uint8_t *entry_begin = entry.data;
	size_t before = (size_t)(entry_begin - init);
	memcpy(buf, init, before);
	// entry header: size + type + the fixed fields, copied as they are --
	// but the type drops its encryption marker ("enca"/"drms" -> "mp4a"),
	// otherwise the decoder refuses the plain stream
	memcpy(buf + before, entry_begin, entry_header);
	if (memcmp(buf + before + 4, "enca", 4) == 0 ||
		memcmp(buf + before + 4, "drms", 4) == 0) {
		memcpy(buf + before + 4, parsed->is_alac ? "alac" : "mp4a", 4);
	}
	// patch the entry size
	uint32_t be_size = (uint32_t)new_entry_len;
	buf[before + 0] = (uint8_t)(be_size >> 24);
	buf[before + 1] = (uint8_t)(be_size >> 16);
	buf[before + 2] = (uint8_t)(be_size >> 8);
	buf[before + 3] = (uint8_t)be_size;
	memcpy(buf + before + entry_header, children, children_len);
	// The tail resumes past the second description: the entry count is
	// rewritten to 1 below, and the second entry's bytes are gone.
	size_t old_stsd_end = (size_t)(stsd.data - init) + stsd.len;
	size_t tail_src = old_stsd_end;
	memcpy(buf + before + new_entry_len, init + tail_src,
		   init_len - tail_src);
	free(children);

	// The moov/trak sizes above the entries shrink by the same delta; walk
	// the container hierarchy and patch each level's size. The init segment
	// opens with the ftyp, then the moov nests the rest.
	size_t level[7];
	uint32_t lsize[7];
	memset(level, 0, sizeof(level));
	memset(lsize, 0, sizeof(lsize));
	static const char *chain[] = {"moov", "trak", "mdia", "minf", "stbl", "stsd"};
	// level 0: the ftyp (the size unchanged), level 1: the moov...
	{
		uint32_t fsz = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
					   ((uint32_t)buf[2] << 8) | buf[3];
		level[0] = 0;
		lsize[0] = fsz;
	}
	size_t parent_payload = lsize[0]; // the moov starts right after the ftyp
	int depth = 1;
	int max_set = 0; // the deepest level the walk actually recorded
	while (depth <= 6) {
		size_t at = parent_payload;
		uint32_t sz = ((uint32_t)buf[at] << 24) | ((uint32_t)buf[at + 1] << 16) |
					  ((uint32_t)buf[at + 2] << 8) | buf[at + 3];
		// The bounds are the ORIGINAL init's: every box the walk touches
		// sits before the stsd, where the copy still has the original
		// layout. The moov's own size only shrinks after the walk, so
		// testing it against new_len here would break the walk before it
		// recorded anything.
		if (sz < 8 || at + sz > init_len) {
			break;
		}
		bool in_chain = memcmp(buf + at + 4, chain[depth - 1], 4) == 0;
		if (!in_chain) {
			break;
		}
		level[depth] = at;
		lsize[depth] = sz;
		max_set = depth;
		if (depth == 6) {
			break;
		}
		// descend: the child's payload = this box's payload, and its first
		// child may be the next chain link; walk the children until found
		size_t child_at = at + 8;
		size_t child_end = at + sz;
		int found = 0;
		while (child_at + 8 <= child_end) {
			uint32_t csz = ((uint32_t)buf[child_at] << 24) |
						   ((uint32_t)buf[child_at + 1] << 16) |
						   ((uint32_t)buf[child_at + 2] << 8) |
						   buf[child_at + 3];
			if (csz < 8 || child_at + csz > child_end) {
				break;
			}
			if (memcmp(buf + child_at + 4, chain[depth], 4) == 0) {
				found = 1;
				break;
			}
			child_at += csz;
		}
		if (!found) {
			break;
		}
		parent_payload = child_at;
		depth++;
	}
	// patch the sizes top-down: every level the walk recorded shrinks by
	// the same amount (the entry replacement happened at the deepest
	// level). The walk must reach the stsd: the copy has already dropped
	// the second entry's bytes, and a walk that stopped short would leave
	// the entry count and the container sizes describing the old layout.
	if (max_set < 6) {
		snprintf(error, error_size, "amp_init_structure");
		free(buf);
		return false;
	}
	for (int d = 1; d <= max_set; d++) {
		uint32_t patched = (uint32_t)((int64_t)lsize[d] + delta);
		buf[level[d] + 0] = (uint8_t)(patched >> 24);
		buf[level[d] + 1] = (uint8_t)(patched >> 16);
		buf[level[d] + 2] = (uint8_t)(patched >> 8);
		buf[level[d] + 3] = (uint8_t)patched;
		if (d == 6) {
			// The entry count drops to 1: the second description
			// is gone with its bytes.
			buf[level[d] + 12] = 0;
			buf[level[d] + 13] = 0;
			buf[level[d] + 14] = 0;
			buf[level[d] + 15] = 1;
		}
	}
	*out = buf;
	*out_len = new_len;
	return true;
}

// ---------------------------------------------------------------------------
// the segment assembly
// ---------------------------------------------------------------------------

// Decrypts one fetched media segment in place. `key_uri` is the FairPlay key
// guarding the segment; `dec` is the loopback decrypt connection (lazily
// opened by the caller's batch flushes).
static bool decrypt_segment(const char *adam_id, const char *key_uri, uint8_t *resource,
							size_t resource_len, const ampfp4_init_t *init, ampw_decrypt_t **dec,
							int port, char *error, size_t error_size) {
	ampfp4_fragment_t frag;
	if (!ampfp4_parse_fragment(resource, resource_len, init->track_id, init, &frag, error,
							   error_size)) {
		// A plain segment (no moof/senc) passes through untouched.
		return true;
	}

	// Collect the batch: everything the wrapper owes us for this segment.
	const uint8_t *bufs[AMPKEEP_BATCH_MAX];
	size_t lens[AMPKEEP_BATCH_MAX];
	uint8_t *plains[AMPKEEP_BATCH_MAX];
	size_t plain_lens[AMPKEEP_BATCH_MAX];
	ampfp4_cbcs_t cbcs[AMPKEEP_BATCH_MAX];
	ampfp4_sample_t *batch_samples[AMPKEEP_BATCH_MAX];
	uint8_t *concat = malloc(AMPKEEP_CONCAT_SIZE);
	if (!concat) {
		snprintf(error, error_size, "amp_out_of_memory");
		ampfp4_free_fragment(&frag);
		return false;
	}
	if (!concat) {
		ampfp4_free_fragment(&frag);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	size_t concat_used = 0;
	int batch = 0;
	bool ok = true;
	// One decrypt round trip per batch; the batch fills mid-fragment too, so
	// the flush lives in the loop.
	for (int i = 0; ok && i <= frag.count; i++) {
		if (i == frag.count || batch == AMPKEEP_BATCH_MAX) {
			if (batch == 0) {
				if (i == frag.count) {
					break;
				}
				continue;
			}
			if (!*dec) {
				*dec = ampw_decrypt_open("127.0.0.1", port, NULL, NULL);
				if (!*dec) {
					snprintf(error, error_size, "amp_decrypt_connect");
					ok = false;
					break;
				}
			}
			if (!ampw_decrypt_batch(*dec, adam_id, key_uri, bufs, lens, batch, plains,
									plain_lens, error, error_size)) {
				ok = false;
				break;
			}
			for (int j = 0; j < batch; j++) {
				ampfp4_reassemble(batch_samples[j], plains[j], plain_lens[j], cbcs[j].tail,
								  cbcs[j].tail_len, (uint8_t *)batch_samples[j]->data);
				free(plains[j]);
			}
			concat_used = 0;
			batch = 0;
			if (i == frag.count) {
				break;
			}
		}
		ampfp4_sample_t *s = &frag.samples[i];
		ampfp4_cbcs_t cbc;
		if (!ampfp4_cbcs_split(s, &cbc)) {
			continue; // plain bytes already
		}
		if (batch >= AMPKEEP_BATCH_MAX) {
			snprintf(error, error_size, "amp_batch_overflow");
			ok = false;
			break;
		}
		if (!cbc.aligned) {
			// Subsampled: concatenate the protected ranges into batch storage.
			size_t total = 0;
			for (int j = 0; j < s->sub_count; j++) {
				total += (size_t)s->sub[j].enc;
			}
			if (concat_used + total > AMPKEEP_CONCAT_SIZE) {
				snprintf(error, error_size, "amp_batch_overflow");
				ok = false;
				break;
			}
			ampfp4_concatenate_protected(s, concat + concat_used, total);
			cbc.aligned = concat + concat_used;
			cbc.tail = concat + concat_used + cbc.aligned_len;
			concat_used += total;
		}
		cbcs[batch] = cbc;
		batch_samples[batch] = s;
		bufs[batch] = cbc.aligned;
		lens[batch] = cbc.aligned_len;
		batch++;
	}

	free(concat);
	ampfp4_free_fragment(&frag);
	return ok;
}

// Writes the .tags sidecar and the .jpg cover the library scan reads.
static bool write_sidecars(const ampapi_song_t *song, const char *path, char *error,
						   size_t error_size) {
	char sidecar[800];
	snprintf(sidecar, sizeof(sidecar), "%.700s.tags", path);
	FILE *f = fopen(sidecar, "w");
	if (!f) {
		snprintf(error, error_size, "amp_keep_sidecar_failed");
		return false;
	}
	fprintf(f, "title=%s\n", song->title);
	fprintf(f, "artist=%s\n", song->artist);
	fprintf(f, "album=%s\n", song->album);
	fclose(f);

	if (song->artwork[0]) {
		char art_url[600];
		ampapi_artwork_url(song->artwork, 300, art_url, sizeof(art_url));
		uint8_t *jpg = NULL;
		size_t jpg_len = 0;
		char fetch_err[192] = "";
		if (fetch_url(art_url, NULL, 2 * 1024 * 1024, &jpg, &jpg_len, fetch_err,
					  sizeof(fetch_err)) &&
			jpg_len > 0) {
			char cover[800];
			char stem[700];
			snprintf(stem, sizeof(stem), "%.650s", path);
			char *dot = strrchr(stem, '.');
			if (dot) {
				*dot = '\0';
			}
			snprintf(cover, sizeof(cover), "%.650s.jpg", stem);
			FILE *c = fopen(cover, "wb");
			if (c) {
				fwrite(jpg, 1, jpg_len, c);
				fclose(c);
			}
		}
		free(jpg);
		// A missing cover is not a failed keep: the scan falls back cleanly.
	}
	return true;
}

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

// The worker's argument: the song plus whether the caller wants a toast.
typedef struct {
	ampapi_song_t song;
	bool notify_result;
} ampkeep_job_t;

static void *keep_worker(void *arg) {
	ampkeep_job_t *job = arg;
	ampapi_song_t song = job->song;
	bool notify_result = job->notify_result;
	free(job);

	char error[192] = "";
	char path[768];
	bool ok = destination_path(&song, path, sizeof(path)) && make_dirs(path);
	if (!ok) {
		snprintf(error, sizeof(error), "amp_keep_path_failed");
	}
	// Never overwrite: a finished download is the user's property now.
	char final_path[768];
	snprintf(final_path, sizeof(final_path), "%s", path);
	struct stat st;
	if (ok && stat(final_path, &st) == 0) {
		ok = false;
		snprintf(error, sizeof(error), "amp_keep_exists");
	}
	char part_path[800];
	snprintf(part_path, sizeof(part_path), "%.700s%s", path, AMPKEEP_PART_SUFFIX);

	char *dispatch = NULL;
	size_t dispatch_len = 0;
	amphls_playlist_t list = {0};
	ampfp4_init_t init;
	memset(&init, 0, sizeof(init));
	uint8_t *init_plain = NULL;
	size_t init_plain_len = 0;
	ampw_decrypt_t *dec = NULL;
	FILE *f = NULL;
	int port = (int)config_get_int("applemusic", "decrypt_port", 10020);

	// 1. the playback dispatch -> master -> variant -> parse
	if (ok) {
		ok = amplocal_playback(song.id, &dispatch, &dispatch_len, error, sizeof(error));
	}
	char master_url[640];
	if (ok) {
		ok = playback_url(dispatch, master_url, sizeof(master_url), error, sizeof(error));
	}
	free(dispatch);
	uint8_t *body = NULL;
	size_t body_len = 0;
	if (ok) {
		ok = fetch_url(master_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_url[640];
	if (ok) {
		int tier_cap = 0, tier_floor = 0;
		amphls_alac_tier(&tier_cap, &tier_floor);
		if (!amphls_pick_preferred((const char *)body, master_url, variant_url,
								   sizeof(variant_url), AMPKEEP_SEG_MAX, tier_cap,
								   tier_floor)) {
			snprintf(error, sizeof(error), "amp_no_variant");
			ok = false;
		}
	}
	free(body);
	body = NULL;
	if (ok) {
		ok = fetch_url(variant_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_copy[640];
	snprintf(variant_copy, sizeof(variant_copy), "%s", variant_url);
	if (ok && (!amphls_parse_variant((const char *)body, variant_copy, &list, error,
									 sizeof(error)) ||
			   list.count == 0)) {
		ok = false;
		if (!error[0]) {
			snprintf(error, sizeof(error), "amp_no_segments");
		}
	}
	free(body);
	body = NULL;

	// 2. the init segment, rewritten to plain. The EXT-X-MAP carries a
	// byterange: without it the GET returns the whole _m.mp4, fragments
	// included, and the "init" would be megabytes of fragments.
	if (ok && list.init_url[0]) {
		char init_range[96] = {0};
		const char *init_extra = NULL;
		if (list.init_has_range && list.init_range_length > 0) {
			snprintf(init_range, sizeof(init_range), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.init_range_offset,
					 (unsigned long long)(list.init_range_offset +
										  list.init_range_length - 1));
			init_extra = init_range;
		}
		ok = fetch_url_range(list.init_url, NULL, init_extra, AMPKEEP_SEG_MAX, &body, &body_len,
							 error, sizeof(error));
		if (ok) {
			ok = ampfp4_parse_init(body, body_len, &init, error, sizeof(error));
		}
		if (ok) {
			ok = plain_init(body, body_len, &init, &song, &init_plain, &init_plain_len,
							error, sizeof(error));
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_no_init_segment");
		ok = false;
	}
	free(body);
	body = NULL;

	// 3. the file: nothing is written yet -- the plain init written here
	// would carry Apple's empty sample tables, and the rewritten init only
	// exists after the fragment walk (pass 2 below) fills them in.
	if (ok) {
		f = fopen(part_path, "wb");
		if (!f) {
			snprintf(error, sizeof(error), "amp_keep_open_failed");
			ok = false;
		}
	}
	// The Apple music renditions keep the whole track in one _m.mp4 and
	// address the fragments with EXT-X-BYTERANGE: the slices are byte
	// ranges of one fMP4 file and their boundaries do not respect box
	// edges. Fetch every slice and concatenate the resource first; the
	// fragment parse + decrypt then run over the whole stream once.
	uint8_t *resource = NULL;
	size_t resource_len = 0, resource_cap = 0;
	for (int i = 0; ok && i < list.count; i++) {
		// The byte-range slices must arrive as their exact ranges: a full
		// GET returns the whole _m.mp4, and concatenating those would
		// repeat the track N times.
		char range_hdr[96] = {0};
		const char *extra = NULL;
		if (list.segments[i].has_range && list.segments[i].range_length > 0) {
			snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.segments[i].range_offset,
					 (unsigned long long)(list.segments[i].range_offset +
										  list.segments[i].range_length - 1));
			extra = range_hdr;
		}
		http_req_t freq = {.method = "GET",
						   .extra_headers = extra,
						   .no_https_downgrade = true};
		int fstatus = 0;
		ok = http_request(list.segments[i].url, &freq, (char **)&body, &body_len,
						  AMPKEEP_SEG_MAX, 30, &fstatus) &&
			 (fstatus == 200 || fstatus == 206) && body_len <= AMPKEEP_SEG_MAX;
		if (!ok) {
			snprintf(error, sizeof(error), "amp_fetch_http_%d", fstatus);
			break;
		}
		if (resource_len + body_len > resource_cap) {
			size_t want = resource_cap ? resource_cap * 2 : 1024 * 1024;
			while (want < resource_len + body_len) {
				want *= 2;
			}
			uint8_t *grown = realloc(resource, want);
			if (!grown) {
				free(body);
				snprintf(error, sizeof(error), "amp_out_of_memory");
				ok = false;
				break;
			}
			resource = grown;
			resource_cap = want;
		}
		memcpy(resource + resource_len, body, body_len);
		resource_len += body_len;
		free(body);
		body = NULL;
	}
	// The decrypt: one pass over the concatenated resource.
	if (ok) {
		const char *key_uri = amphls_key_for(&list, 0);
		if (!key_uri[0]) {
			snprintf(error, sizeof(error), "amp_segment_unkeyed");
			ok = false;
		} else {
			ok = decrypt_segment(song.id, key_uri, resource, resource_len, &init, &dec,
										 port, error, sizeof(error));
		}
	}
	// The fragmented stream must become a plain MP4: the init's moov loses
	// the mvex, the stbl gains the sample tables (stts/stsc/stsz/stco built
	// from the fragments), and one mdat holds every decrypted sample.
	size_t cap_samples = 8192, count_samples = 0;
	uint32_t *durs = malloc(cap_samples * sizeof(uint32_t));
	uint32_t *sizes = malloc(cap_samples * sizeof(uint32_t));
	// The per-fragment mdat payload ranges in the resource (one chunk in
	// the output file spans them all).
	size_t cap_frags = 64, count_frags = 0;
	size_t *frag_off = malloc(cap_frags * sizeof(size_t));
	size_t *frag_len = malloc(cap_frags * sizeof(size_t));
	if (!durs || !sizes || !frag_off || !frag_len) {
		free(durs); free(sizes); free(frag_off); free(frag_len);
		snprintf(error, sizeof(error), "amp_out_of_memory");
		ok = false;
	}

	// Pass 1a: the mdat payload ranges. The samples live in the mdats in
	// fragment order, and the output file copies them out one mdat at a
	// time.
	size_t pos = 0;
	while (ok && pos + 8 <= resource_len) {
		uint32_t bs = ((uint32_t)resource[pos] << 24) |
					  ((uint32_t)resource[pos + 1] << 16) |
					  ((uint32_t)resource[pos + 2] << 8) |
					  resource[pos + 3];
		if (bs < 8 || pos + bs > resource_len) {
			snprintf(error, sizeof(error), "amp_resource_corrupt");
			ok = false;
			break;
		}
		if (memcmp(resource + pos + 4, "mdat", 4) == 0) {
			if (count_frags == cap_frags) {
				cap_frags *= 2;
				size_t *go = realloc(frag_off, cap_frags * sizeof(size_t));
				size_t *gl = realloc(frag_len, cap_frags * sizeof(size_t));
				if (!go || !gl) {
					free(go); free(gl);
					snprintf(error, sizeof(error), "amp_out_of_memory");
					ok = false;
					break;
				}
				frag_off = go;
				frag_len = gl;
			}
			frag_off[count_frags] = pos + 8;
			frag_len[count_frags] = bs - 8;
			count_frags++;
		}
		pos += bs;
	}

	// Pass 1b: the sample tables. The fragment parser walks every moof in
	// the resource in one call -- the same call decrypt_segment already
	// made -- and the samples come back in fragment order, matching the
	// mdat payload order above.
	if (ok) {
		ampfp4_fragment_t frag;
		if (!ampfp4_parse_fragment(resource, resource_len, init.track_id, &init,
								   &frag, error, sizeof(error))) {
			ok = false;
		} else {
			for (int i = 0; ok && i < frag.count; i++) {
				if (count_samples == cap_samples) {
					cap_samples *= 2;
					uint32_t *gd = realloc(durs, cap_samples * sizeof(uint32_t));
					uint32_t *gs = realloc(sizes, cap_samples * sizeof(uint32_t));
					if (!gd || !gs) {
						free(gd); free(gs);
						ampfp4_free_fragment(&frag);
						snprintf(error, sizeof(error), "amp_out_of_memory");
						ok = false;
						break;
					}
					durs = gd;
					sizes = gs;
				}
				durs[count_samples] = frag.samples[i].duration;
				sizes[count_samples] = frag.samples[i].size;
				count_samples++;
			}
			ampfp4_free_fragment(&frag);
		}
	}

	// Pass 2: the sample tables replace the four empty placeholder boxes
	// (stts/stsc/stsz/stco) Apple's init already carries in its stbl, the
	// mvex leaves the moov (the movie is no longer fragmented), and every
	// container size on the path is patched to match. The output file =
	// the rewritten init, one mdat header, then every fragment's payload:
	// one chunk holding all samples, so stco has a single offset.
	if (ok && count_samples == 0) {
		// Nothing parsed: the resource had no fragments for this track.
		snprintf(error, sizeof(error), "amp_no_samples");
		ok = false;
	}
	size_t moov_at = 0, trak_at = 0, mdia_at = 0, minf_at = 0;
	size_t stbl_at = 0, stbl_len = 0;
	if (ok) {
		// The plain init = the ftyp, then the moov containing the trak
		// containing the mdia containing the minf containing the stbl.
		// Each level: scan the children for the wanted type, then descend
		// into its payload (the children start after the 8-byte header).
		// The ftyp is a leaf: the moov starts right after it.
		static const char *want[] = {"ftyp", "moov", "trak", "mdia", "minf", "stbl"};
		size_t *const slots[] = {NULL, &moov_at, &trak_at, &mdia_at, &minf_at, &stbl_at};
		size_t at = 0;
		for (int depth = 0; depth < 6; depth++) {
			int found = 0;
			while (at + 8 <= init_plain_len) {
				uint32_t bs = ((uint32_t)init_plain[at] << 24) |
							  ((uint32_t)init_plain[at + 1] << 16) |
							  ((uint32_t)init_plain[at + 2] << 8) |
							  init_plain[at + 3];
				if (bs < 8 || at + bs > init_plain_len) {
					break;
				}
				if (memcmp(init_plain + at + 4, want[depth], 4) == 0) {
					found = 1;
					break;
				}
				at += bs; // the next sibling
			}
			if (!found) {
				break;
			}
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (slots[depth]) {
				*slots[depth] = at;
			}
			if (depth == 5) {
				stbl_len = bs;
			}
			at += (depth == 0) ? bs : 8;
		}

		// The mvex = a child of the moov.
		// (its position lands in mvex_at below)
	}
	size_t mvex_at = 0, mvex_len = 0;
	if (ok && moov_at) {
		size_t at = moov_at + 8; // into the moov's payload
		size_t moov_end = moov_at + ((uint32_t)init_plain[moov_at] << 24 |
									 (uint32_t)init_plain[moov_at + 1] << 16 |
									 (uint32_t)init_plain[moov_at + 2] << 8 |
									 init_plain[moov_at + 3]);
		while (at + 8 <= moov_end) {
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (bs < 8 || at + bs > moov_end) {
				break;
			}
			if (memcmp(init_plain + at + 4, "mvex", 4) == 0) {
				mvex_at = at;
				mvex_len = bs;
				break;
			}
			at += bs;
		}
	}

	// The four placeholder tables: Apple's init carries stts/stsc/stsz/stco
	// right behind the stsd, all empty. Locate the span they occupy.
	size_t tables_at = 0, tables_end = 0;
	if (ok && stbl_at) {
		size_t at = stbl_at + 8;
		size_t stbl_end = stbl_at + stbl_len;
		int seen = 0;
		static const char *names[] = {"stts", "stsc", "stsz", "stco"};
		while (at + 8 <= stbl_end) {
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (bs < 8 || at + bs > stbl_end) {
				break;
			}
			if (seen < 4 && memcmp(init_plain + at + 4, names[seen], 4) == 0) {
				if (seen == 0) {
					tables_at = at;
				}
				tables_end = at + bs;
				seen++;
				at += bs;
				continue;
			}
			if (seen == 0) {
				// not yet at the tables: the stsd (or any other children
				// Apple carries) sits first -- walk past it
				at += bs;
				continue;
			}
			break;
		}
		if (seen != 4) {
			// Not the layout the rewrite knows: refuse rather than emit a
			// file with doubled tables.
			snprintf(error, sizeof(error), "amp_init_structure");
			ok = false;
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_init_structure");
		ok = false;
	}

	// The new tables' sizes:
	//   stts = 16 + 8 * runs        (one entry = sample count + delta)
	//   stsc = 16 + 12              (one run: chunk 1 carries every sample)
	//   stsz = 20 + 4 * count       (per-sample sizes)
	//   stco = 16 + 4               (one chunk)
	size_t runs = 0;
	if (ok) {
		for (size_t i = 0; i < count_samples; i++) {
			if (i == 0 || durs[i] != durs[i - 1]) {
				runs++;
			}
		}
	}
	// The new init ends where the moov ends: the plain init = the ftyp and
	// the moov, nothing else. (If the init fetch overshot -- no byterange,
	// say -- the boxes after the moov are fragments and leave with it.)
	size_t moov_end = 0;
	if (ok && moov_at) {
		moov_end = moov_at + ((uint32_t)init_plain[moov_at] << 24 |
							  (uint32_t)init_plain[moov_at + 1] << 16 |
							  (uint32_t)init_plain[moov_at + 2] << 8 |
							  init_plain[moov_at + 3]);
		if (moov_end > init_plain_len || tables_end > moov_end) {
			snprintf(error, sizeof(error), "amp_init_structure");
			ok = false;
		}
	}
	size_t new_tables_len = (16 + 8 * runs) + (16 + 12) + (20 + 4 * count_samples) + (16 + 4);
	int64_t tables_delta = (int64_t)new_tables_len - (int64_t)(tables_end - tables_at);
	size_t new_init_len = 0;
	if (ok) {
		size_t tail_len = (moov_end - tables_end) - (mvex_len && mvex_at >= tables_end ? mvex_len : 0);
		int64_t total = (int64_t)tables_at + (int64_t)new_tables_len + (int64_t)tail_len;
		if (total <= 0) {
			snprintf(error, sizeof(error), "amp_init_structure");
			ok = false;
		} else {
			new_init_len = (size_t)total;
		}
	}
	uint8_t *nb = NULL;
	if (ok) {
		nb = malloc(new_init_len);
		if (!nb) {
			snprintf(error, sizeof(error), "amp_out_of_memory");
			ok = false;
		}
	}
	if (ok) {
		// [0..tables_at): unchanged. Then the new tables. Then the tail
		// from the old stco's end, skipping the mvex.
		memcpy(nb, init_plain, tables_at);
		size_t w = tables_at;
		// stts: the run-length encoding of the durations
		{
			uint32_t be = (uint32_t)(16 + 8 * runs);
			nb[w] = (uint8_t)(be >> 24); nb[w + 1] = (uint8_t)(be >> 16);
			nb[w + 2] = (uint8_t)(be >> 8); nb[w + 3] = be;
			memcpy(nb + w + 4, "stts", 4);
			memset(nb + w + 8, 0, 4);
			be = (uint32_t)runs;
			nb[w + 12] = (uint8_t)(be >> 24); nb[w + 13] = (uint8_t)(be >> 16);
			nb[w + 14] = (uint8_t)(be >> 8); nb[w + 15] = be;
			size_t r = w + 16;
			for (size_t i = 0; i < count_samples; i++) {
				if (i == 0 || durs[i] != durs[i - 1]) {
					uint32_t n = 1;
					while (i + n < count_samples && durs[i + n] == durs[i]) {
						n++;
					}
					be = durs[i];
					nb[r] = (uint8_t)(be >> 24); nb[r + 1] = (uint8_t)(be >> 16);
					nb[r + 2] = (uint8_t)(be >> 8); nb[r + 3] = be;
					be = n;
					nb[r + 4] = (uint8_t)(be >> 24); nb[r + 5] = (uint8_t)(be >> 16);
					nb[r + 6] = (uint8_t)(be >> 8); nb[r + 7] = be;
					r += 8;
					i += n - 1;
				}
			}
		}
		w += 16 + 8 * runs;
		// stsc: chunk 1 carries every sample, sample description 1
		{
			uint32_t be = 16 + 12;
			nb[w] = (uint8_t)(be >> 24); nb[w + 1] = (uint8_t)(be >> 16);
			nb[w + 2] = (uint8_t)(be >> 8); nb[w + 3] = be;
			memcpy(nb + w + 4, "stsc", 4);
			memset(nb + w + 8, 0, 4);
			be = 1; // one entry
			nb[w + 12] = (uint8_t)(be >> 24); nb[w + 13] = (uint8_t)(be >> 16);
			nb[w + 14] = (uint8_t)(be >> 8); nb[w + 15] = be;
			be = 1; // first chunk
			nb[w + 16] = (uint8_t)(be >> 24); nb[w + 17] = (uint8_t)(be >> 16);
			nb[w + 18] = (uint8_t)(be >> 8); nb[w + 19] = be;
			be = (uint32_t)count_samples; // samples per chunk
			nb[w + 20] = (uint8_t)(be >> 24); nb[w + 21] = (uint8_t)(be >> 16);
			nb[w + 22] = (uint8_t)(be >> 8); nb[w + 23] = be;
			be = 1; // sample description index
			nb[w + 24] = (uint8_t)(be >> 24); nb[w + 25] = (uint8_t)(be >> 16);
			nb[w + 26] = (uint8_t)(be >> 8); nb[w + 27] = be;
		}
		w += 16 + 12;
		// stsz: per-sample sizes
		{
			uint32_t be = (uint32_t)(20 + 4 * count_samples);
			nb[w] = (uint8_t)(be >> 24); nb[w + 1] = (uint8_t)(be >> 16);
			nb[w + 2] = (uint8_t)(be >> 8); nb[w + 3] = be;
			memcpy(nb + w + 4, "stsz", 4);
			memset(nb + w + 8, 0, 8); // version/flags + uniform size 0
			be = (uint32_t)count_samples;
			nb[w + 16] = (uint8_t)(be >> 24); nb[w + 17] = (uint8_t)(be >> 16);
			nb[w + 18] = (uint8_t)(be >> 8); nb[w + 19] = be;
			for (size_t i = 0; i < count_samples; i++) {
				be = sizes[i];
				nb[w + 20 + i * 4 + 0] = (uint8_t)(be >> 24);
				nb[w + 20 + i * 4 + 1] = (uint8_t)(be >> 16);
				nb[w + 20 + i * 4 + 2] = (uint8_t)(be >> 8);
				nb[w + 20 + i * 4 + 3] = be;
			}
		}
		w += 20 + 4 * count_samples;
		// stco: the one chunk starts right after this init + the mdat header
		{
			uint32_t be = 16 + 4;
			nb[w] = (uint8_t)(be >> 24); nb[w + 1] = (uint8_t)(be >> 16);
			nb[w + 2] = (uint8_t)(be >> 8); nb[w + 3] = be;
			memcpy(nb + w + 4, "stco", 4);
			memset(nb + w + 8, 0, 4);
			be = 1; // one entry
			nb[w + 12] = (uint8_t)(be >> 24); nb[w + 13] = (uint8_t)(be >> 16);
			nb[w + 14] = (uint8_t)(be >> 8); nb[w + 15] = be;
			be = (uint32_t)(new_init_len + 8);
			nb[w + 16] = (uint8_t)(be >> 24); nb[w + 17] = (uint8_t)(be >> 16);
			nb[w + 18] = (uint8_t)(be >> 8); nb[w + 19] = be;
		}
		w += 16 + 4;
		// the tail after the old stco up to the moov's end, minus the mvex
		{
			size_t t = tables_end;
			while (t < moov_end) {
				uint32_t bs = ((uint32_t)init_plain[t] << 24) |
							  ((uint32_t)init_plain[t + 1] << 16) |
							  ((uint32_t)init_plain[t + 2] << 8) |
							  init_plain[t + 3];
				if (bs < 8 || t + bs > moov_end) {
					break;
				}
				if (mvex_len && t == mvex_at) {
					t += bs;
					continue;
				}
				memcpy(nb + w, init_plain + t, bs);
				w += bs;
				t += bs;
			}
		}
		// the container sizes: the stbl, the minf, the mdia and the trak
		// each grow by the tables delta; the moov also sheds the mvex.
		const size_t chain_at[] = {moov_at, trak_at, mdia_at, minf_at, stbl_at};
		for (int d = 0; d < 5; d++) {
			int64_t grow = (d == 0) ? tables_delta - (int64_t)mvex_len : tables_delta;
			uint32_t old = ((uint32_t)nb[chain_at[d]] << 24) |
						   ((uint32_t)nb[chain_at[d] + 1] << 16) |
						   ((uint32_t)nb[chain_at[d] + 2] << 8) |
						   nb[chain_at[d] + 3];
			uint32_t ns = (uint32_t)((int64_t)old + grow);
			nb[chain_at[d]] = (uint8_t)(ns >> 24);
			nb[chain_at[d] + 1] = (uint8_t)(ns >> 16);
			nb[chain_at[d] + 2] = (uint8_t)(ns >> 8);
			nb[chain_at[d] + 3] = (uint8_t)ns;
		}

		fwrite(nb, 1, new_init_len, f);
		// the mdat header over every payload
		uint64_t mdat_payload = 0;
		for (size_t i = 0; i < count_frags; i++) {
			mdat_payload += frag_len[i];
		}
		uint32_t be = (uint32_t)(8 + mdat_payload);
		unsigned char mh[8] = {0, 0, 0, 0, 'm', 'd', 'a', 't'};
		mh[0] = (uint8_t)(be >> 24); mh[1] = (uint8_t)(be >> 16);
		mh[2] = (uint8_t)(be >> 8); mh[3] = (uint8_t)be;
		fwrite(mh, 1, 8, f);
		// the payloads, in fragment order (the sample order the tables
		// describe)
		for (size_t i = 0; i < count_frags; i++) {
			fwrite(resource + frag_off[i], 1, frag_len[i], f);
		}
		fflush(f);
		free(nb);
	}
	free(durs);
	free(sizes);
	free(frag_off);
	free(frag_len);
	ampw_decrypt_close(dec);
	dec = NULL;
	amphls_free_playlist(&list);
	free(init_plain);

	// 4. sidecars, then the rename that makes it a finished track
	if (ok) {
		ok = write_sidecars(&song, path, error, sizeof(error));
	}
	sync();
	if (ok) {
		ok = rename(part_path, final_path) == 0;
		if (!ok) {
			snprintf(error, sizeof(error), "amp_keep_rename_failed");
		}
	} else {
		unlink(part_path);
	}

	if (!ok) {
		fprintf(stderr, "ampkeep: could not save '%s': %s\n", song.title, error);
	}
	remember_error(ok ? "" : error);
	pthread_mutex_lock(&lock);
	running = false;
	pthread_mutex_unlock(&lock);
	if (notify_result) {
		gui_notify_popup(ok ? "amp_keep_done" : (error[0] ? error : "amp_keep_failed"));
	}
	return NULL;
}

// The album batch: the keep worker one track at a time. The per-track
// worker posts its own toasts; the album run suppresses them and posts one
// summary when the last track lands (or the first hard failure stops it).
static void *album_worker(void *arg);

typedef struct {
	ampapi_song_t *songs;
	int count;
	int done;
	int failed;
} ampkeep_album_t;

static ampkeep_album_t g_album;
static pthread_t g_album_thread;
static bool g_album_running;

bool ampkeep_album(const ampapi_song_t *songs, int count) {
	if (!songs || count <= 0) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running || g_album_running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	g_album_running = true;
	g_album.songs = malloc((size_t)count * sizeof(ampapi_song_t));
	if (!g_album.songs) {
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memcpy(g_album.songs, songs, (size_t)count * sizeof(ampapi_song_t));
	g_album.count = count;
	g_album.done = 0;
	g_album.failed = 0;
	pthread_mutex_unlock(&lock);
	if (pthread_create(&g_album_thread, NULL, album_worker, NULL) != 0) {
		pthread_mutex_lock(&lock);
		free(g_album.songs);
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(g_album_thread);
	return true;
}

static void *album_worker(void *arg) {
	(void)arg;
	thread_be_low_priority("Apple Music album download");
	int done = 0, failed = 0;
	for (int i = 0; i < g_album.count; i++) {
		// The per-track keep owns its own worker thread and toasts; wait it
		// out and count the outcomes.
		while (!ampkeep_keep(&g_album.songs[i], false)) {
			usleep(200 * 1000);
		}
		while (ampkeep_busy()) {
			usleep(200 * 1000);
		}
		char path[768];
		if (destination_path(&g_album.songs[i], path, sizeof(path)) &&
			access(path, F_OK) == 0) {
			done++;
		} else {
			failed++;
		}
		gui_notify_popup(failed ? "amp_keep_failed" : "amp_keep_done");
	}
	gui_notify_popup(failed ? "amp_album_done_failed" : "amp_album_done");
	fprintf(stderr, "ampkeep: album batch finished (%d ok, %d failed)\n", done, failed);
	pthread_mutex_lock(&lock);
	free(g_album.songs);
	g_album.songs = NULL;
	g_album_running = false;
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool ampkeep_keep(const ampapi_song_t *song, bool notify_result) {
	if (!song || !song->id[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	running = true;
	pthread_mutex_unlock(&lock);

	ampkeep_job_t *job = malloc(sizeof(*job));
	if (!job) {
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memset(job, 0, sizeof(*job));
	job->song = *song;
	job->notify_result = notify_result;
	pthread_t thread;
	if (pthread_create(&thread, NULL, keep_worker, job) != 0) {
		free(job);
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(thread);
	return true;
}
