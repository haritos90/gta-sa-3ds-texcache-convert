// Host unit tests verifying fast ETC1 encoder output and checksums
// - output decoded with rg_etc1's unpacker
// - modes, flips, solid colours, gradients
// - a fixed checksum: the same bytes in every build

#include "etc1_fast.h"
#include "texcache.h"

#include "rg_etc1.h"

#include <stdio.h>
#include <string.h>

namespace {

int failures;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                            \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

const unsigned SETTINGS[3] = {
    TexCache::ETC1_FAST_REFINE_NONE,
    TexCache::ETC1_FAST_REFINE_WORST,
    TexCache::ETC1_FAST_REFINE_ALL,
};

// Checksums of the pseudo-random blocks, per setting
// - nearest rounding, then grey rounding
const uint32_t RANDOM_CRC[2][3] = {
    {0x68fd0467, 0x84143016, 0xd1010f3d},
    {0x6313ccc7, 0x879c6fc5, 0x7357156d},
};

// Rounding of the run: every test runs both
bool greyRounding;

uint32_t randomState = 12345;

uint32_t Random()
{
    randomState = randomState * 1103515245u + 12345u;
    return randomState >> 8;
}

void SetPixel(uint8_t *block, int x, int y, int r, int g, int b)
{
    uint8_t *pixel = block + (y * 4 + x) * 4;
    pixel[0] = (uint8_t)r;
    pixel[1] = (uint8_t)g;
    pixel[2] = (uint8_t)b;
    pixel[3] = 255;
}

// Squared error of the decoded block
uint32_t DecodedError(const uint8_t *block, const uint8_t *packed, int *largest)
{
    unsigned int decoded[16];
    CHECK(rg_etc1::unpack_etc1_block(packed, decoded, false));
    const uint8_t *result = (const uint8_t *)decoded;
    uint32_t error = 0;
    *largest = 0;
    for (int i = 0; i < 16; i++) {
        for (int c = 0; c < 3; c++) {
            int d = block[i * 4 + c] - result[i * 4 + c];
            d = d < 0 ? -d : d;
            error += (uint32_t)(d * d);
            *largest = d > *largest ? d : *largest;
        }
    }
    return error;
}

// Encode with each setting; the returned error must decode
uint32_t Pack(const uint8_t *block, unsigned setting, uint8_t *packed, int *largest)
{
    unsigned int pixels[16];
    memcpy(pixels, block, sizeof(pixels));
    uint32_t reported = TexCache::PackEtc1Fast(packed, pixels, setting, greyRounding);
    uint32_t decoded = DecodedError(block, packed, largest);
    CHECK(reported == decoded);
    return decoded;
}

bool Differential(const uint8_t *packed)
{
    return (packed[3] & 2) != 0;
}

int Flip(const uint8_t *packed)
{
    return packed[3] & 1;
}

void TestSolid()
{
    uint8_t block[64], packed[8];
    int largest;
    for (int value = 0; value < 256; value++) {
        for (int x = 0; x < 4; x++)
            for (int y = 0; y < 4; y++)
                SetPixel(block, x, y, value, value, value);
        for (int s = 0; s < 3; s++) {
            Pack(block, SETTINGS[s], packed, &largest);
            CHECK(largest <= 4);
            CHECK(Differential(packed));
        }
    }
    for (int n = 0; n < 1000; n++) {
        int r = (int)(Random() & 255), g = (int)(Random() & 255), b = (int)(Random() & 255);
        for (int x = 0; x < 4; x++)
            for (int y = 0; y < 4; y++)
                SetPixel(block, x, y, r, g, b);
        Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
        // 5-bit base, one modifier for all channels
        CHECK(largest <= 12);
    }
}

void TestHalves()
{
    uint8_t block[64], packed[8];
    int largest;
    // Red beside blue: individual, side by side
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, x < 2 ? 255 : 0, 0, x < 2 ? 0 : 255);
    Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
    CHECK(!Differential(packed));
    CHECK(Flip(packed) == 0);
    // No modifier is zero: off by 2 at most
    CHECK(largest <= 2);
    // Above and below: individual, flipped
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, y < 2 ? 255 : 0, 0, y < 2 ? 0 : 255);
    Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
    CHECK(!Differential(packed));
    CHECK(Flip(packed) == 1);
    CHECK(largest <= 2);
    // Close greys beside each other: differential
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, x < 2 ? 96 : 112, x < 2 ? 96 : 112, x < 2 ? 96 : 112);
    Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
    CHECK(Differential(packed));
    CHECK(Flip(packed) == 0);
    CHECK(largest <= 4);
    // Close greys above each other: differential, flipped
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, y < 2 ? 96 : 112, y < 2 ? 96 : 112, y < 2 ? 96 : 112);
    Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
    CHECK(Differential(packed));
    CHECK(Flip(packed) == 1);
    CHECK(largest <= 4);
}

