// The guest-tree fetcher against local fakes: the "server" is a byte array
// in this file, the "card" a temp directory, and the pinned hash a compile-
// time override pointing at the fixture. What is under test is the whole
// fetch -- the space check, the sha256 gate, the gzip inflate and the tar
// walk -- plus the two ways a download can fail without touching the tree
// that is already on the card.
//
// The fixture is a real gzip -9 of a real tar: .ampguest/ with the markers
// ampguest_present() demands (qemu-arm, the linker, the auth daemon; the
// retired static daemon rides along harmlessly)
// and a nested system/lib36/libfixture.so, the same shape the card's tree
// has, shrunk to a few hundred bytes.
#include "src/system/streaming/ampguest.h"
#include "src/system/core/config.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/net/http.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// the fixture: gzip -9 of the miniature tree
// ---------------------------------------------------------------------------

static const unsigned char fixture_gz[] = {
	0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xed, 0x97, 0x59, 0x6e, 0xc3, 0x20,
	0x14, 0x45, 0xbd, 0x94, 0x6e, 0x00, 0xc7, 0x18, 0x03, 0xeb, 0x21, 0x29, 0x69, 0xad, 0x14, 0xdc,
	0x32, 0x48, 0xc9, 0xee, 0xfb, 0x12, 0x4b, 0x51, 0xe5, 0x4e, 0xaa, 0x14, 0x83, 0xd4, 0xdc, 0xf3,
	0x01, 0x96, 0x7f, 0xf8, 0x38, 0xba, 0x6f, 0x68, 0x8d, 0x7b, 0x7d, 0xca, 0x36, 0xa6, 0x4d, 0xb3,
	0x1a, 0x1d, 0xa1, 0xb5, 0xbc, 0xdc, 0xc4, 0xf2, 0xfe, 0xe2, 0x5b, 0x2b, 0xd9, 0x37, 0x0f, 0xb2,
	0x29, 0x40, 0x8e, 0xc9, 0x04, 0x7a, 0xb2, 0xb9, 0x4f, 0xda, 0xab, 0xff, 0x37, 0xeb, 0x32, 0x33,
	0xc1, 0xad, 0xe4, 0x5f, 0xfe, 0xe0, 0xbf, 0x5f, 0xf8, 0xe7, 0x5c, 0x70, 0xf2, 0xdf, 0xc1, 0xff,
	0xea, 0xec, 0xcd, 0xc1, 0xb2, 0x8b, 0xfa, 0xed, 0xe8, 0x4d, 0x38, 0x35, 0xe0, 0x4e, 0xf3, 0x1f,
	0x4f, 0x31, 0x59, 0xb7, 0x46, 0x1b, 0xf8, 0x35, 0xff, 0xdd, 0xa7, 0xfc, 0x73, 0x3d, 0xa0, 0xfe,
	0x57, 0xf1, 0x4f, 0x65, 0x60, 0x53, 0xdf, 0xbf, 0x1e, 0xe0, 0xbf, 0x9e, 0xff, 0x97, 0xd1, 0x1f,
	0x6c, 0x28, 0xd8, 0xff, 0xfb, 0x85, 0x7f, 0xc1, 0x65, 0x87, 0xfe, 0x5f, 0xac, 0xff, 0xcf, 0xbe,
	0x31, 0x01, 0x20, 0xff, 0x73, 0xfe, 0xe9, 0xdf, 0xa3, 0xb1, 0x6e, 0xf2, 0xcc, 0xe4, 0xf4, 0x5c,
	0x61, 0xfe, 0x1f, 0xa4, 0xc2, 0xfc, 0x5f, 0x2e, 0xff, 0x67, 0xcb, 0x6c, 0x36, 0x8e, 0x44, 0x20,
	0xff, 0x1f, 0xf2, 0x4f, 0xe1, 0x48, 0xe3, 0xae, 0x78, 0xff, 0x97, 0x1c, 0xfb, 0x7f, 0xc1, 0xfc,
	0xcf, 0x96, 0x51, 0x01, 0x90, 0x7f, 0x47, 0xb3, 0xff, 0x56, 0xa8, 0xdb, 0x6e, 0x80, 0x7f, 0xdf,
	0xff, 0x7a, 0xce, 0x05, 0xf6, 0xbf, 0x8a, 0xfe, 0xe9, 0xdc, 0x8f, 0xc7, 0x94, 0x83, 0x6d, 0xe3,
	0x74, 0x0b, 0xff, 0x8a, 0x16, 0xfa, 0x6f, 0xfd, 0x73, 0xbd, 0x9c, 0xff, 0x94, 0xe0, 0xa8, 0xff,
	0x25, 0x20, 0xd1, 0x81, 0x96, 0x3e, 0xb6, 0x9b, 0x7c, 0xb2, 0x3e, 0xa1, 0x20, 0x02, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0xc0, 0x3f, 0xe5, 0x1d, 0xe0, 0xd7, 0x7c, 0x21, 0x00, 0x28, 0x00, 0x00,
};

