/* The bridge for the obfuscated ADI core. All exports run Apple's own
 * ARM bytes through the minimal interpreter: the cores' address spaces
 * (globals, tables, and the pointer values loaded from them) are
 * coherent only inside the mapped ARM images, so the native-side
 * globals from a lift cannot be mixed in. The RetDec lift remains in
 * the tree as the semantic reference for the reviewed paths.
 *
 * One interpreter instance carries both images: libCoreADI at bias 0
 * (its entry offsets are the ones the reference analysis pinned) and
 * libstoreservicescore at AI_SSC_BASE. The SSC image's imports
 * (dlopen/dlsym/libc) bridge to the host through reserved stations; its
 * dlopen("libCoreADI.so") resolves inside the mapped core image, so
 * Apple's code calls Apple's code entirely inside the interpreter. */
#include "arminterp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char adi_arm_elf_data[];
extern const unsigned char adi_arm_elf_end[];
extern const unsigned char adi_ssc_elf_data[];
extern const unsigned char adi_ssc_elf_end[];
/* the C++ runtime closure (the DT_NEEDED set the obfuscated frames
 * carry pointers into) */
extern const unsigned char adi_libcxx_data[];
extern const unsigned char adi_libcxx_end[];
extern const unsigned char adi_mp_data[];
extern const unsigned char adi_mp_end[];
extern const unsigned char adi_cf_data[];
extern const unsigned char adi_cf_end[];
extern const unsigned char adi_log_data[];
extern const unsigned char adi_log_end[];
extern const unsigned char adi_z_data[];
extern const unsigned char adi_z_end[];

static arm_interp_t *g_ai;
static int g_inited;

/* The dlopen cookies the fake dl layer hands out. */
#define CORE_HANDLE 0xc0de0001u
#define GEN_HANDLE  0xc0de0010u

/* ---- the small libc the interpreted images may reach ------------------ */

static uint32_t h_dlopen(arm_interp_t *ai, void *ud) {
	(void)ud;
	char name[128] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), name, sizeof(name));
	unsigned flags = arm_interp_arg(ai, 1);
	if (strcmp(name, "libCoreADI.so") == 0)
		return CORE_HANDLE;
	fprintf(stderr, "armbridge: dlopen(\"%s\", %#x) -> generic handle\n",
		name, flags);
	return GEN_HANDLE;
}

static uint32_t h_dlsym(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t handle = arm_interp_arg(ai, 0);
	char name[128] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), name, sizeof(name));
	uint32_t addr = 0;
	if (handle == CORE_HANDLE) {
		/* resolve inside the mapped core image (bias 0) */
		extern int armbridge_core_lookup(const char *name,
						 uint32_t *out);
		armbridge_core_lookup(name, &addr);
	}
	if (!addr) {
		fprintf(stderr, "armbridge: dlsym(%#x, \"%s\") unresolved\n",
			handle, name);
		return 0;
	}
	return addr;
}

static uint32_t h_dlclose(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_dlerror(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_malloc(arm_interp_t *ai, void *ud) {
	(void)ud;
	return arm_interp_alloc(ai, arm_interp_arg(ai, 0));
}

static uint32_t h_calloc(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t n = arm_interp_arg(ai, 0), sz = arm_interp_arg(ai, 1);
	uint64_t total = (uint64_t)n * sz;
	if (total > 0x100000u)
		total = 0x100000u;
	uint32_t p = arm_interp_alloc(ai, (size_t)total);
	static const uint8_t zero[256];
	for (uint64_t o = 0; o < total; o += sizeof(zero)) {
		uint32_t chunk = total - o > sizeof(zero) ? sizeof(zero)
							  : (uint32_t)(total - o);
		arm_interp_write(ai, p + (uint32_t)o, zero, chunk);
	}
	return p;
}

static uint32_t h_free(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

/* the memory ops: chunked through the interpreter's address space */
static uint32_t h_memcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return dst;
		src += c;
		dst += c;
		n -= c;
	}
	return dst;
}

static uint32_t h_memmove(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	if (arm_interp_read(ai, src, buf, n > sizeof(buf) ? sizeof(buf) : n) == 0) {
		/* small enough to stage in one pass */
		if (n <= sizeof(buf)) {
			arm_interp_write(ai, dst, buf, n);
			return dst;
		}
	}
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return dst;
		src += c;
		dst += c;
		n -= c;
	}
	return dst;
}

