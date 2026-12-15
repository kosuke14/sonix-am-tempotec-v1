// Native FairPlay: PRF conformance vector, real contentKey unwrap, and
// per-sample AES-128-CBC decryption (whole blocks only, partial tail clear).
#include "src/system/streaming/fairplay_native.h"
#include "src/system/streaming/fp_rinha.h"
#include "src/system/core/base64.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char REAL_KEY[] =
	"AAUBwMXx0saAQqkinvB+yHER9Vk37LgBhIvhLdWYqqWlEAoTZZaPmHrK8hMVaF9Sz64RQnRJbxq7rw7FwVpBV7NL/g7PqRHvq9dKU/F5yWWWYL7IAtY5crhaurMoEaWdwc4ICoRdH9WVWJleCUMCA8I5v9YiHK8UTtZrntLdOQjxyoyYitJ6VQ+tMlfodKuctzJ65BSrHXqpoQviKoXcJU13IUi4u9Bq7m1IyNfXBTpioHn1YE/Z0f7qYoljC96Wulf4IHraR01/08YkNZD3FcNkS/90RpzrzI8jse6r3arTPobs4V8yCdk7g40hhrtbWAi5XpAsn8L3weS11D6wHz56WwI5z0zI9mSQs0JgA49otAc87GiEmxNVPoBhNoSASYN+AD/2US/WP1XDe57Ew5cQ16PIvElfOHbavrd4rpBvg56RpMCdf0Y6xpTvi4nYQd965M9u2+FWS3eFHbd1vBFQqQABJ6mmiQLkFt4XVxOUvzd8kAS2fS6YhJpSn9biRP7VLfFpD47wfBw0y1UPUnGOCdGj103yd14/PLqHudKfeYLJZ0K4G5PkVlJxO6D7eiGV4QrhFiw9LDkqmKCP16nNOKY=";

int main(void) {
	// PRF conformance vector from Rinha.
	uint8_t tail1[18];
	fp_prf_tail1((const uint8_t *)"0000000000000000", 16, tail1);
	static const uint8_t expect_tail1[18] = {0x8b, 0x8b, 0x4e, 0x6a, 0x39, 0xef, 0x24,
											 0xaf, 0xd3, 0xbd, 0x1d, 0xe8, 0x2b, 0x7c,
											 0x0c, 0xce, 0xbf, 0xd0};
	assert(memcmp(tail1, expect_tail1, 18) == 0);

	// Real contentKey captured from OpFairPlay for adam 1624611021,
	// skd://itunes.apple.com/p1480660761/c6.
	amp_fp_key_t key;
	bool ok = amp_fp_derive_key_text(REAL_KEY, strlen(REAL_KEY),
									 (const uint8_t *)AMP_FP_DEVICE_ID,
									 strlen(AMP_FP_DEVICE_ID), NULL, &key);
	assert(ok);
	assert(key.verified);
	assert(key.sel == 5);
	assert(strcmp(key.uri, "skd://itunes.apple.com/p1480660761/c6") == 0);
	static const uint8_t expect_key[16] = {0xd0, 0x75, 0xd6, 0xcf, 0x89, 0x82, 0x04, 0xc4,
										   0x19, 0x0d, 0x53, 0xaf, 0xc1, 0x5c, 0x16, 0x93};
	static const uint8_t expect_iv[16] = {0x24, 0x18, 0x4c, 0x9c, 0xe0, 0x39, 0xc5, 0x54,
										  0x99, 0xea, 0x99, 0xdc, 0x87, 0x28, 0x54, 0xf3};
	assert(memcmp(key.key, expect_key, 16) == 0);
	assert(memcmp(key.iv, expect_iv, 16) == 0);

	// The same key as raw bytes (what a binary contentKey response carries).
	size_t raw_len = 0;
	uint8_t *raw = base64_decode(REAL_KEY, strlen(REAL_KEY), 1024, &raw_len);
	assert(raw && raw_len == 452);
	amp_fp_key_t key2;
	assert(amp_fp_derive_key(raw, raw_len, (const uint8_t *)AMP_FP_DEVICE_ID,
							 strlen(AMP_FP_DEVICE_ID), NULL, &key2));
	assert(memcmp(key2.key, expect_key, 16) == 0);
	free(raw);

	// First two blocks of a real ALAC sample (description index 2, content key).
	uint8_t sample[32] = {0x64, 0x9a, 0x51, 0x55, 0x08, 0x84, 0xe3, 0xbb, 0x57, 0x26, 0x9a,
						  0xa1, 0x39, 0xed, 0x14, 0xd3, 0x3b, 0xcd, 0x4c, 0x33, 0x23, 0xaa,
						  0x32, 0x72, 0x40, 0x47, 0x6b, 0x15, 0x5d, 0xc9, 0xfa, 0xdb};
	static const uint8_t expect_plain[32] = {0x20, 0x00, 0x04, 0x04, 0x06, 0x13, 0x10, 0x0b,
											 0xb9, 0xf0, 0x86, 0x0d, 0xe5, 0xf6, 0x8a, 0x04,
											 0x01, 0xff, 0xb3, 0xff, 0xcd, 0xff, 0xca, 0x13,
											 0x10, 0x0b, 0xcf, 0xef, 0xa8, 0x0f, 0xb7, 0xf3};
	amp_fp_decrypt_sample(&key, sample, sizeof(sample));
	assert(memcmp(sample, expect_plain, sizeof(sample)) == 0);

	// A trailing partial block stays plaintext.
	static const uint8_t cipher_first[16] = {0x64, 0x9a, 0x51, 0x55, 0x08, 0x84, 0xe3, 0xbb,
											 0x57, 0x26, 0x9a, 0xa1, 0x39, 0xed, 0x14, 0xd3};
	uint8_t partial[21];
	memcpy(partial, cipher_first, 16);
	partial[16] = 0xaa;
	partial[17] = 0xbb;
	partial[18] = 0xcc;
	partial[19] = 0xdd;
	partial[20] = 0xee;
	amp_fp_decrypt_sample(&key, partial, sizeof(partial));
	assert(memcmp(partial, expect_plain, 16) == 0);
	assert(partial[16] == 0xaa && partial[20] == 0xee);

	puts("fairplay tests passed");
	return 0;
}
