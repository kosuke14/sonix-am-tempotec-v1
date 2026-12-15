#include "amplocal.h"

#include "ampguest.h"
#include "fairplay_native.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/net/http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <malloc.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>

// The translated FairPlay decrypt side plus the 3.6.0 auth side, now one
// guest process: the 3.6.0 FootHill runtime builds the persistent key and
// decrypt context itself, then decrypts samples. One listener thread owns
// the decrypt port and the daemon's pipes; the player's WV2D client
// (ampwrapper.c) points at 127.0.0.1 and nothing else changes.
//
// The daemons run two processes deep: qemu-arm execs the guest binaries, and
// the auth one re-execs the Android dynamic linker. Both live inside the
// guest tree the user assembled; only qemu and the tree live on the card
// root. Frames (both sides) are the 20-byte WV2I envelopes; batch payloads
// are byte-identical, so the relay re-encodes only the header.

// ---------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------

// One guest daemon: pipes, pid, health. The two Apple generations must never
// share a process (their ICU singletons fight), so each channel spawns its
// own.
typedef struct {
	int stdin_fd;  // WV2I pipe to the guest, -1 when not spawned
	int stdout_fd;
	pid_t pid;
	bool ok; // OpHealth passed after last spawn
	const char *death_kind; // how the last child died, for the caller's error
	long used_ms;
	int log_fd; // the guest's stderr + death notes, -1 when not spawned
} amp_channel_t;

typedef struct {
	int listen_fd; // decrypt-port listener, -1 when not translating
	amp_channel_t dec;
	amp_channel_t auth;
	char guest_root[300]; // where qemu-arm and the system/ tree live
	int idle_secs; // [applemusic] translate_idle_secs
	char last_error[192];
	bool error_reported;
	pthread_t thread;
	bool thread_started;
	pthread_mutex_t lock;      // state + spawn
	pthread_mutex_t auth_io;   // serializes auth-channel round trips
	bool lease_active;         // a playback lease was taken and not ended
} amp_local_state_t;

static amp_local_state_t s_local = {
	.listen_fd = -1,
	.dec = {-1, -1, -1, false, 0, -1},
	.auth = {-1, -1, -1, false, 0, -1}};

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void be32_put(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t be32_get(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool read_exact_fd(int fd, void *buf, size_t len) {
	uint8_t *p = buf;
	size_t got = 0;
	while (got < len) {
		ssize_t n = read(fd, p + got, len - got);
		if (n <= 0) {
			return false;
		}
		got += (size_t)n;
	}
	return true;
}

static bool write_exact_fd(int fd, const void *buf, size_t len) {
	const uint8_t *p = buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);
		if (n <= 0) {
			return false;
		}
		done += (size_t)n;
	}
	return true;
}

// One line into the guest's log, from the player side: spawn decisions and
// death notices share the file the daemon's stderr already writes.
static void guest_logf(amp_channel_t *ch, const char *fmt, ...) {
	if (ch->log_fd < 0) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	char line[200];
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if (write(ch->log_fd, line, (size_t)n) < 0) {
			// the log is best effort; a full card must not fail the round trip
		}
	}
}

// The child's exit status, if it has exited; logs and returns the raw status.
// What a dead guest's exit teaches the log, and the caller's error: 0xb =
// SIGSEGV is a boot-time crash, not a pipe problem, and the two deserve
// different words.
static const char *death_kind(int status) {
	if (WIFSIGNALED(status)) {
		switch (WTERMSIG(status)) {
		case SIGSEGV: return "amp_guest_crashed";
		case SIGBUS: return "amp_guest_crashed";
		case SIGKILL: return "amp_guest_low_memory";
		case SIGABRT: return "amp_guest_abort";
		default: return "amp_guest_crashed";
		}
	}
	return NULL; // a clean exit or a live child: no signal to report
}

static int guest_reap_if_dead(amp_channel_t *ch) {
	int status = -1;
	if (ch->pid > 0) {
		// wait4, not waitpid: the child's ru_maxrss rides the same call.
		// A spawn the kernel killed leaves no word of its own, and its peak
		// RSS is the one honest number for "how far did it get" -- against
		// MemAvailable at spawn time it separates "the memory ran out"
		// from "the boot crashed on its way in".
		struct rusage ru;
		memset(&ru, 0, sizeof(ru));
		if (wait4(ch->pid, &status, WNOHANG, &ru) == ch->pid) {
			guest_logf(ch, "player: guest pid %d exited status=0x%x rss=%ldkB\n",
					   (int)ch->pid, status, ru.ru_maxrss);
			ch->death_kind = death_kind(status);
			ch->pid = -1;
			ch->ok = false;
			close(ch->stdin_fd);
			close(ch->stdout_fd);
			ch->stdin_fd = -1;
			ch->stdout_fd = -1;
			return status;
		}
	}
	return -1;
}

// A guest daemon's one-second watchdog keeps a dead guest from wedging a
// round trip: polls instead of blocking forever.
static bool wait_readable(amp_channel_t *ch, int timeout_ms) {
	struct pollfd pfd = {.fd = ch->stdout_fd, .events = POLLIN, .revents = 0};
	for (int slept = 0; slept < timeout_ms; slept += 250) {
		int r = poll(&pfd, 1, 250);
		if (r > 0) {
			return true;
		}
		if (r < 0 && errno != EINTR) {
			return false;
		}
		if (guest_reap_if_dead(ch) >= 0) {
			return false; // died while we waited
		}
	}
	return (pfd.revents & POLLIN) != 0;
}

// ---------------------------------------------------------------------------
// guest daemon lifecycle
// ---------------------------------------------------------------------------

static void channel_kill_locked(amp_channel_t *ch) {
	if (ch->pid > 0) {
		// Politely: the daemon exits when stdin closes. SIGKILL only after
		// a grace beat so the FootHill state gets to flush its db.
		close(ch->stdin_fd);
		close(ch->stdout_fd);
		kill(ch->pid, SIGTERM);
		int status = 0;
		struct rusage ru;
		memset(&ru, 0, sizeof(ru));
		for (int i = 0; i < 10; i++) {
			if (wait4(ch->pid, &status, WNOHANG, &ru) != 0) {
				guest_logf(ch, "player: killed guest pid %d status=0x%x rss=%ldkB\n",
						   (int)ch->pid, status, ru.ru_maxrss);
				ch->death_kind = death_kind(status);
				break;
			}
			struct timespec t = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};
			nanosleep(&t, NULL);
		}
		kill(ch->pid, SIGKILL);
		waitpid(ch->pid, NULL, WNOHANG);
	}
	ch->pid = -1;
	ch->stdin_fd = -1;
	ch->stdout_fd = -1;
	ch->ok = false;
	if (ch->log_fd >= 0) {
		close(ch->log_fd);
		ch->log_fd = -1;
	}
}

