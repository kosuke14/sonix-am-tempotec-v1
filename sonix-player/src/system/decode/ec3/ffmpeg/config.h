/* The configuration the vendored AC-3/E-AC-3 decoder expects, pinned to the
 * portable C paths: no inline asm, no per-arch SIMD, threads on. Generated
 * for the Sonix Player port; see ffmpeg/COPYING.LGPLv2.1 for the license. */
#ifndef EC3_FFMPEG_CONFIG_H
#define EC3_FFMPEG_CONFIG_H

#define ARCH_AARCH64 0
#define ARCH_ALPHA 0
#define ARCH_ARM 0
#define ARCH_AVR32 0
#define ARCH_AVR32_AP 0
#define ARCH_AVR32_UC 0
#define ARCH_BFIN 0
#define ARCH_IA64 0
#define ARCH_M68K 0
#define ARCH_MIPS 0
#define ARCH_MIPS64 0
#define ARCH_PARISC 0
#define ARCH_PPC 0
#define ARCH_PPC64 0
#define ARCH_S390 0
#define ARCH_SH4 0
#define ARCH_SPARC 0
#define ARCH_SPARC64 0
#define ARCH_TILED 0
#define ARCH_TILEGX 0
#define ARCH_TILEPRO 0
#define ARCH_X86 0
#define ARCH_X86_32 0
#define ARCH_X86_64 0

#define HAVE_INLINE_ASM 0
#define HAVE_EXTERNAL_LIBRARY 0
#define HAVE_SIMD_ALIGN_16 0
#define HAVE_SIMD_ALIGN_32 0
#define HAVE_SIMD_ALIGN_64 0
#define HAVE_SIMD_ALIGN_128 0
#define HAVE_SIMD_ALIGN_512 0
#define HAVE_FAST_UNALIGNED 1
#define HAVE_FAST_64BIT 1
#define HAVE_THREADS 1
#define HAVE_PTHREADS 1
#define HAVE_W32THREADS 0
#define HAVE_OS2THREADS 0
#define HAVE_MMX 0
#define HAVE_MMXEXT 0
#define HAVE_SSE 0
#define HAVE_SSE2 0
#define HAVE_SSE3 0
#define HAVE_SSSE3 0
#define HAVE_SSE4 0
#define HAVE_SSE42 0
#define HAVE_AVX 0
#define HAVE_AVX2 0
#define HAVE_NEON 0
#define HAVE_VFP 0
#define HAVE_ARMV5TE 0
#define HAVE_ARMV6 0
#define HAVE_ARMV8 0
#define HAVE_MIPSFPU 0
#define HAVE_MIPS32R2 0
#define HAVE_MIPS64R2 0
#define HAVE_MMI 0
#define HAVE_LSX 0
#define HAVE_LASX 0
#define HAVE_RV 0
#define HAVE_RVV 0
#define HAVE_ALTIVEC 0
#define HAVE_DCBZL 0
#define HAVE_PPC4XX 0
#define HAVE_VSX 0
#define HAVE_X86ASM 0
#define HAVE_I8MM 0

#define CONFIG_SMALL 0
#define CONFIG_FTRAPV 0
#define CONFIG_MEMORY_POISONING 0
#define CONFIG_VALGRIND_BACKTRACE 0
#define CONFIG_MDCT 1
#define CONFIG_FFT 1
#define CONFIG_AC3_DECODER 1
#define CONFIG_EAC3_DECODER 1
#define CONFIG_AC3_FIXED_DECODER 0
#define CONFIG_ICONV 0

#define FF_API_AV_MALLOCZ_ARRAY 0
#define FF_API_BUFFERSRC_ALLOC 0
#define FF_API_OLD_CHANNEL_LAYOUT 0

#endif /* EC3_FFMPEG_CONFIG_H */