// The fixture's own hash, compiled in so the fetcher accepts it.
#define FIXTURE_SHA256 "31cb33ccfb2a33a22bea3a7a262a239e5e4098cf30b51d526df91fc973e94cd1"

// ---------------------------------------------------------------------------
// the fakes: a card in /tmp, a server in an array
// ---------------------------------------------------------------------------

static char card[256];
static bool corrupt_body;	 // flip one byte of the archive
static bool short_body;		 // lie about the length, send less
static int serve_fail;		 // >0: the connection never opens

const char *config_get(const char *section, const char *key, const char *fallback) {
	(void)section;
	(void)key;
	(void)fallback;
	static char root[300];
	snprintf(root, sizeof(root), "%s/.ampguest", card);
	return root;
}
long config_get_int(const char *section, const char *key, long fallback) {
	(void)section;
	(void)key;
	(void)fallback;
	return 0;
}
const char *storage_sd_root(void) { return card; }
void thread_be_low_priority(const char *name) { (void)name; }

bool http_stream_open_ex(http_stream_t *st, const char *url, int timeout_secs,
						 const http_stream_options_t *options) {
	(void)url;
	(void)timeout_secs;
	(void)options;
	memset(st, 0, sizeof(*st));
	st->fd = -1;
	if (serve_fail) {
		serve_fail--;
		return false;
	}
	st->content_length64 = sizeof(fixture_gz) + (short_body ? 100 : 0);
	return true;
}

static size_t served;
int http_stream_read(http_stream_t *st, void *buf, int len) {
	(void)st;
	size_t left = sizeof(fixture_gz) - served;
	if (short_body && left > sizeof(fixture_gz) / 2) {
		left = sizeof(fixture_gz) / 2; // the connection dies halfway
	}
	if (left == 0) {
		return 0;
	}
	size_t take = (size_t)len < left ? (size_t)len : left;
	memcpy(buf, fixture_gz + served, take);
	if (corrupt_body && served == 0) {
		((unsigned char *)buf)[10] ^= 0xff; // the first deflate byte, so the
											// hash misses but gzip still dies
	}
	served += take;
	return (int)take;
}
void http_stream_close(http_stream_t *st) { (void)st; }

// ---------------------------------------------------------------------------
// the driver
// ---------------------------------------------------------------------------

static char pending_error[128];

// Runs a fetch to its end; the news lands in pending_error, the same way the
// GUI polls for it.
static void run_fetch(void) {
	served = 0;
	pending_error[0] = '\0';
	assert(ampguest_fetch_start());
	while (!ampguest_take_result(pending_error, sizeof(pending_error))) {
		usleep(10 * 1000);
	}
}

static bool file_has(const char *path, const char *content) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	char buf[128];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strcmp(buf, content) == 0;
}

