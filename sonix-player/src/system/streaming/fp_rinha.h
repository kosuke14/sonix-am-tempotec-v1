#ifndef FP_RINHA_H
#define FP_RINHA_H

#include <stddef.h>
#include <stdint.h>

// Native FairPlay key derivation, translated from Rinha's pure-Python PRF and
// key kernel. fp_prf_tail1 expands device_infos[8] into the 18-byte tail1;
// fp_kernel consumes the 90 unmasked bytes from the contentKey and returns the
// selector (0..7) and four key words.
void fp_prf_tail1(const uint8_t *dev, size_t dev_len, uint8_t tail1[18]);
int fp_kernel(const uint8_t mat16[16], const uint8_t mat16_67[51], const uint8_t b1[23],
              uint32_t words[4]);

#endif
