// The guest-tree fetch over the real network, the real URL, the real sha256
// gate -- the exact code path a device walks when it fills the card with the
// tree. Local only (90 MB from GitHub), not a CI gate:
//
//   make -f hostplay.mk ampguest_fetch && ./../.build/hostplay/ampguest_fetch
//
// Environment:
//   AMPFETCH_ROOT   the card root to fetch into (default a fresh /tmp dir)
//   AMPFETCH_SEED   a data/ directory seeded into the tree first -- the
//                   device's own case: an update must keep the sign-in
// After it passes, the tree is ready for the playback and download harnesses
// (AMP_HOST_TREE=<root>).
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "../src/system/core/config.h"
#include "../src/system/streaming/ampguest.h"

// The device module probes /dev/mmcblk* and /proc/mounts; on this host the
// config's translate_root decides the card root and this is never reached.
const char *storage_sd_root(void) {
	return NULL;
}

static void copy_tree(const char *src, const char *dst) {
	// the CONTENTS of src land in dst: dst exists (the fetch's keep-and-
	// return preserves it), so "cp -a src dst" would nest a second level
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "cp -a '%s/.' '%s/'", src, dst);
	int rc = system(cmd);
	assert(rc == 0);
}

static unsigned long long du_bytes(const char *path) {
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "du -sb '%s' 2>/dev/null | awk '{print $1}'", path);
	FILE *f = popen(cmd, "r");
	unsigned long long n = 0;
	if (f) {
		if (fscanf(f, "%llu", &n) != 1) {
			n = 0;
		}
		pclose(f);
	}
	return n;
}

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);

	char root[512];
	const char *want = getenv("AMPFETCH_ROOT");
	if (want && want[0]) {
		snprintf(root, sizeof(root), "%s", want);
		char cmd[600];
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
		(void)!system(cmd);
	} else {
		char tmpl[] = "/tmp/ampfetch-XXXXXX";
		assert(mkdtemp(tmpl));
		snprintf(root, sizeof(root), "%s", tmpl);
	}
	assert(mkdir(root, 0755) == 0 || errno == EEXIST);

	char ini[600];
	snprintf(ini, sizeof(ini), "%s/device_config.ini", root);
	(void)config_init(ini);
	// the tree root, the tail stripped the same way card_root() does
	char tree_setting[560];
	snprintf(tree_setting, sizeof(tree_setting), "%s/.ampguest", root);
	config_set("applemusic", "translate_root", tree_setting);

	// The device's own case: a tree update must keep the sign-in. Seed the
	// account's data/ so the fetch's keep-and-return path is exercised.
	const char *seed = getenv("AMPFETCH_SEED");
	if (seed && seed[0]) {
		char ampdir[600], data_dir[600];
		snprintf(ampdir, sizeof(ampdir), "%s/.ampguest", root);
		snprintf(data_dir, sizeof(data_dir), "%s/data", ampdir);
		assert(mkdir(ampdir, 0755) == 0 || errno == EEXIST);
		assert(mkdir(data_dir, 0755) == 0 || errno == EEXIST);
		copy_tree(seed, data_dir);
		printf("seeded data/ from %s (%llu bytes)\n", seed,
			   du_bytes(data_dir));
	}

	struct timeval tv0, tv1;
	gettimeofday(&tv0, NULL);
	assert(ampguest_fetch_start());

	char error[96] = "";
	for (;;) {
		int progress = ampguest_progress();
		char guest_error[96];
		if (ampguest_take_result(guest_error, sizeof(guest_error))) {
			snprintf(error, sizeof(error), "%s", guest_error);
			break;
		}
		printf("\rfetching: %d%%        ", progress < 0 ? 0 : progress);
		usleep(500 * 1000);
	}
	gettimeofday(&tv1, NULL);
	double secs = (double)(tv1.tv_sec - tv0.tv_sec) +
				  (double)(tv1.tv_usec - tv0.tv_usec) / 1e6;
	printf("\n");
	if (error[0]) {
		fprintf(stderr, "ampguest fetch FAILED: %s\n", error);
		return 1;
	}
	printf("fetch OK in %.1f s\n", secs);

	// The markers the spawn demands, and the sizes.
	struct stat st;
	const char *parts[] = {"system/bin/linker", "system/bin/ampdaemon-auth",
						   "qemu-arm"};
	unsigned long long tree_bytes = 0;
	char tree[600];
	snprintf(tree, sizeof(tree), "%s/.ampguest", root);
	tree_bytes = du_bytes(tree);
	for (size_t i = 0; i < sizeof(parts) / sizeof(*parts); i++) {
		char marker[700];
		snprintf(marker, sizeof(marker), "%s/%s", tree, parts[i]);
		assert(stat(marker, &st) == 0 && S_ISREG(st.st_mode));
		printf("  %-28s %ld bytes\n", parts[i], (long)st.st_size);
	}
	printf("tree: %llu bytes under %s\n", tree_bytes, tree);

	// The account's data/ survived the update.
	if (seed && seed[0]) {
		char data_dir[600];
		snprintf(data_dir, sizeof(data_dir), "%s/data", tree);
		assert(stat(data_dir, &st) == 0 && S_ISDIR(st.st_mode));
		printf("data/ preserved: %llu bytes\n", du_bytes(data_dir));
	}

	// The archive's daemon is the spawn's source until the firmware's copy
	// replaces it -- exercise the sync the spawn would run.
	assert(ampguest_sync_daemon());
	char daemon_path[700];
	snprintf(daemon_path, sizeof(daemon_path), "%s/system/bin/ampdaemon-auth", tree);
	assert(stat(daemon_path, &st) == 0);
	printf("daemon after sync: %ld bytes\n", (long)st.st_size);

	printf("AMP_HOST_TREE=%s\n", root);
	printf("ampguest fetch test passed\n");
	return 0;
}