// Spawns qemu-arm with stdio pipes. The guest tree layout under guest_root:
//   qemu-arm             the statically linked user-mode emulator
//   system/bin/linker    Android's dynamic linker (arm)
//   system/bin/ampdaemon-auth     our auth daemon (3.6.0 set, dynamic)
//   system/lib lib36 lib65        the two Apple generations + API-24 closure
//   data/                the daemons' writable base (created here)
//
// The player starts only the auth daemon: sign-in, tokens, the playback
// dispatch, getPersistentKey and the sample batch all live in its 3.6.0
// runtime. The static guest-loader branch below is kept for standalone
// diagnostics; no player path takes it.
static bool daemon_spawn_locked(amp_channel_t *ch, bool auth_mode) {
	char daemon_path[400], libs_arg[400], data_dir[340];
	const char *daemon_name = auth_mode ? "ampdaemon-auth" : "ampdaemon-static";
	snprintf(daemon_path, sizeof(daemon_path), "%.280s/system/bin/%.24s", s_local.guest_root,
			 daemon_name);
	if (auth_mode) {
		// The firmware outranks the tree: a release that ships a newer auth
		// daemon upgrades the card's copy here, without a tree refetch.
		ampguest_sync_daemon();
	}
	if (access(daemon_path, X_OK) != 0) {
		snprintf(s_local.last_error, sizeof(s_local.last_error), "amp_guest_tree_missing");
		return false;
	}
	snprintf(libs_arg, sizeof(libs_arg), "%.280s/system/lib36", s_local.guest_root);
	snprintf(data_dir, sizeof(data_dir), "mkdir -p %.280s/data", s_local.guest_root);
	if (system(data_dir) != 0) {
		snprintf(s_local.last_error, sizeof(s_local.last_error), "amp_guest_data_failed");
		return false;
	}

	int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1};
	if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
		snprintf(s_local.last_error, sizeof(s_local.last_error), "amp_guest_pipe_failed");
		return false;
	}

	char qemu_path[400];
	snprintf(qemu_path, sizeof(qemu_path), "%.280s/qemu-arm", s_local.guest_root);
	// The diagnostic build (stage markers before anything else prints) wins
	// when present: on a device that dies with no voice at all, the markers
	// are the difference between a bug report and a shrug.
	char diag_path[400];
	snprintf(diag_path, sizeof(diag_path), "%.280s/qemu-arm-diag", s_local.guest_root);
	if (access(diag_path, F_OK) == 0) {
		// A copy that arrived over MTP lost its exec bit; restore it, since
		// the whole point of this binary is that it runs.
		chmod(diag_path, 0755);
		snprintf(qemu_path, sizeof(qemu_path), "%s", diag_path);
	}

	// The guest's stderr is the only window into a guest that died on the
	// device (no console there): qemu's own boot log, the daemon's voice and
	// our death notes all land in data/guest-<mode>.log. The log is append
	// with a small tail kept: a spawn that dies silently -- the kernel's OOM
	// kill leaves no word of its own -- must still be comparable against the
	// spawn before it, whose MemAvailable is the one number that explains it.
	char log_path[420];
	snprintf(log_path, sizeof(log_path), "%.280s/data/guest-%s.log", s_local.guest_root,
			 auth_mode ? "auth" : "decrypt");
	int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (log_fd >= 0) {
		struct stat log_st;
		if (fstat(log_fd, &log_st) == 0 && log_st.st_size > 16 * 1024) {
			// keep the last 8 KB: read them, rewrite the file whole
			char tail[8192];
			off_t keep = 8192;
			lseek(log_fd, -keep, SEEK_END);
			ssize_t got = read(log_fd, tail, sizeof(tail));
			if (got > 0) {
				char *line = memchr(tail, '\n', (size_t)got);
				if (line) {
					lseek(log_fd, 0, SEEK_SET);
					if (ftruncate(log_fd, 0) == 0) {
						if (write(log_fd, line + 1, (size_t)(got - (line + 1 - tail))) < 0) {
							// the log is best effort
						}
					}
				}
			}
			lseek(log_fd, 0, SEEK_END);
		}
	}
	// Read before fork: config takes a lock the child must never touch.
	// Strace and the page dump are a diagnostic costume and cost real memory
	// and card I/O; the device runs them only when asked for by name. The
	// default was 1 once -- which is why every fresh install booted the
	// engine in its heaviest clothes and died quietly at 17 MB free.
	int debug = (int)config_get_int("applemusic", "translate_debug", 0);
	// The freed arenas go back to the OS before the child is asked to live:
	// the GUI and the decoders park megabytes in glibc's arenas that the
	// spawn needs more than they do.
	malloc_trim(0);
	if (log_fd >= 0) {
		char stamp[20];
		time_t now = time(NULL);
		strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&now));
		long avail_kb = 0;
		FILE *mem = fopen("/proc/meminfo", "r");
		if (mem) {
			char line[100];
			while (fgets(line, sizeof(line), mem)) {
				if (sscanf(line, "MemAvailable: %ld kB", &avail_kb) == 1) {
					break;
				}
			}
			fclose(mem);
		}
		dprintf(log_fd, "spawn %s %s daemon=%s mem_avail=%ldkB debug=%d\n", stamp,
				auth_mode ? "auth" : "decrypt", daemon_path, avail_kb, debug);
	}

	pid_t pid = fork();
	if (pid < 0) {
		if (log_fd >= 0) {
			close(log_fd);
		}
		close(in_pipe[0]);
		close(in_pipe[1]);
		close(out_pipe[0]);
		close(out_pipe[1]);
		snprintf(s_local.last_error, sizeof(s_local.last_error), "amp_guest_fork_failed");
		return false;
	}
	if (pid == 0) {
		// The child: translated guest. It must lose every OOM race against
		// the player, own no controlling terminal, and die with us.
		setsid();
		FILE *adj = fopen("/proc/self/oom_score_adj", "w");
		if (adj) {
			fprintf(adj, "300");
			fclose(adj);
		}
		dup2(in_pipe[0], STDIN_FILENO);
		dup2(out_pipe[1], STDOUT_FILENO);
		if (log_fd >= 0) {
			dup2(log_fd, STDERR_FILENO);
		} else {
			int devnull = open("/dev/null", O_WRONLY);
			if (devnull >= 0) {
				dup2(devnull, STDERR_FILENO);
				if (devnull > 2) {
					close(devnull);
				}
			}
		}
		// All guest-side paths are host paths: qemu-user passes syscalls
		// straight through, so the daemons read the tree and the data base
		// exactly as laid out on the card.
		char base[340];
		snprintf(base, sizeof(base), "%.280s/data", s_local.guest_root);
		setenv("AMP_BASE_DIR", base, 1);
		setenv("ANDROID_DATA", base, 1);
		setenv("ANDROID_ROOT", "/system", 1);
		// The mipsel host has 2 GiB of user space and the ARM commpage lives
		// at guest 0xffff0000: left to its own devices qemu maps it identity
		// and dies with "Allocating guest commpage: Cannot allocate memory"
		// before the daemon says a word. -B shifts the guest window so the
		// commpage wraps into free host space at 0x9ff0000 while every guest
		// mapping stays under the 2 GiB line -- which the decrypt loader
		// makes tight: it places its libraries from guest 0x70000000, so the
		// base must stay under ~0x0be00000 for the top to fit, and above
		// qemu's own image and heap so nothing of ours is under it.
		if (auth_mode) {
			setenv("AMP_DYN_LINKER", "1", 1);
			setenv("LD_LIBRARY_PATH", "/system/lib36:/system/lib", 1);
			// The X1600 workaround: a daemon that segfaults at the same
			// mark on the real SoC boots fine on every other mipsel
			// environment, which points at the generated-code icache.
			// Single-step mode retires each translation before the next
			// runs -- a slow boot that survives the stale-cache window.
			if (config_get_int("applemusic", "translate_singlestep", 0) == 1) {
				setenv("QEMU_SINGLESTEP", "1", 1);
				dprintf(STDERR_FILENO, "env: QEMU_SINGLESTEP=1\n");
			}
			dprintf(STDERR_FILENO, "env: LD_LIBRARY_PATH=%s AMP_DYN_LINKER=1\n",
					getenv("LD_LIBRARY_PATH"));
			if (debug) {
				execl(qemu_path, "qemu-arm", "-B", "0x0a000000", "-L", s_local.guest_root,
					  "-strace", "-d", "page", daemon_path, libs_arg, "auth", (char *)NULL);
			} else {
				execl(qemu_path, "qemu-arm", "-B", "0x0a000000", "-L", s_local.guest_root,
					  daemon_path, libs_arg, "auth", (char *)NULL);
			}
		} else {
			setenv("AMP_GUEST_LOADER", "1", 1);
			char sys_arg[400];
			snprintf(sys_arg, sizeof(sys_arg), "%.280s/system", s_local.guest_root);
			dprintf(STDERR_FILENO, "env: AMP_GUEST_LOADER=1\n");
			if (debug) {
				execl(qemu_path, "qemu-arm", "-B", "0x0a000000", "-L", s_local.guest_root,
					  "-strace", "-d", "page", daemon_path, sys_arg, (char *)NULL);
			} else {
				execl(qemu_path, "qemu-arm", "-B", "0x0a000000", "-L", s_local.guest_root,
					  daemon_path, sys_arg, (char *)NULL);
			}
		}
		dprintf(STDERR_FILENO, "exec %s failed: %s\n", qemu_path, strerror(errno));
		_exit(127);
	}
	if (log_fd >= 0) {
		ch->log_fd = log_fd;
	}
	close(in_pipe[0]);
	close(out_pipe[1]);
	ch->pid = pid;
	ch->stdin_fd = in_pipe[1];
	ch->stdout_fd = out_pipe[0];
	ch->ok = false;
	ch->death_kind = NULL;
	ch->used_ms = now_ms();
	return true;
}

