#ifndef FAIRPLAY_NATIVE_H
#define FAIRPLAY_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Native FairPlay contentKey unwrap and sample decryption.
//
// The 452/468-byte persistent key Apple's FPS server returns is unwrapped with
// the device identity (device_infos[8]) and the stock FairPlay certificate OID:
// a two-stage PRF derives KEY1, three AES-128-CBC passes recover the payload,
// and the 90-byte kernel derives the per-track AES-128 key. Samples are then
// decrypted with AES-128-CBC using the payload IV, whole 16-byte blocks only
// (a trailing partial block stays plaintext).

#define AMP_FP_DEVICE_ID "dc28071e981c439e"
#define AMP_FP_URI_MAX 160

typedef struct {
	uint8_t key[16];
	uint8_t iv[16];
	int sel; // kernel selector 0..7, -1 for the prefetch fallback
	bool verified;
	char uri[AMP_FP_URI_MAX];
} amp_fp_key_t;

// Parses a raw 452/468-byte contentKey or its base64 text and derives the
// AES-128 key and IV. `device_id` is device_infos[8] (8..80 bytes); `cert_oid`
// is the 20-byte FairPlay certificate extension payload, or NULL for the stock
// client value. Returns false when the key cannot be parsed or unwrapped
// (except a 468-byte key, which falls back to the published prefetch key/iv
// with verified=false, matching Rinha).
bool amp_fp_derive_key(const uint8_t *content_key, size_t len, const uint8_t *device_id,
					   size_t device_id_len, const uint8_t cert_oid[20], amp_fp_key_t *out);

// Convenience wrapper for the base64 string OpFairPlay returns.
bool amp_fp_derive_key_text(const char *text, size_t text_len, const uint8_t *device_id,
							size_t device_id_len, const uint8_t cert_oid[20], amp_fp_key_t *out);

// Decrypts one sample's protected bytes in place. Only whole 16-byte blocks are
// decrypted; a trailing partial block is left untouched. The CBC IV resets to
// key->iv at the start of every sample.
void amp_fp_decrypt_sample(const amp_fp_key_t *key, uint8_t *data, size_t len);

#endif // FAIRPLAY_NATIVE_H
