# rg_etc1 1.04 (vendored)

`rg_etc1` provides the ETC1 block encoder and decoder used by the New 3DS ETC1 texture cache encoder, including the host converter `port/3ds/tools/texcache` and the shared conversion code in `port/3ds/texcache` reused by the console build. Nothing of it is in the PC or Windows builds.

- **Upstream:** Rich Geldreich's rg_etc1 1.04 (15 May 2014), as its file headers give it.
- **Taken from:** <https://github.com/Epic0522/REGTA-3DSPort-Complete> at commit `06fc914994f6632e5d0c33c2d65d5b379aa17e53`, `common/librw/src/3ds/tex/rg_etc1.cpp` (sha256 `3609277d9e25f484479ef1896a93c09b40853fc94d9fb9b13d97468978aa02c4`) and `rg_etc1.h` (sha256 `002dfda12ed83888062ba1e2d7db747e9b3680685cea386eb84e77dc998aef44`). Its encoder output is byte-identical to devkitPro tex3ds 2.3.0 for the reference images in `port/3ds/tests/texcache.cpp`.
- **Changes** (`rg_etc1.cpp` only; each marked `gtasa-3ds` in the file):
  - a notice line at the top that the file is altered;
  - `<stdint.h>` in place of `<cstdint>`, so the file compiles as C++98 for the ARM11;
  - the three `static_cast<uint32_t>` conversions of possibly negative floats in the refinement loop of `etc1_optimizer::compute` are `static_cast<int>`: converting a negative float to an unsigned type is undefined, and the clamp that follows gives 0 either way where the platforms agree. The output for the reference images is unchanged.
- **Unchanged:** `rg_etc1.h`, byte for byte.
- **Known:** the radix sort reads 32-bit keys from 2-byte-aligned addresses; GCC enables unaligned access by default for ARMv6K, as for the 64-bit hosts, and the host sanitizer runs exclude the alignment check.
- **Licence:** zlib, at the end of `rg_etc1.h`.