int main(void) {
	snprintf(card, sizeof(card), "/tmp/opencode/ampguest-test-card");
	char cmd[600];

	// A tree already on the card, the previous generation the fetch must not
	// damage unless it succeeds.
	snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s/.ampguest/system/lib65", card, card);
	assert(system(cmd) == 0);
	char path[512];
	snprintf(path, sizeof(path), "%s/.ampguest/system/lib65/libold.so", card);
	FILE *f = fopen(path, "wb");
	assert(f);
	fwrite("old", 1, 3, f);
	fclose(f);
	assert(ampguest_present() == false); // no linker marker yet

	// A corrupted archive: the hash gate refuses it, and the old tree keeps
	// living on the card.
	corrupt_body = true;
	run_fetch();
	assert(strcmp(pending_error, "amp_guest_failed") == 0);
	snprintf(path, sizeof(path), "%s/.ampguest/system/lib65/libold.so", card);
	assert(file_has(path, "old"));
	snprintf(path, sizeof(path), "%s/.ampguest.tar.gz.part", card);
	assert(access(path, F_OK) != 0); // the .part never survives a failure

	// A short download: the server promised more than it sent.
	corrupt_body = false;
	short_body = true;
	run_fetch();
	assert(strcmp(pending_error, "amp_guest_failed") == 0);
	snprintf(path, sizeof(path), "%s/.ampguest/system/lib65/libold.so", card);
	assert(file_has(path, "old")); // path still names libold.so

	// A connection that never opens.
	short_body = false;
	serve_fail = 1;
	run_fetch();
	assert(strcmp(pending_error, "amp_guest_failed") == 0);
	assert(file_has(path, "old"));

	// The good archive: the old tree is replaced wholesale, the executables
	// keep their exec bits, the marker says present.
	serve_fail = 0;
	run_fetch();
	assert(strcmp(pending_error, "") == 0);
	snprintf(path, sizeof(path), "%s/.ampguest/system/bin/linker", card);
	assert(file_has(path, "fake-linker-binary"));
	struct stat st;
	assert(stat(path, &st) == 0 && (st.st_mode & S_IXUSR)); // the exec bit
	snprintf(path, sizeof(path), "%s/.ampguest/system/lib36/libfixture.so", card);
	assert(file_has(path, "library-content"));
	snprintf(path, sizeof(path), "%s/.ampguest/system/bin/ampdaemon-auth", card);
	assert(file_has(path, "fake-auth-daemon"));
	snprintf(path, sizeof(path), "%s/.ampguest/qemu-arm", card);
	assert(file_has(path, "fake-qemu-binary"));
	snprintf(path, sizeof(path), "%s/.ampguest/system/lib65/libold.so", card);
	assert(access(path, F_OK) != 0); // the stale generation is gone
	assert(ampguest_present());

	// The second good run over an existing tree, the overwrite path -- and
	// the account's data/ survives it: the session moves aside for the swap
	// and returns after, so an update never costs a sign-in.
	snprintf(path, sizeof(path), "%s/.ampguest/data/mpl_db", card);
	snprintf(cmd, sizeof(cmd), "mkdir -p %s", path);
	assert(system(cmd) == 0);
	snprintf(path, sizeof(path), "%s/.ampguest/data/mpl_db/kvs.sqlitedb", card);
	f = fopen(path, "wb");
	assert(f);
	fwrite("session-bytes", 1, 13, f);
	fclose(f);
	run_fetch();
	assert(strcmp(pending_error, "") == 0);
	assert(ampguest_present());
	assert(file_has(path, "session-bytes")); // the session came home
	snprintf(cmd, sizeof(cmd), "ls %s/.ampguest-data.keep 2>/dev/null", card);
	assert(system(cmd) != 0); // no keep left stranded beside the tree

	// The bundled daemon outranks the tree's copy: a release that ships a
	// newer engine upgrades the card without a refetch.
	snprintf(cmd, sizeof(cmd), "mkdir -p %s/usr/resource/sonix/ampguest", card);
	assert(system(cmd) == 0);
	snprintf(path, sizeof(path), "%s/usr/resource/sonix/ampguest/ampdaemon-auth", card);
	f = fopen(path, "wb");
	assert(f);
	fwrite("daemon-v2-bytes", 1, 15, f);
	fclose(f);
	snprintf(path, sizeof(path), "%s/.ampguest/system/bin/ampdaemon-auth", card);
	f = fopen(path, "wb");
	assert(f);
	fwrite("daemon-v1-bytes", 1, 15, f);
	fclose(f);
	assert(chdir(card) == 0); // HOST_BUILD resolves the bundled path from here
	assert(ampguest_sync_daemon());
	assert(file_has(path, "daemon-v2-bytes"));
	assert(stat(path, &st) == 0 && (st.st_mode & S_IXUSR)); // spawnable
	assert(ampguest_sync_daemon()); // the same build: an undo-nothing second run
	assert(file_has(path, "daemon-v2-bytes"));
	assert(unlink(path) == 0); // a tree that lost its daemon is repaired too
	assert(ampguest_sync_daemon());
	assert(file_has(path, "daemon-v2-bytes"));
	// Nothing bundled (an older firmware): the tree's own copy stands.
	snprintf(cmd, sizeof(cmd), "mv %s/usr/resource/sonix/ampguest/ampdaemon-auth %s.away",
			 card, card);
	assert(system(cmd) == 0);
	snprintf(path, sizeof(path), "%s/.ampguest/system/bin/ampdaemon-auth", card);
	f = fopen(path, "wb");
	assert(f);
	fwrite("daemon-tree-bytes", 1, 17, f);
	fclose(f);
	assert(ampguest_sync_daemon());
	assert(file_has(path, "daemon-tree-bytes"));

	printf("ampguest tests passed\n");
	return 0;
}