// One WV2I round trip to a daemon, no recovery. Returns the response payload
// or false (daemon dead / bad frame / timeout), filling error.
bool amplocal_init(void);

static bool daemon_round_trip_once(amp_channel_t *ch, int opcode, const uint8_t *payload,
								   size_t len, uint8_t **resp, size_t *resp_len, bool *ok,
								   int timeout_ms, char *error, size_t error_size) {
	if (ch->pid <= 0) {
		// The GUI can reach the auth channel before anything queued a track
		// (the sign-in is the first thing a fresh install does): make sure
		// the guest root is resolved before the spawn reads it.
		amplocal_init();
		// Sign-in, tokens, playback and FairPlay decryption all live in the
		// 3.6.0 auth daemon now; the 6.5.3 decrypt set is no longer built.
		if (!daemon_spawn_locked(ch, true)) {
			// The specific failure (tree missing, data dir, pipes, fork)
			// reaches the settings page instead of a generic wrapper.
			snprintf(error, error_size, "%s",
					 s_local.last_error[0] ? s_local.last_error : "amp_guest_spawn_failed");
			return false;
		}
	}
	if (len > 256u * 1024u * 1024u) {
		snprintf(error, error_size, "amp_frame_too_large");
		return false;
	}
	uint8_t head[20];
	memcpy(head, "WV2I", 4);
	head[4] = 0;
	head[5] = 1; // version
	head[6] = 0;
	head[7] = 1; // kind = request
	be32_put(head + 8, 1); // request id: one caller per channel at a time
	head[12] = (uint8_t)(opcode >> 8);
	head[13] = (uint8_t)opcode;
	head[14] = 0;
	head[15] = 0;
	be32_put(head + 16, (uint32_t)len);

	if (!write_exact_fd(ch->stdin_fd, head, sizeof(head)) ||
		(len && !write_exact_fd(ch->stdin_fd, payload, len))) {
		guest_logf(ch, "player: op %d write failed errno=%d\n", opcode, errno);
		guest_reap_if_dead(ch);
		snprintf(error, error_size, "amp_guest_write_failed");
		return false;
	}
	if (!wait_readable(ch, timeout_ms)) {
		guest_logf(ch, "player: op %d no response\n", opcode);
		snprintf(error, error_size, "amp_guest_no_response");
		return false;
	}
	if (!read_exact_fd(ch->stdout_fd, head, sizeof(head)) ||
		memcmp(head, "WV2I", 4) != 0) {
		snprintf(error, error_size, "amp_guest_bad_frame");
		return false;
	}
	uint32_t rlen = be32_get(head + 16);
	if (rlen > 256u * 1024u * 1024u) {
		snprintf(error, error_size, "amp_guest_bad_frame");
		return false;
	}
	uint8_t *body = malloc(rlen ? rlen : 1);
	if (!body) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	if (rlen && !read_exact_fd(ch->stdout_fd, body, rlen)) {
		free(body);
		snprintf(error, error_size, "amp_guest_truncated");
		return false;
	}
	*ok = head[7] == 2 && rlen > 0 && body[0] == 0;
	*resp = body;
	*resp_len = rlen;
	ch->used_ms = now_ms();
	return true;
}