static uint32_t h_memset(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint8_t c = (uint8_t)arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[256];
	memset(buf, c, sizeof(buf));
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return dst;
		dst += k;
		n -= k;
	}
	return dst;
}

static uint32_t h_memcmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t a = arm_interp_arg(ai, 0), b = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	for (uint32_t i = 0; i < n; i++) {
		uint8_t x, y;
		if (arm_interp_read(ai, a + i, &x, 1) ||
		    arm_interp_read(ai, b + i, &y, 1))
			return 1;
		if (x != y)
			return x < y ? (uint32_t)-1 : 1;
	}
	return 0;
}

static uint32_t h_strlen(arm_interp_t *ai, void *ud) {
	(void)ud;
	char buf[256];
	int n = arm_interp_read_str(ai, arm_interp_arg(ai, 0), buf,
				    sizeof(buf));
	if (n < 0)
		return 0;
	return (uint32_t)n;
}

static uint32_t h_strcmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	char a[192], b[192];
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), a, sizeof(a));
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), b, sizeof(b));
	return (uint32_t)(int32_t)strcmp(a, b);
}

static uint32_t h_strncmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	char a[192], b[192];
	uint32_t n = arm_interp_arg(ai, 2);
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), a,
			    n < sizeof(a) ? (int)n + 1 : (int)sizeof(a));
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), b,
			    n < sizeof(b) ? (int)n + 1 : (int)sizeof(b));
	return (uint32_t)(int32_t)strncmp(a, b, n);
}

static uint32_t h_strcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	char buf[256];
	uint32_t dst = arm_interp_arg(ai, 0);
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), buf, sizeof(buf));
	arm_interp_write(ai, dst, buf, (uint32_t)strlen(buf) + 1);
	return dst;
}

/* The ARM EABI memory builtins the lifted style calls by name. */
static uint32_t h_aeabi_memcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return 0;
		src += c;
		dst += c;
		n -= c;
	}
	return 0;
}

static uint32_t h_aeabi_memset(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint8_t buf[256];
	memset(buf, (uint8_t)arm_interp_arg(ai, 1), sizeof(buf));
	uint32_t n = arm_interp_arg(ai, 2);
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return 0;
		dst += k;
		n -= k;
	}
	return 0;
}

static uint32_t h_aeabi_memclr(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint8_t buf[256];
	memset(buf, 0, sizeof(buf));
	uint32_t n = arm_interp_arg(ai, 1);
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return 0;
		dst += k;
		n -= k;
	}
	return 0;
}

/* the C++ runtime hooks the interpreted libs import */
static uint32_t h_op_new(arm_interp_t *ai, void *ud) {
	(void)ud;
	return arm_interp_alloc(ai, arm_interp_arg(ai, 0));
}

static uint32_t h_op_delete(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_cxa_atexit(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_abort(arm_interp_t *ai, void *ud) {
	(void)ud;
	fprintf(stderr, "armbridge: abort() from the interpreted image "
			"(pc=%#x lr=%#x)\n", arm_interp_reg(ai, 15),
		arm_interp_reg(ai, 14));
	arm_interp_stop(ai);
	return 0;
}

/* the log/no-op stations */
static uint32_t h_log(arm_interp_t *ai, void *ud) {
	(void)ud;
	char tag[64] = {0}, msg[192] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), tag, sizeof(tag));
	arm_interp_read_str(ai, arm_interp_arg(ai, 2), msg, sizeof(msg));
	fprintf(stderr, "armbridge: log %s: %s\n", tag, msg);
	return 0;
}

