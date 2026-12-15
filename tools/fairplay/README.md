# Native FairPlay (Rinha port)

`sonix-player/src/system/streaming/fairplay_native.c` unwraps Apple Music's
452/468-byte persistent contentKey and decrypts samples with AES-128-CBC.
The PRF and key kernel are a direct C translation of the pure-Python
implementation in [Rinha](https://github.com/SyngUp/Rinha):

- `fp_rinha.c` — generated PRF (`fp_prf_tail1`) and key kernel (`fp_kernel`)
- `fp_rinha_tables.c` — generated 1,221,172-byte lookup tables + `FINAL_LUT`
- `fp_rinha.h` — declarations

Regenerate the two generated files from a Rinha checkout:

```sh
RINHA_DIR=/path/to/Rinha OUT_DIR=sonix-player/src/system/streaming \
    python3 tools/fairplay/gen_rinha.py
```

The generated kernel is compiled with `#pragma GCC optimize ("O0")` because
the straight-line 16k-statement function is slow to optimize at `-O2` and is
only run once per track (~0.2 ms on the host). Sample decryption is the hot
path and uses precomputed AES InvMixColumns tables.

`tests/test_fairplay.c` checks the Rinha PRF conformance vector, a real
captured contentKey (key/IV/selector/URI), and real ALAC sample blocks.