// The round trip a caller actually uses. A daemon can die between round
// trips -- the idle reaper, an OOM kill on a tight card, a crash -- and the
// first request after that reads as a broken pipe or a garbled frame, which
// the user would see as amp_guest_write_failed / amp_guest_bad_frame. Those
// are transport failures, not answers: kill whatever is left of the channel,
// spawn a fresh daemon, and ask once more before giving up. Genuine answers
// (daemon-reported errors, timeouts while the daemon is alive working) do
// not retry -- a slow op must not run twice.
static bool daemon_round_trip(amp_channel_t *ch, int opcode, const uint8_t *payload, size_t len,
							  uint8_t **resp, size_t *resp_len, bool *ok, int timeout_ms,
							  char *error, size_t error_size) {
	if (daemon_round_trip_once(ch, opcode, payload, len, resp, resp_len, ok, timeout_ms, error,
							   error_size)) {
		return true;
	}
	static const char *const transport[] = {
		"amp_guest_write_failed",
		"amp_guest_bad_frame",
		"amp_guest_truncated",
	};
	bool died = false;
	for (size_t i = 0; i < sizeof(transport) / sizeof(*transport); i++) {
		if (strcmp(error, transport[i]) == 0) {
			died = true;
			break;
		}
	}
	if (!died) {
		return false;
	}
	guest_logf(ch, "player: op %d died mid-flight (%s), respawning\n", opcode, error);
	channel_kill_locked(ch);
	if (!daemon_round_trip_once(ch, opcode, payload, len, resp, resp_len, ok, timeout_ms, error,
								error_size)) {
		// The second death names its cause: a child the kernel killed for
		// memory reads amp_guest_low_memory -- but only when the child
		// actually grew into the wall (its peak RSS near MemAvailable). A
		// segfault at 10 MB with 18 MB free is a boot crash, not memory
		// pressure, and deserves its own word.
		long avail_kb = -1;
		FILE *mem = fopen("/proc/meminfo", "r");
		if (mem) {
			char line[100];
			while (fgets(line, sizeof(line), mem)) {
				if (sscanf(line, "MemAvailable: %ld kB", &avail_kb) == 1) {
					break;
				}
			}
			fclose(mem);
		}
		if (ch->death_kind && strcmp(ch->death_kind, "amp_guest_low_memory") == 0 &&
			avail_kb >= 0) {
			// SIGKILL: only blame memory when the peak nearly filled it
			// (the rusage of the killed child rode the kill path's wait)
			snprintf(error, error_size, "amp_guest_low_memory");
		} else if (ch->death_kind) {
			snprintf(error, error_size, "%s", ch->death_kind);
		}
		return false;
	}
	error[0] = '\0';
	return true;
}

// ---------------------------------------------------------------------------
// the auth channel (sign-in, tokens, playback dispatch)
// ---------------------------------------------------------------------------

static const char *auth_error_text(const uint8_t *resp, size_t len) {
	static char text[192];
	if (!resp || len < 2) {
		return "amp_auth_failed";
	}
	size_t n = len - 1 < sizeof(text) - 1 ? len - 1 : sizeof(text) - 1;
	memcpy(text, resp + 1, n);
	text[n] = '\0';
	return text;
}

// Parses the OpMe field list (state=/apple_id=/storefront=/dsid=/...).
// The reply carries the envelope's status byte at [0] -- daemon_round_trip's
// `ok` has already checked it -- so the fields start at [1]. Every OpMe
// parse failed while the parser demanded "state=" at [0]; the sign-in flow
// never got past its first poll.
static bool me_from_payload(const uint8_t *payload, size_t len, amplocal_me_t *out) {
	memset(out, 0, sizeof(*out));
	if (len < 8 || memcmp(payload + 1, "state=", 6) != 0) {
		return false;
	}
	const char *p = (const char *)payload + 1;
	const char *end = p + len - 1;
	while (p < end) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
		const char *eq = memchr(p, '=', line_len ? line_len : 1);
		if (eq && eq < p + line_len) {
			size_t key_len = (size_t)(eq - p);
			size_t val_len = line_len - key_len - 1;
			const char *val = eq + 1;
			if (key_len == 5 && !memcmp(p, "state", 5)) {
				snprintf(out->state, sizeof(out->state), "%.*s", (int)val_len, val);
				out->authenticated = strstr(out->state, "authenticated") != NULL;
			} else if (key_len == 8 && !memcmp(p, "apple_id", 8)) {
				snprintf(out->apple_id, sizeof(out->apple_id), "%.*s", (int)val_len, val);
			} else if (key_len == 10 && !memcmp(p, "storefront", 10)) {
				snprintf(out->storefront, sizeof(out->storefront), "%.*s", (int)val_len, val);
			} else if (key_len == 4 && !memcmp(p, "dsid", 4)) {
				snprintf(out->dsid, sizeof(out->dsid), "%.*s", (int)val_len, val);
			} else if (key_len == 9 && !memcmp(p, "dev_token", 9)) {
				snprintf(out->dev_token, sizeof(out->dev_token), "%.*s", (int)val_len, val);
			} else if (key_len == 16 && !memcmp(p, "music_user_token", 16)) {
				snprintf(out->music_user_token, sizeof(out->music_user_token), "%.*s",
						 (int)val_len, val);
			}
		}
		p += line_len + (nl ? 1 : 0);
	}
	return out->state[0] != '\0';
}