void TestGradients()
{
    uint8_t block[64], packed[8];
    int largest;
    // Grey ramps fit the modifiers' grey axis
    for (int step = 1; step <= 12; step++) {
        for (int x = 0; x < 4; x++)
            for (int y = 0; y < 4; y++)
                SetPixel(block, x, y, 64 + x * step, 64 + x * step, 64 + x * step);
        for (int s = 0; s < 3; s++) {
            Pack(block, SETTINGS[s], packed, &largest);
            CHECK(largest <= 6);
        }
        for (int x = 0; x < 4; x++)
            for (int y = 0; y < 4; y++)
                SetPixel(block, x, y, 64 + y * step, 64 + y * step, 64 + y * step);
        Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
        CHECK(largest <= 6);
    }
    // A colour ramp, against rg_etc1 low
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, 40 + x * 30, 200 - y * 20, 90 + x * 10 + y * 10);
    uint32_t fast = Pack(block, TexCache::ETC1_FAST_REFINE_ALL, packed, &largest);
    rg_etc1::etc1_pack_params params;
    params.m_quality = rg_etc1::cLowQuality;
    unsigned int pixels[16];
    memcpy(pixels, block, sizeof(pixels));
    rg_etc1::pack_etc1_block(packed, pixels, params);
    uint32_t low = DecodedError(block, packed, &largest);
    CHECK(fast <= low + low / 4);
}

void TestClamped()
{
    uint8_t block[64], packed[8];
    int largest;
    // Black and white text pixels clamp the modifiers
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++) {
            int value = (x + y) & 1 ? 255 : 0;
            SetPixel(block, x, y, value, value, value);
        }
    Pack(block, TexCache::ETC1_FAST_REFINE_WORST, packed, &largest);
    CHECK(largest <= 8);
}

// Grey rounding keeps a near-grey colour's hue
void TestGrey()
{
    uint8_t block[64], packed[8];
    int largest;
    // Nearest levels 99, 107, 99: remainders +3, -3, +3
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++)
            SetPixel(block, x, y, 102, 104, 102);
    bool saved = greyRounding;
    greyRounding = false;
    uint32_t nearest = Pack(block, TexCache::ETC1_FAST_REFINE_NONE, packed, &largest);
    CHECK(largest == 5);
    greyRounding = true;
    uint32_t grey = Pack(block, TexCache::ETC1_FAST_REFINE_NONE, packed, &largest);
    // 99 grey plus modifier 5 of table 1
    CHECK(largest == 2);
    CHECK(grey < nearest);
    greyRounding = saved;
}

// Pseudo-random blocks: fixed checksum, deterministic
void TestChecksum()
{
    for (int s = 0; s < 3; s++) {
        randomState = 2024;
        uint32_t crc = 0;
        for (int n = 0; n < 4096; n++) {
            uint8_t block[64], packed[8];
            int base = (int)(Random() & 255), spread = (int)(Random() & 127);
            for (int i = 0; i < 16; i++) {
                for (int c = 0; c < 3; c++) {
                    int value = base + (int)(Random() % (unsigned)(spread + 1)) - spread / 2;
                    block[i * 4 + c] = (uint8_t)(value < 0 ? 0 : value > 255 ? 255 : value);
                }
                block[i * 4 + 3] = 255;
            }
            int largest;
            Pack(block, SETTINGS[s], packed, &largest);
            crc = TexCache::Crc32(crc, packed, sizeof(packed));
        }
        uint32_t expected = RANDOM_CRC[greyRounding][s];
        if (crc != expected)
            fprintf(stderr, "grey %d setting %d: crc %08x, expected %08x\n", greyRounding, s, (unsigned)crc,
                    (unsigned)expected);
        CHECK(crc == expected);
    }
}

}  // namespace

int main()
{
    TexCache::Initialise();
    for (int grey = 0; grey < 2; grey++) {
        greyRounding = grey != 0;
        randomState = 12345;
        TestSolid();
        TestHalves();
        TestGradients();
        TestClamped();
        TestChecksum();
    }
    TestGrey();
    if (failures) {
        fprintf(stderr, "%d etc1_fast check(s) failed\n", failures);
        return 1;
    }
    printf("etc1_fast: all checks passed\n");
    return 0;
}
