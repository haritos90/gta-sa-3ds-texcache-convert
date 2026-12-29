# rg_etc1 1.04 (vendored)

`rg_etc1` provides the ETC1 block encoder and decoder used by the New 3DS ETC1 texture cache encoder, including the host converter `port/3ds/tools/texcache` and the shared conversion code in `port/3ds/texcache` reused by the console build. Nothing of it is in the PC or Windows builds.

- **Upstream:** Rich Geldreich's rg_etc1 1.04 (15 May 2014), as its file headers give it.
- **Taken from:** <https://github.com/Epic0522/REGTA-3DSPort-Complete> at commit `06fc914994f6632e5d0c33c2d65d5b379aa17e53`, `common/librw/src/3ds/tex/rg_etc1.cpp` (sha256 `3609277d9e25f484479ef1896a93c09b40853fc94d9fb9b13d97468978aa02c4`) and `rg_etc1.h` (sha256 `002dfda12ed83888062ba1e2d7db747e9b3680685cea386eb84e77dc998aef44`). Its encoder output is byte-identical to devkitPro tex3ds 2.3.0 for the reference images in `port/3ds/tests/texcache.cpp`.
- **Changes** (`rg_etc1.h` and `rg_etc1.cpp`; each marked `gtasa-3ds` in the file):
  - notice lines at the top of both files that the source is altered;
  - `<stdint.h>` in place of `<cstdint>` and `<stdlib.h>` for heap allocation, so the file compiles as C++98 for the ARM11;
  - the three `static_cast<uint32_t>` conversions of possibly negative floats in the refinement loop of `etc1_optimizer::compute` are `static_cast<int>`: converting a negative float to an unsigned type is undefined, and the clamp that follows gives 0 either way where the platforms agree. The output for the reference images is unchanged;
  - `g_etc1_inverse_lookup` is allocated on the heap on demand instead of residing in static BSS, and freed when no hold remains;
  - `pack_etc1_block_acquire()`, `pack_etc1_block_release()`, and `pack_etc1_block_shutdown()` manage the refcounted and manual lifetime of the lookup table alongside `pack_etc1_block_init()`;
  - `etc1_state_guard` serializes table initialization and release with a spinlock that backs off with `svcSleepThread(100000LL)` on 3DS, `Sleep(1)` on Windows, and `sched_yield()` on POSIX hosts;
  - `g_etc1_inverse_lookup` is accessed with atomic acquire/release operations, and `g_quant5_tab` is initialized once under `etc1_state_guard`.
- **Known:** the radix sort reads 32-bit keys from 2-byte-aligned addresses; GCC enables unaligned access by default for ARMv6K, as for the 64-bit hosts, and the host sanitizer runs exclude the alignment check.
- **Licence:** zlib, at the end of `rg_etc1.h`.