// Drives a started login flow to a terminal state. The flow runs at TCG
// speed and may park for a 2FA code; the cadence is gentle and the cap is
// generous but finite -- a wrong password loops inside Apple's flow forever,
// and this timeout is what turns that into an honest failure.
static amplocal_login_result_t auth_wait_settled(char *error, size_t error_size) {
	for (int i = 0; i < 800; i++) { // 800 x 300ms = 4 minutes
		uint8_t *resp = NULL;
		size_t resp_len = 0;
		bool ok = false;
		char err[192] = "";
		if (!daemon_round_trip(&s_local.auth, 13 /* OpMe */, NULL, 0, &resp, &resp_len, &ok,
							   30000, err, sizeof(err))) {
			snprintf(error, error_size, "%s", err);
			return AMPLOCAL_LOGIN_FAILED;
		}
		// The login worker runs at TCG speed: while it works, OpMe answers
		// a one-byte "poll again" marker instead of a snapshot.
		if (ok && resp_len == 2 && resp[1] == 'p') {
			free(resp);
			struct timespec t = {.tv_sec = 0, .tv_nsec = 300 * 1000 * 1000};
			nanosleep(&t, NULL);
			continue;
		}
		amplocal_me_t me;
		bool parsed = ok && me_from_payload(resp, resp_len, &me);
		free(resp);
		if (parsed) {
			if (!me.authenticated && strcmp(me.state, "in_progress") == 0) {
				struct timespec t = {.tv_sec = 0, .tv_nsec = 300 * 1000 * 1000};
				nanosleep(&t, NULL);
				continue;
			}
			if (strcmp(me.state, "awaiting_2fa") == 0) {
				return AMPLOCAL_LOGIN_2FA;
			}
			if (me.authenticated) {
				return AMPLOCAL_LOGIN_OK;
			}
			// failed: the error text came in the snapshot's error field,
			// which me_from_payload does not carry; keep it generic.
			snprintf(error, error_size, "amp_login_failed");
			return AMPLOCAL_LOGIN_FAILED;
		}
		snprintf(error, error_size, "amp_login_failed");
		return AMPLOCAL_LOGIN_FAILED;
	}
	snprintf(error, error_size, "amp_login_timeout");
	return AMPLOCAL_LOGIN_FAILED;
}

amplocal_login_result_t amplocal_signin(const char *username, const char *password,
										char *error, size_t error_size) {
	if (!username || !password || !username[0] || !password[0]) {
		snprintf(error, error_size, "amp_bad_credentials");
		return AMPLOCAL_LOGIN_FAILED;
	}
	size_t user_len = strlen(username), pass_len = strlen(password);
	size_t len = 4 + user_len + pass_len;
	uint8_t *payload = malloc(len);
	if (!payload) {
		snprintf(error, error_size, "amp_out_of_memory");
		return AMPLOCAL_LOGIN_FAILED;
	}
	payload[0] = (uint8_t)(user_len >> 8);
	payload[1] = (uint8_t)user_len;
	payload[2] = (uint8_t)(pass_len >> 8);
	payload[3] = (uint8_t)pass_len;
	memcpy(payload + 4, username, user_len);
	memcpy(payload + 4 + user_len, password, pass_len);

	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	char err[192] = "";
	bool sent = daemon_round_trip(&s_local.auth, 11 /* OpLogin */, payload, len, &resp,
								  &resp_len, &ok, 30000, err, sizeof(err));
	free(payload);
	if (!sent) {
		pthread_mutex_unlock(&s_local.auth_io);
		snprintf(error, error_size, "%s", err);
		return AMPLOCAL_LOGIN_FAILED;
	}
	amplocal_login_result_t r = AMPLOCAL_LOGIN_FAILED;
	if (ok) {
		r = auth_wait_settled(error, error_size);
	} else {
		snprintf(error, error_size, "%s", auth_error_text(resp, resp_len));
	}
	free(resp);
	pthread_mutex_unlock(&s_local.auth_io);
	return r;
}

amplocal_login_result_t amplocal_2fa(const char *code, char *error, size_t error_size) {
	if (!code || !code[0]) {
		snprintf(error, error_size, "amp_bad_credentials");
		return AMPLOCAL_LOGIN_FAILED;
	}
	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	char err[192] = "";
	if (!daemon_round_trip(&s_local.auth, 12 /* Op2FA */, (const uint8_t *)code,
						   strlen(code), &resp, &resp_len, &ok, 30000, err, sizeof(err))) {
		pthread_mutex_unlock(&s_local.auth_io);
		snprintf(error, error_size, "%s", err);
		return AMPLOCAL_LOGIN_FAILED;
	}
	amplocal_login_result_t r = AMPLOCAL_LOGIN_FAILED;
	if (ok) {
		r = auth_wait_settled(error, error_size);
	} else {
		snprintf(error, error_size, "%s", auth_error_text(resp, resp_len));
	}
	free(resp);
	pthread_mutex_unlock(&s_local.auth_io);
	return r;
}

bool amplocal_logout(char *error, size_t error_size) {
	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	char err[192] = "";
	bool sent = daemon_round_trip(&s_local.auth, 14 /* OpLogout */, NULL, 0, &resp, &resp_len,
								  &ok, 30000, err, sizeof(err));
	if (sent && !ok) {
		snprintf(error, error_size, "%s", auth_error_text(resp, resp_len));
	}
	pthread_mutex_unlock(&s_local.auth_io);
	free(resp);
	if (!sent) {
		snprintf(error, error_size, "%s", err);
		return false;
	}
	return ok;
}

bool amplocal_me(amplocal_me_t *out, char *error, size_t error_size) {
	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	char err[192] = "";
	bool sent = daemon_round_trip(&s_local.auth, 13 /* OpMe */, NULL, 0, &resp, &resp_len, &ok,
								  30000, err, sizeof(err));
	pthread_mutex_unlock(&s_local.auth_io);
	if (!sent) {
		snprintf(error, error_size, "%s", err);
		return false;
	}
	bool parsed = ok && me_from_payload(resp, resp_len, out);
	free(resp);
	if (!parsed) {
		snprintf(error, error_size, "amp_me_failed");
		return false;
	}
	return true;
}

