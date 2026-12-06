// The ADI verification driver, for both sides of the AOT loop: the original
// ARM libstoreservicescore.so under qemu-arm (with the guest tree) and the
// lifted mipsel rebuild under qemu-mipsel take the same calls in the same
// order, and the outputs must agree.
//
//   adi_driver <lib.so> <libs-dir> <android-id> <data-dir>
//
// Mirrors wrapper-arm/src/apple/provision.cpp's adi_ensure_provisioned():
// the fake JVM, libCoreADI's JNI_OnLoad, then the obfuscated entry points.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int jint;

// ---- the fake JVM (runtime.cpp's shape, minimised) ------------------------

static jint fake_GetEnv(void *vm, void **env, unsigned version) {
	(void)vm; (void)version;
	static void *table[8];
	static int initialized = 0;
	if (!initialized) {
		initialized = 1;
	}
	// JNIEnv* points at the function table pointer, the JNI vtable shape.
	static void *env_object = table;
	*env = &env_object;
	return 0; // JNI_OK
}

static jint fake_AttachCurrentThread(void *vm, void **env, void *args) {
	(void)args;
	return fake_GetEnv(vm, env, 0);
}

static void *fake_vm(void) {
	static void *table[8];
	table[4] = (void *)fake_AttachCurrentThread; // AttachCurrentThread
	table[6] = (void *)fake_GetEnv;              // GetEnv
	static struct {
		void *functions;
	} vm_struct = {table};
	return &vm_struct;
}

// ---- the ADI entry shapes (provision.cpp's Adi struct) --------------------

using fn_load_library = int (*)(const char *);
using fn_set_id = int (*)(const char *, unsigned);
using fn_set_path = int (*)(const char *);
using fn_u64 = int (*)(unsigned long long);
using fn_dispose = int (*)(void *);
using fn_provision_start = int (*)(unsigned long long, unsigned char *, unsigned,
								   unsigned char **, unsigned *, unsigned *);
using fn_provision_end = int (*)(unsigned, unsigned char *, unsigned, unsigned char *, unsigned);

static const struct {
	const char *symbol;
	const char *role;
} kNames[] = {
	{"kq56gsgHG6", "load_library"},			{"Sph98paBcz", "set_android_id"},
	{"nf92ngaK92", "set_provisioning_path"}, {"aslgmuibau", "get_login_code"},
	{"rsegvyrt87", "provisioning_start"},	{"uv5t6nhkui", "provisioning_end"},
	{"fy34trz2st", "provisioning_destroy"},	{"jk24uiwqrg", "dispose"},
};

int main(int argc, char **argv) {
	if (argc < 5) {
		fprintf(stderr, "usage: %s <lib.so> <libs-dir> <android-id> <data-dir>\n", argv[0]);
		return 2;
	}
	const char *lib = argv[1], *libs_dir = argv[2], *android_id = argv[3], *base_dir = argv[4];

	// libCoreADI's JNI_OnLoad against the fake JVM: the obfuscated layers
	// refuse everything (-45075) until this ran.
	void *coreadi = dlopen("libCoreADI.so", RTLD_NOW | RTLD_GLOBAL);
	if (!coreadi) {
		fprintf(stderr, "libCoreADI: %s\n", dlerror());
		return 1;
	}
	void *onload = dlsym(coreadi, "JNI_OnLoad");
	if (onload) {
		using jni_onload_t = int (*)(void *, void *);
		int rc = ((jni_onload_t)onload)(fake_vm(), nullptr);
		fprintf(stderr, "JNI_OnLoad(CoreADI) -> %d\n", rc);
	}

	void *handle = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		fprintf(stderr, "dlopen(%s): %s\n", lib, dlerror());
		return 1;
	}

	fn_load_library load_library = nullptr;
	fn_set_id set_android_id = nullptr;
	fn_set_path set_provisioning_path = nullptr;
	fn_u64 get_login_code = nullptr;
	for (const auto &name : kNames) {
		void *sym = dlsym(handle, name.symbol);
		if (!sym) {
			fprintf(stderr, "%s (%s): missing\n", name.symbol, name.role);
			return 1;
		}
		if (strcmp(name.role, "load_library") == 0) {
			load_library = (fn_load_library)sym;
		} else if (strcmp(name.role, "set_android_id") == 0) {
			set_android_id = (fn_set_id)sym;
		} else if (strcmp(name.role, "set_provisioning_path") == 0) {
			set_provisioning_path = (fn_set_path)sym;
		} else if (strcmp(name.role, "get_login_code") == 0) {
			get_login_code = (fn_u64)sym;
		}
	}

	int rc = load_library(libs_dir);
	printf("load_library(%s) = %d\n", libs_dir, rc);
	rc = set_provisioning_path(base_dir);
	printf("set_provisioning_path(%s) = %d\n", base_dir, rc);
	rc = set_android_id(android_id, (unsigned)strlen(android_id));
	printf("set_android_id(%s, %zu) = %d\n", android_id, strlen(android_id), rc);
	int login_code = get_login_code((unsigned long long)-2);
	printf("get_login_code(ds_id=-2) = %d (0 provisioned, -45061 not)\n", login_code);
	return 0;
}