static uint32_t h_noop(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_noop1(arm_interp_t *ai, void *ud) {
	(void)ud;
	return arm_interp_arg(ai, 0);
}

/* ---- the fake JVM (the interpreted code sees interpreter-space
 * objects; the driver's host vm never crosses the boundary) ------------ */

#define MAGIC_JNI_GETENV     0
#define MAGIC_JNI_ATTACH     1

static uint32_t h_jni_getenv(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t envpp = arm_interp_arg(ai, 1);
	/* an env table whose slots all point at the generic station */
	uint32_t envtbl = arm_interp_alloc(ai, 232 * 4);
	uint32_t miss = arm_interp_ext_station(ai, "jni_env_generic");
	if (!envtbl || !miss)
		return 0xffffffffu; /* JNI_ERR */
	for (int i = 0; i < 232; i++)
		arm_interp_write(ai, envtbl + (uint32_t)i * 4, &miss, 4);
	arm_interp_write(ai, envpp, &envtbl, 4);
	return 0; /* JNI_OK */
}

static uint32_t h_jni_attach(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t envpp = arm_interp_arg(ai, 1);
	uint32_t envtbl = arm_interp_alloc(ai, 232 * 4);
	uint32_t miss = arm_interp_ext_station(ai, "jni_env_generic");
	if (!envtbl || !miss)
		return 0xffffffffu;
	for (int i = 0; i < 232; i++)
		arm_interp_write(ai, envtbl + (uint32_t)i * 4, &miss, 4);
	arm_interp_write(ai, envpp, &envtbl, 4);
	return 0;
}

static uint32_t h_jni_env_generic(arm_interp_t *ai, void *ud) {
	(void)ud;
	fprintf(stderr, "armbridge: jni env call from pc=%#x lr=%#x\n",
		arm_interp_reg(ai, 15), arm_interp_reg(ai, 14));
	return 0;
}

/* ---- registration ----------------------------------------------------- */

static void register_exts(arm_interp_t *ai) {
	arm_interp_set_ext(ai, "dlopen", h_dlopen, 0);
	arm_interp_set_ext(ai, "dlsym", h_dlsym, 0);
	arm_interp_set_ext(ai, "dlclose", h_dlclose, 0);
	arm_interp_set_ext(ai, "dlerror", h_dlerror, 0);
	arm_interp_set_ext(ai, "malloc", h_malloc, 0);
	arm_interp_set_ext(ai, "calloc", h_calloc, 0);
	arm_interp_set_ext(ai, "free", h_free, 0);
	arm_interp_set_ext(ai, "realloc", h_malloc, 0);
	arm_interp_set_ext(ai, "memcpy", h_memcpy, 0);
	arm_interp_set_ext(ai, "memmove", h_memmove, 0);
	arm_interp_set_ext(ai, "memset", h_memset, 0);
	arm_interp_set_ext(ai, "memcmp", h_memcmp, 0);
	arm_interp_set_ext(ai, "strlen", h_strlen, 0);
	arm_interp_set_ext(ai, "strcmp", h_strcmp, 0);
	arm_interp_set_ext(ai, "strncmp", h_strncmp, 0);
	arm_interp_set_ext(ai, "strcpy", h_strcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy4", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy8", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove4", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove8", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memset", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memset4", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memset8", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr4", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr8", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "abort", h_abort, 0);
	arm_interp_set_ext(ai, "__android_log_print", h_log, 0);
	arm_interp_set_ext(ai, "__android_log_write", h_log, 0);
	arm_interp_set_ext(ai, "pthread_mutex_lock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_mutex_unlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_once", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_getspecific", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_setspecific", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_key_create", h_noop, 0);
	arm_interp_set_ext(ai, "getpid", h_noop, 0);
	arm_interp_set_ext(ai, "gettid", h_noop, 0);
	arm_interp_set_ext(ai, "syscall", h_noop, 0);
	arm_interp_set_ext(ai, "close", h_noop, 0);
	arm_interp_set_ext(ai, "read", h_noop, 0);
	arm_interp_set_ext(ai, "write", h_noop, 0);
	arm_interp_set_ext(ai, "open", h_noop, 0);
	arm_interp_set_ext(ai, "strlen", h_strlen, 0);
	arm_interp_set_ext(ai, "strdup", h_noop, 0);
	arm_interp_set_ext(ai, "puts", h_noop1, 0);
	arm_interp_set_ext(ai, "jni_GetEnv", h_jni_getenv, 0);
	arm_interp_set_ext(ai, "jni_AttachCurrentThread", h_jni_attach, 0);
	arm_interp_set_ext(ai, "jni_env_generic", h_jni_env_generic, 0);
	/* the C++ runtime */
	arm_interp_set_ext(ai, "_Znwj", h_op_new, 0);
	arm_interp_set_ext(ai, "_ZnwjSt11align_val_t", h_op_new, 0);
	arm_interp_set_ext(ai, "_Znwm", h_op_new, 0);
	arm_interp_set_ext(ai, "_ZdlPv", h_op_delete, 0);
	arm_interp_set_ext(ai, "_ZdlPvm", h_op_delete, 0);
	arm_interp_set_ext(ai, "_ZdaPv", h_op_delete, 0);
	arm_interp_set_ext(ai, "__cxa_atexit", h_cxa_atexit, 0);
	arm_interp_set_ext(ai, "__cxa_finalize", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_begin_catch", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_end_catch", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_allocate_exception", h_malloc, 0);
	arm_interp_set_ext(ai, "__cxa_throw", h_noop, 0);
	arm_interp_set_ext(ai, "__gxx_personality_v0", h_noop, 0);
	arm_interp_set_ext(ai, "_ZSt9terminatev", h_abort, 0);
	/* the bionic strays the core's PLT reaches */
	arm_interp_set_ext(ai, "__errno", h_noop1, 0);
	arm_interp_set_ext(ai, "arc4random", h_noop, 0);
	arm_interp_set_ext(ai, "gettimeofday", h_noop, 0);
	arm_interp_set_ext(ai, "__system_property_get", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_destroy", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_init", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_rdlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_unlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_wrlock", h_noop, 0);
	arm_interp_set_ext(ai, "chmod", h_noop, 0);
	arm_interp_set_ext(ai, "mkdir", h_noop, 0);
	arm_interp_set_ext(ai, "fstat", h_noop, 0);
	arm_interp_set_ext(ai, "ftruncate", h_noop, 0);
	arm_interp_set_ext(ai, "lstat", h_noop, 0);
	arm_interp_set_ext(ai, "umask", h_noop, 0);
	arm_interp_set_ext(ai, "strncpy", h_strcpy, 0);
	arm_interp_set_ext(ai, "__gnu_Unwind_Find_exidx", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_call_unexpected", h_noop, 0);
}

static void adi_ensure(void);

/* the native host driver's .data probe: read a word from the interpreter. */
unsigned armbridge_read32(unsigned addr) {
	adi_ensure();
	uint32_t v = 0;
	arm_interp_read(g_ai, addr, &v, 4);
	return v;
}

int armbridge_core_lookup(const char *name, uint32_t *out) {
	/* the core image is the bias-0 image; its .dynsym is in the
	 * original ELF bytes */
	*out = 0;
	if (!g_ai)
		return -1;
	uint32_t v = arm_interp_img_lookup(g_ai, 0, name);
	if (!v)
		return -1;
	*out = v;
	return 0;
}

static void adi_ensure(void) {
	if (g_inited)
		return;
	size_t len = (size_t)(adi_arm_elf_end - adi_arm_elf_data);
	g_ai = arm_interp_create(adi_arm_elf_data, len);
	if (g_ai == NULL) {
		fprintf(stderr, "arminterp: core image parse failed\n");
		abort();
	}
	register_exts(g_ai);
	/* map EVERYTHING first (no relocations), then activate in the
	 * dependency order -- the cross-image symbol resolution only
	 * sees the images mapped before the relocation pass, and the
	 * stations freeze there */
	size_t slen = (size_t)(adi_ssc_elf_end - adi_ssc_elf_data);
	if (slen) {
		if (arm_interp_map_image(g_ai, adi_ssc_elf_data, slen,
					 AI_SSC_BASE))
			fprintf(stderr,
				"arminterp: ssc image map failed\n");
	}
	static const struct {
		const unsigned char *data, *end;
		uint32_t bias;
		const char *name;
	} closure[] = {
		{adi_libcxx_data, adi_libcxx_end, 0x20000000, "libc++_shared"},
		{adi_mp_data, adi_mp_end, 0x21000000, "mediaplatform"},
		{adi_cf_data, adi_cf_end, 0x22000000, "CoreFoundation"},
		{adi_log_data, adi_log_end, 0x23000000, "log"},
		{adi_z_data, adi_z_end, 0x24000000, "z"},
	};
	for (unsigned ci = 0; ci < sizeof(closure) / sizeof(closure[0]);
	     ci++) {
		size_t clen = (size_t)(closure[ci].end - closure[ci].data);
		if (!clen)
			continue;
		if (arm_interp_map_image(g_ai, closure[ci].data, clen,
					 closure[ci].bias))
			fprintf(stderr, "arminterp: %s map failed\n",
				closure[ci].name);
	}
	/* the activation order: the core, the runtime closure, the SSC
	 * last (its imports resolve against everything) */
	arm_interp_activate(g_ai, 0);
	for (unsigned ci = 0; ci < sizeof(closure) / sizeof(closure[0]);
	     ci++)
		arm_interp_activate(g_ai, 2 + ci);
	arm_interp_activate(g_ai, 1);
	g_inited = 1;
}

/* ---- the core's entries (bias 0) --------------------------------------- */

/* The core's entry: 19 words, r0..r3 plus the stack. */
unsigned vdfut768ig(unsigned a1, unsigned a2, unsigned a3, unsigned a4,
		    unsigned a5, unsigned a6, unsigned a7, unsigned a8,
		    unsigned a9, unsigned a10, unsigned a11, unsigned a12,
		    unsigned a13, unsigned a14, unsigned a15, unsigned a16,
		    unsigned a17, unsigned a18, unsigned a19) {
	adi_ensure();
	uint32_t args[4] = {a1, a2, a3, a4};
	uint32_t stk[15] = {a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15,
			    a16, a17, a18, a19};
	return arm_interp_call(g_ai, 0x8a9b0u, args, 4, stk, 15);
}

unsigned cvu8io98wun(unsigned a1) {
	adi_ensure();
	uint32_t args[4] = {a1, 0, 0, 0};
	return arm_interp_call(g_ai, 0x1a20u, args, 1, NULL, 0);
}

/* JNI_OnLoad(vm, reserved): the ARM original registers the JavaVM
 * pointer into its global registry and returns JNI_VERSION_1_6. The
 * host vm pointer cannot cross: build the interpreter-space twin and
 * pass that. */
int JNI_OnLoad(void *vm, void *reserved) {
	(void)vm;
	adi_ensure();
	/* the fake vm: {functions}; the table slots are 4 bytes on ARM32 */
	uint32_t funcs = arm_interp_alloc(g_ai, 8 * 4);
	uint32_t vmobj = arm_interp_alloc(g_ai, 4);
	uint32_t getenv_addr =
		arm_interp_ext_station(g_ai, "jni_GetEnv");
	uint32_t attach_addr =
		arm_interp_ext_station(g_ai, "jni_AttachCurrentThread");
	arm_interp_write(g_ai, funcs + 4 * 4, &attach_addr, 4);
	arm_interp_write(g_ai, funcs + 6 * 4, &getenv_addr, 4);
	arm_interp_write(g_ai, vmobj, &funcs, 4);
	uint32_t args[4] = {vmobj, (uint32_t)(uintptr_t)reserved, 0, 0};
	return (int)arm_interp_call(g_ai, 0x63ab0u, args, 2, NULL, 0);
}

/* ---- the SSC entries (AI_SSC_BASE) -------------------------------------
 * Offsets from the ARM libstoreservicescore.so's dynsym. Each takes the
 * documented shapes from provision.cpp's Adi struct; the string
 * arguments are copied into the interpreter space first. */

#define SSC_LOAD_LIBRARY     0x1399e8u
#define SSC_SET_ANDROID_ID   0x139a44u
#define SSC_SET_PATH         0x138390u
#define SSC_GET_LOGIN_CODE   0x139570u
#define SSC_PROV_START       0x139afcu
#define SSC_PROV_END         0x149d48u
#define SSC_PROV_DESTROY     0x139510u
#define SSC_DISPOSE          0x138fbcu

/* The string arguments ride in the interpreter's stack window (below
 * the call frames, above the guard): the obfuscated dispatch mixes the
 * pointer VALUES into its frame math, and the real process hands stack
 * pointers — a heap pointer shifts the mixed values into a different
 * class. A static bump in [0x7fff0000, 0x7fff0000 + 0xe000) keeps them
 * clear of the call frames that grow down from 0x7ffff000. */
#define SSC_STR_BASE 0x7fff0000u
#define SSC_STR_SIZE 0x0000e000u

static uint32_t g_str_top = SSC_STR_BASE;

static uint32_t ssc_str_in(arm_interp_t *ai, const char *s) {
	uint32_t len = (uint32_t)strlen(s) + 1;
	if (g_str_top + len > SSC_STR_BASE + SSC_STR_SIZE)
		g_str_top = SSC_STR_BASE; /* wrap for the next run */
	uint32_t p = g_str_top;
	g_str_top = (p + len + 15u) & ~15u;
	arm_interp_write(ai, p, s, len);
	return p;
}

static int ssc_call(uint32_t entry, const uint32_t *args, int nargs,
		    const uint32_t *stk, int nstk) {
	adi_ensure();
	return (int)arm_interp_call(g_ai, AI_SSC_BASE + entry, args, nargs,
				    stk, nstk);
}

int ssc_load_library(const char *path) {
	adi_ensure();
	uint32_t args[4] = {ssc_str_in(g_ai, path ? path : ""), 0, 0, 0};
	return ssc_call(SSC_LOAD_LIBRARY, args, 1, NULL, 0);
}

int ssc_set_android_id(const char *id, unsigned len) {
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, id ? id : "");
	uint32_t args[4] = {p, len, 0, 0};
	return ssc_call(SSC_SET_ANDROID_ID, args, 2, NULL, 0);
}

int ssc_set_provisioning_path(const char *path) {
	adi_ensure();
	uint32_t args[4] = {ssc_str_in(g_ai, path ? path : ""), 0, 0, 0};
	return ssc_call(SSC_SET_PATH, args, 1, NULL, 0);
}

int ssc_get_login_code(unsigned long long ds_id) {
	adi_ensure();
	uint32_t args[4] = {(uint32_t)ds_id, (uint32_t)(ds_id >> 32), 0, 0};
	return ssc_call(SSC_GET_LOGIN_CODE, args, 2, NULL, 0);
}

int ssc_provisioning_start(unsigned long long ctx, unsigned char *in,
			   unsigned in_len, unsigned char **out,
			   unsigned *out_len, unsigned *type) {
	adi_ensure();
	/* out/out_len/type are host outputs: allocate interpreter-space
	 * words and copy back after the call */
	uint32_t op = 0, olp = 0, tp = 0;
	uint32_t inp = 0;
	if (in && in_len) {
		inp = arm_interp_alloc(g_ai, in_len);
		arm_interp_write(g_ai, inp, in, in_len);
	}
	op = arm_interp_alloc(g_ai, 4);
	olp = arm_interp_alloc(g_ai, 4);
	tp = arm_interp_alloc(g_ai, 4);
	uint32_t args[4] = {(uint32_t)ctx, (uint32_t)(ctx >> 32), inp,
			    in_len};
	uint32_t stk[2] = {op, olp};
	/* the 6th argument (type) rides at sp+8 */
	uint32_t stk2[3] = {op, olp, tp};
	(void)stk;
	int rc = ssc_call(SSC_PROV_START, args, 4, stk2, 3);
	if (rc == 0 && out && out_len && type) {
		uint32_t ov = 0, ol = 0, tv = 0;
		arm_interp_read(g_ai, op, &ov, 4);
		arm_interp_read(g_ai, olp, &ol, 4);
		arm_interp_read(g_ai, tp, &tv, 4);
		*out = (unsigned char *)(uintptr_t)ov;
		*out_len = ol;
		*type = tv;
	}
	return rc;
}

int ssc_provisioning_end(unsigned sess, unsigned char *in, unsigned in_len,
			 unsigned char *out) {
	adi_ensure();
	uint32_t inp = 0;
	if (in && in_len) {
		inp = arm_interp_alloc(g_ai, in_len);
		arm_interp_write(g_ai, inp, in, in_len);
	}
	uint32_t args[4] = {sess, inp, in_len,
			    (uint32_t)(uintptr_t)out};
	return ssc_call(SSC_PROV_END, args, 4, NULL, 0);
}

int ssc_provisioning_destroy(void) {
	adi_ensure();
	uint32_t args[4] = {0, 0, 0, 0};
	return ssc_call(SSC_PROV_DESTROY, args, 1, NULL, 0);
}

int ssc_dispose(void *p) {
	adi_ensure();
	uint32_t args[4] = {(uint32_t)(uintptr_t)p, 0, 0, 0};
	return ssc_call(SSC_DISPOSE, args, 1, NULL, 0);
}