// The playback dispatch for one track: the raw MZ dispatch JSON, malloc'd,
// owned by the caller. amphls.c picks the master playlist URL out of
// songList[0]. False on refusal, with the reason in `error`.
//
// Weak on purpose: the on-device dispatch needs the guest daemon, which no
// test environment has. test_ampstream.c overrides it with a stand-in that
// answers from a mock server, and the strong definition wins the link.
__attribute__((weak)) bool amplocal_playback(const char *adam_id, char **body, size_t *body_len,
											 char *error, size_t error_size) {
	if (!adam_id || !adam_id[0]) {
		snprintf(error, error_size, "amp_bad_adam_id");
		return false;
	}
	size_t adam_len = strlen(adam_id);
	uint8_t *payload = malloc(2 + adam_len);
	if (!payload) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	payload[0] = (uint8_t)(adam_len >> 8);
	payload[1] = (uint8_t)adam_len;
	memcpy(payload + 2, adam_id, adam_len);

	// The dispatch is a full PurchaseRequest round trip at TCG speed: the
	// wait is minutes, not seconds.
	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	char err[192] = "";
	bool sent = daemon_round_trip(&s_local.auth, 15 /* OpPlayback */, payload, 2 + adam_len,
								  &resp, &resp_len, &ok, 240000, err, sizeof(err));
	free(payload);
	pthread_mutex_unlock(&s_local.auth_io);
	if (!sent) {
		snprintf(error, error_size, "%s", err);
		return false;
	}
	if (!ok) {
		snprintf(error, error_size, "%s", auth_error_text(resp, resp_len));
		free(resp);
		return false;
	}
	*body_len = resp_len - 1;
	*body = malloc(*body_len + 1);
	if (!*body) {
		free(resp);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	memcpy(*body, resp + 1, *body_len);
	(*body)[*body_len] = '\0';
	free(resp);
	return true;
}

// ---------------------------------------------------------------------------
// the Apple FPS key exchange (the one thing the guest cannot do alone)
// ---------------------------------------------------------------------------

// Asks the daemon's 3.6.0 FootHill runtime for the track's persistent key.
// The daemon runs the whole SPC/CKC exchange against Apple's FPS endpoint
// itself, then caches the context by adam/uri, so this is a no-op round trip
// once the track is warm. The returned base64 contentKey is unwrapped and the
// samples are decrypted natively on the player (fairplay_native.c).
// daemon payload: adam_len u16 + uri_len u16 + labels.
static bool fairplay_prepare(const char *adam_id, const char *key_uri, char *key_out,
							 size_t key_out_size, char *error, size_t error_size) {
	size_t adam_len = strlen(adam_id), uri_len = strlen(key_uri);
	size_t len = 4 + adam_len + uri_len;
	uint8_t *payload = malloc(len);
	if (!payload) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	payload[0] = (uint8_t)(adam_len >> 8);
	payload[1] = (uint8_t)adam_len;
	payload[2] = (uint8_t)(uri_len >> 8);
	payload[3] = (uint8_t)uri_len;
	memcpy(payload + 4, adam_id, adam_len);
	memcpy(payload + 4 + adam_len, key_uri, uri_len);

	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	bool sent = daemon_round_trip(&s_local.auth, 16 /* OpFairPlay */, payload, len, &resp,
								  &resp_len, &ok, 120000, error, error_size);
	free(payload);
	if (!sent) {
		return false;
	}
	if (!ok) {
		snprintf(error, error_size, "%.*s", (int)(resp_len > 1 ? resp_len - 1 : 0),
				 resp ? (const char *)resp + 1 : "");
		free(resp);
		return false;
	}
	size_t n = resp_len > 1 ? resp_len - 1 : 0;
	if (n >= key_out_size) {
		n = key_out_size - 1;
	}
	memcpy(key_out, resp + 1, n);
	key_out[n] = '\0';
	free(resp);
	return true;
}

// The device_infos[8] string the daemon's Apple client presents. The wrapper
// honours AMP_DEVICE_INFO (slash-separated, AndroidID last); the stock value
// matches AMP_FP_DEVICE_ID.
static const char *fp_device_id(size_t *out_len) {
	const char *info = getenv("AMP_DEVICE_INFO");
	const char *id = AMP_FP_DEVICE_ID;
	if (info && info[0]) {
		const char *slash = strrchr(info, '/');
		if (slash && slash[1]) {
			id = slash + 1;
		}
	}
	size_t n = strlen(id);
	if (n < 8 || n > 80) {
		id = AMP_FP_DEVICE_ID;
		n = strlen(id);
	}
	*out_len = n;
	return id;
}

typedef struct {
	bool valid;
	char adam[40];
	char uri[600];
	amp_fp_key_t key;
} fp_key_cache_t;

static fp_key_cache_t s_fp_cache;

// ---------------------------------------------------------------------------
// the WV2D listener: batches in, plaintexts out
// ---------------------------------------------------------------------------

// daemon request payload: adam_len u16 + uri_len u16 + count u32 + table +
// labels + concatenated ciphertext (identical to the WV2D batch).
// The auth channel carries sign-in, playback and FairPlay on one guest
// process; the caller serializes all of them through auth_io.
static bool relay_batch_locked(const uint8_t *payload, size_t len, uint8_t **resp,
							   size_t *resp_len, char *error, size_t error_size) {
	if (len < 4) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}
	size_t adam_len = (payload[0] << 8) | payload[1];
	size_t uri_len = (payload[2] << 8) | payload[3];
	if (4 + adam_len + uri_len > len) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}
	char adam_id[40], key_uri[600];
	if (adam_len >= sizeof(adam_id) || uri_len >= sizeof(key_uri)) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}
	memcpy(adam_id, payload + 4, adam_len);
	adam_id[adam_len] = '\0';
	memcpy(key_uri, payload + 4 + adam_len, uri_len);
	key_uri[uri_len] = '\0';

	// Parse the batch: count u32 + per-sample u32 lengths + concatenated
	// ciphertext, after the labels.
	size_t at = 4 + adam_len + uri_len;
	if (at + 4 > len) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}
	uint32_t count = be32_get(payload + at);
	at += 4;
	if (count == 0 || count > 1024 || at + (size_t)count * 4 > len) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}
	const uint8_t *table = payload + at;
	at += (size_t)count * 4;
	size_t total = 0;
	for (uint32_t i = 0; i < count; i++) {
		size_t n = be32_get(table + (size_t)i * 4);
		if (n > len - at - total) {
			snprintf(error, error_size, "amp_invalid_batch");
			return false;
		}
		total += n;
	}
	if (at + total != len) {
		snprintf(error, error_size, "amp_invalid_batch");
		return false;
	}

	// Key first, then the batch. The first fragment's samples carry the
	// public prefetch description; the daemon fetches that key like any
	// other, so every fragment rides this path. Once unwrapped, the key is
	// cached by (adam, uri) and later batches skip the daemon round trip.
	if (!s_fp_cache.valid || strcmp(s_fp_cache.adam, adam_id) != 0 ||
		strcmp(s_fp_cache.uri, key_uri) != 0) {
		fprintf(stderr, "door: fairplay %s %.60s\n", adam_id, key_uri);
		char key_text[1024];
		if (!fairplay_prepare(adam_id, key_uri, key_text, sizeof(key_text), error, error_size)) {
			return false;
		}
		size_t dev_len = 0;
		const char *dev = fp_device_id(&dev_len);
		if (!amp_fp_derive_key_text(key_text, strlen(key_text), (const uint8_t *)dev, dev_len,
									NULL, &s_fp_cache.key)) {
			snprintf(error, error_size, "amp_fairplay_unwrap_failed");
			return false;
		}
		snprintf(s_fp_cache.adam, sizeof(s_fp_cache.adam), "%s", adam_id);
		snprintf(s_fp_cache.uri, sizeof(s_fp_cache.uri), "%s", key_uri);
		s_fp_cache.valid = true;
		fprintf(stderr, "door: fairplay native key sel=%d verified=%d uri=%.60s\n",
				s_fp_cache.key.sel, s_fp_cache.key.verified, s_fp_cache.key.uri);
	}

	size_t out_len = 4 + (size_t)count * 4 + total;
	uint8_t *out = malloc(out_len);
	if (!out) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	be32_put(out, count);
	const uint8_t *src = payload + at;
	uint8_t *dst = out + 4 + (size_t)count * 4;
	for (uint32_t i = 0; i < count; i++) {
		size_t n = be32_get(table + (size_t)i * 4);
		be32_put(out + 4 + (size_t)i * 4, (uint32_t)n);
		memcpy(dst, src, n);
		amp_fp_decrypt_sample(&s_fp_cache.key, dst, n);
		src += n;
		dst += n;
	}
	*resp = out;
	*resp_len = out_len;
	return true;
}

static bool relay_batch(const uint8_t *payload, size_t len, uint8_t **resp, size_t *resp_len,
						char *error, size_t error_size) {
	pthread_mutex_lock(&s_local.auth_io);
	bool ok = relay_batch_locked(payload, len, resp, resp_len, error, error_size);
	pthread_mutex_unlock(&s_local.auth_io);
	return ok;
}

// One WV2D client connection (the player's ampwrapper opens one per stream).
static void serve_client(int fd) {
	for (;;) {
		uint8_t head[16];
		if (!read_exact_fd(fd, head, sizeof(head))) {
			return;
		}
		if (memcmp(head, "WV2D", 4) != 0) {
			return;
		}
		fprintf(stderr, "door: frame kind=%u len=%u\n",
				(unsigned)((head[6] << 8) | head[7]), (unsigned)be32_get(head + 12));
		uint16_t kind = (uint16_t)((head[6] << 8) | head[7]);
		uint32_t id = be32_get(head + 8);
		size_t plen = be32_get(head + 12);
		uint8_t *payload = malloc(plen ? plen : 1);
		if (!payload) {
			return;
		}
		if (plen && !read_exact_fd(fd, payload, plen)) {
			free(payload);
			return;
		}
		if (kind == 9) { // close
			free(payload);
			return;
		}
		uint16_t reply_kind = 2; // ok
		uint8_t *reply_payload = NULL;
		size_t reply_len = 0;
		if (kind != 1) {
			free(payload);
			continue; // not a batch: ignore
		}
		char error[192] = "";
		if (!relay_batch(payload, plen, &reply_payload, &reply_len, error, sizeof(error))) {
			reply_kind = 3; // error
			reply_payload = (uint8_t *)strdup(error);
			reply_len = strlen(error);
			if (!reply_payload) {
				free(payload);
				return;
			}
		}
		free(payload);

		uint8_t out[16];
		memcpy(out, "WV2D", 4);
		out[4] = 0;
		out[5] = 1;
		out[6] = 0;
		out[7] = (uint8_t)reply_kind;
		out[8] = (uint8_t)(id >> 24);
		out[9] = (uint8_t)(id >> 16);
		out[10] = (uint8_t)(id >> 8);
		out[11] = (uint8_t)id;
		be32_put(out + 12, (uint32_t)reply_len);
		if (!write_exact_fd(fd, out, sizeof(out)) ||
			(reply_len && !write_exact_fd(fd, reply_payload, reply_len))) {
			free(reply_payload);
			return;
		}
		free(reply_payload);
	}
}

static void *listener_main(void *arg) {
	(void)arg;
	for (;;) {
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept(s_local.listen_fd, (struct sockaddr *)&peer, &plen);
		if (fd < 0) {
			if (errno == EINTR) {
				continue;
			}
			return NULL; // listener closed: shutting down
		}
		// Only the player itself talks to us.
		if (ntohl(peer.sin_addr.s_addr) != INADDR_LOOPBACK) {
			fprintf(stderr, "door: refusing non-loopback peer\n");
			close(fd);
			continue;
		}
		fprintf(stderr, "door: accepted\n");
		pthread_mutex_lock(&s_local.lock);
		s_local.auth.used_ms = now_ms();
		pthread_mutex_unlock(&s_local.lock);
		serve_client(fd);
		close(fd);
		// The batch just finished: start the idle clock again.
		pthread_mutex_lock(&s_local.lock);
		s_local.auth.used_ms = now_ms();
		pthread_mutex_unlock(&s_local.lock);
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------

bool amplocal_init(void) {
	pthread_mutex_lock(&s_local.lock);
	if (s_local.listen_fd >= 0) {
		pthread_mutex_unlock(&s_local.lock);
		return true;
	}
	if (!ampguest_enabled()) {
		pthread_mutex_unlock(&s_local.lock);
		return false;
	}
	snprintf(s_local.guest_root, sizeof(s_local.guest_root), "%.280s",
			 config_get("applemusic", "translate_root", "/mnt/sd_0/.ampguest"));
	s_local.idle_secs = (int)config_get_int("applemusic", "translate_idle_secs", 300);
	if (s_local.idle_secs <= 0) {
		s_local.idle_secs = 300;
	}

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		pthread_mutex_unlock(&s_local.lock);
		return false;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	addr.sin_port = htons((uint16_t)config_get_int("applemusic", "decrypt_port", 10020));
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 2) != 0) {
		close(fd);
		pthread_mutex_unlock(&s_local.lock);
		return false;
	}
	s_local.listen_fd = fd;
	fprintf(stderr, "door: listening on 127.0.0.1:%u\n",
			(unsigned)ntohs(addr.sin_port));
	s_local.dec.used_ms = now_ms();
	s_local.auth.used_ms = now_ms();
	pthread_mutex_unlock(&s_local.lock);

	if (!s_local.thread_started) {
		if (pthread_create(&s_local.thread, NULL, listener_main, NULL) == 0) {
			s_local.thread_started = true;
		}
	}
	return true;
}

void amplocal_tick(void) {
	pthread_mutex_lock(&s_local.lock);
	if (s_local.listen_fd < 0) {
		pthread_mutex_unlock(&s_local.lock);
		return;
	}
	// Reap dead daemons quietly; the next use respawns them.
	if (s_local.dec.pid > 0 && waitpid(s_local.dec.pid, NULL, WNOHANG) != 0) {
		s_local.dec.pid = -1;
		s_local.dec.stdin_fd = -1;
		s_local.dec.stdout_fd = -1;
		s_local.dec.ok = false;
	}
	if (s_local.auth.pid > 0 && waitpid(s_local.auth.pid, NULL, WNOHANG) != 0) {
		s_local.auth.pid = -1;
		s_local.auth.stdin_fd = -1;
		s_local.auth.stdout_fd = -1;
		s_local.auth.ok = false;
	}
	// Idle kill: RAM is precious; after translate_idle_secs with no use,
	// close. The auth daemon holds the FootHill session cache on the card,
	// but that survives a kill -- only in-flight work is lost.
	long now = now_ms();
	if (s_local.dec.pid > 0 && s_local.idle_secs > 0 &&
		now - s_local.dec.used_ms > (long)s_local.idle_secs * 1000) {
		channel_kill_locked(&s_local.dec);
	}
	if (s_local.auth.pid > 0 && s_local.idle_secs > 0 &&
		now - s_local.auth.used_ms > (long)s_local.idle_secs * 1000) {
		channel_kill_locked(&s_local.auth);
	}
	pthread_mutex_unlock(&s_local.lock);
}

bool amplocal_lease_begin(const char *adam_id, char *error, size_t error_size) {
	if (!adam_id || !adam_id[0]) {
		snprintf(error, error_size, "amp_bad_adam_id");
		return false;
	}
	size_t adam_len = strlen(adam_id);
	uint8_t *payload = malloc(2 + adam_len);
	if (!payload) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	payload[0] = (uint8_t)(adam_len >> 8);
	payload[1] = (uint8_t)adam_len;
	memcpy(payload + 2, adam_id, adam_len);

	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	bool sent = daemon_round_trip(&s_local.auth, 18 /* OpLeaseBegin */, payload,
								  2 + adam_len, &resp, &resp_len, &ok, 300000, error,
								  error_size);
	if (sent && !ok && resp_len > 1) {
		snprintf(error, error_size, "%.*s", (int)(resp_len - 1), (const char *)resp + 1);
	}
	if (sent && ok) {
		s_local.lease_active = true;
	}
	free(payload);
	free(resp);
	pthread_mutex_unlock(&s_local.auth_io);
	return sent && ok;
}

void amplocal_lease_end(void) {
	char err[192];
	pthread_mutex_lock(&s_local.auth_io);
	if (!s_local.lease_active) {
		pthread_mutex_unlock(&s_local.auth_io);
		return;
	}
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	(void)!daemon_round_trip(&s_local.auth, 19 /* OpLeaseEnd */, NULL, 0, &resp,
							 &resp_len, &ok, 30000, err, sizeof(err));
	free(resp);
	s_local.lease_active = false;
	pthread_mutex_unlock(&s_local.auth_io);
}

bool amplocal_report_play(const char *adam_id, char *error, size_t error_size) {
	if (!adam_id || !adam_id[0]) {
		snprintf(error, error_size, "amp_bad_adam_id");
		return false;
	}
	size_t adam_len = strlen(adam_id);
	uint8_t *payload = malloc(2 + adam_len);
	if (!payload) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	payload[0] = (uint8_t)(adam_len >> 8);
	payload[1] = (uint8_t)adam_len;
	memcpy(payload + 2, adam_id, adam_len);

	pthread_mutex_lock(&s_local.auth_io);
	uint8_t *resp = NULL;
	size_t resp_len = 0;
	bool ok = false;
	bool sent = daemon_round_trip(&s_local.auth, 17 /* OpPlayActivity */, payload,
								  2 + adam_len, &resp, &resp_len, &ok, 120000, error,
								  error_size);
	if (sent && !ok && resp_len > 1) {
		snprintf(error, error_size, "%.*s", (int)(resp_len - 1), (const char *)resp + 1);
	}
	free(payload);
	free(resp);
	pthread_mutex_unlock(&s_local.auth_io);
	return sent && ok;
}

void amplocal_shutdown(void) {
	pthread_mutex_lock(&s_local.auth_io);
	bool lease = s_local.lease_active;
	if (lease) {
		// The lease outlives the process on Apple's side: stop it BEFORE the
		// daemon can die under this kill, or the account's other devices
		// stay locked out until the server's own expiry.
		uint8_t *resp = NULL;
		size_t resp_len = 0;
		bool ok = false;
		(void)!daemon_round_trip(&s_local.auth, 19 /* OpLeaseEnd */, NULL, 0, &resp,
								 &resp_len, &ok, 15000, NULL, 0);
		free(resp);
		s_local.lease_active = false;
	}
	pthread_mutex_unlock(&s_local.auth_io);
	pthread_mutex_lock(&s_local.lock);
	channel_kill_locked(&s_local.dec);
	channel_kill_locked(&s_local.auth);
	if (s_local.listen_fd >= 0) {
		shutdown(s_local.listen_fd, SHUT_RDWR);
		close(s_local.listen_fd);
		s_local.listen_fd = -1;
	}
	pthread_mutex_unlock(&s_local.lock);
}

bool amplocal_running(void) {
	pthread_mutex_lock(&s_local.lock);
	bool running = s_local.listen_fd >= 0 && s_local.auth.pid > 0;
	pthread_mutex_unlock(&s_local.lock);
	return running;
}
