#include "etc1_fast.h"

#include <stdint.h>

// Encode each 4x4 pixel block in a single pass:
// - both flips: sub-block averages as base colours
// - optional grey rounding of the base colours
// - differential when the 5-bit deltas fit; else the better
//   of individual and deltas clamped into range
// - per sub-block: every table, each pixel's nearest modifier
// - above a set error: base colours refined once
// - the flip with the smaller error is written

namespace TexCache {

namespace {

// Modifier pairs: selectors 0..3 add +a, +b, -a, -b
const int MODIFIERS[8][2] = {
    {2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183},
};

// Pixel numbers (x * 4 + y), sub-block 0 then 1
const uint8_t FLIP_ORDER[2][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 6, 7, 10, 11, 14, 15},
};

// An 8-pixel sum of 255s
const int FULL_SUM = 2040;

inline int Clamp255(int value)
{
    return value < 0 ? 0 : value > 255 ? 255 : value;
}

inline int Distance(int a, int b)
{
    return a > b ? a - b : b - a;
}

inline int Expand5(int level)
{
    return (level << 3) | (level >> 2);
}

// Colour level to 8 bits, as the decoder does
inline int Expand(int level, bool differential)
{
    return differential ? Expand5(level) : level * 17;
}

// Level whose colour is nearest an 8-pixel sum
// - shift estimate, off by one at most: no division
int Quantise5(int sum)
{
    int level = (sum * 31 + FULL_SUM / 2) >> 11;
    if (level > 0 && Distance(Expand5(level - 1) * 8, sum) < Distance(Expand5(level) * 8, sum))
        level--;
    else if (level < 31 && Distance(Expand5(level + 1) * 8, sum) < Distance(Expand5(level) * 8, sum))
        level++;
    return level;
}

int Quantise4(int sum)
{
    int level = (sum * 15 + FULL_SUM / 2) >> 11;
    if (level > 0 && Distance((level - 1) * 136, sum) < Distance(level * 136, sum))
        level--;
    else if (level < 15 && Distance((level + 1) * 136, sum) < Distance(level * 136, sum))
        level++;
    return level;
}

inline int Quantise(int sum, bool differential)
{
    return differential ? Quantise5(sum) : Quantise4(sum);
}

// Per channel: nearest level or its other neighbour
// - the combination whose remainder is most grey,
//   which the modifiers can then add back
// - for the sub-block average only
// - table 0 modifiers, 8 pixels: sums 16 and 64
// - levels: nearest in, chosen out
void GreyLevels(const int *sums, bool differential, int *levels)
{
    const int top = differential ? 31 : 15;
    int choices[3][2], remainders[3][2], squares[3][2];
    for (int c = 0; c < 3; c++) {
        int level = levels[c];
        int remainder = sums[c] - Expand(level, differential) * 8;
        int other = remainder > 0 ? level + 1 : level - 1;
        other = other < 0 || other > top ? level : other;
        choices[c][0] = level;
        choices[c][1] = other;
        remainders[c][0] = remainder;
        remainders[c][1] = sums[c] - Expand(other, differential) * 8;
        squares[c][0] = remainder * remainder;
        squares[c][1] = remainders[c][1] * remainders[c][1];
    }
    int bestCost = 0x7fffffff, bestCombo = 0;
    for (int combo = 0; combo < 8; combo++) {
        const int r = combo & 1, g = (combo >> 1) & 1, b = combo >> 2;
        int s = remainders[0][r] + remainders[1][g] + remainders[2][b];
        // Cost 3m^2 - 2ms; 16 and 64 tie at 120
        int m = s >= 0 ? (s > 120 ? 64 : 16) : (s < -120 ? -64 : -16);
        int cost = squares[0][r] + squares[1][g] + squares[2][b] + m * (3 * m - 2 * s);
        if (cost < bestCost) {
            bestCost = cost;
            bestCombo = combo;
        }
    }
    levels[0] = choices[0][bestCombo & 1];
    levels[1] = choices[1][(bestCombo >> 1) & 1];
    levels[2] = choices[2][bestCombo >> 2];
}

struct SubBlock {
    uint32_t error;
    int table;
    uint8_t selectors[8];
};

// Pixels of a sub-block against one base colour
struct Offsets {
    const int *base;
    int low, high;
    // Per pixel: summed offset, squared offset
    int sums[8];
    uint32_t squares[8];
};

void MeasureOffsets(const int (*pixels)[3], const uint8_t *order, const int *base, Offsets *offsets)
{
    offsets->base = base;
    offsets->low = base[0] < base[1] ? base[0] : base[1];
    offsets->low = base[2] < offsets->low ? base[2] : offsets->low;
    offsets->high = base[0] > base[1] ? base[0] : base[1];
    offsets->high = base[2] > offsets->high ? base[2] : offsets->high;
    for (int i = 0; i < 8; i++) {
        const int *pixel = pixels[order[i]];
        int dr = pixel[0] - base[0], dg = pixel[1] - base[1], db = pixel[2] - base[2];
        offsets->sums[i] = dr + dg + db;
        offsets->squares[i] = (uint32_t)(dr * dr + dg * dg + db * db);
    }
}

// One table's selectors and error, exact
// - unclamped, modifier m adds 3m^2 - 2ms to the
//   squared offset, s the summed offset
// - clamped: every candidate colour compared
// - gives up once the error reaches the limit
uint32_t EvaluateTable(const int (*pixels)[3], const uint8_t *order, const Offsets &offsets, int table,
                       uint32_t limit, uint8_t *selectors)
{
    const int a = MODIFIERS[table][0], b = MODIFIERS[table][1];
    uint32_t error = 0;
    if (offsets.low - b >= 0 && offsets.high + b <= 255) {
        const int split = 3 * (a + b);
        const int values[4] = {a, b, -a, -b};
        for (int i = 0; i < 8; i++) {
            const int s = offsets.sums[i];
            int selector = s >= 0 ? (2 * s > split ? 1 : 0) : (2 * s < -split ? 3 : 2);
            int m = values[selector];
            selectors[i] = (uint8_t)selector;
            error += (uint32_t)((int)offsets.squares[i] + m * (3 * m - 2 * s));
        }
        return error < limit ? error : 0xffffffffu;
    }
    const int *base = offsets.base;
    int candidates[4][3];
    for (int c = 0; c < 3; c++) {
        candidates[0][c] = Clamp255(base[c] + a);
        candidates[1][c] = Clamp255(base[c] + b);
        candidates[2][c] = Clamp255(base[c] - a);
        candidates[3][c] = Clamp255(base[c] - b);
    }
    for (int i = 0; i < 8; i++) {
        const int *pixel = pixels[order[i]];
        uint32_t nearest = 0xffffffffu;
        for (int k = 0; k < 4; k++) {
            int dr = pixel[0] - candidates[k][0];
            int dg = pixel[1] - candidates[k][1];
            int db = pixel[2] - candidates[k][2];
            uint32_t distance = (uint32_t)(dr * dr + dg * dg + db * db);
            if (distance < nearest) {
                nearest = distance;
                selectors[i] = (uint8_t)k;
            }
        }
        error += nearest;
        if (error >= limit)
            return 0xffffffffu;
    }
    return error;
}

// Best table and selectors for 8 pixels
void ChooseTable(const int (*pixels)[3], const uint8_t *order, const int *base, SubBlock *result)
{
    Offsets offsets;
    MeasureOffsets(pixels, order, base, &offsets);
    result->error = 0xffffffffu;
    result->table = 0;
    for (int table = 0; table < 8; table++) {
        uint8_t selectors[8];
        uint32_t error = EvaluateTable(pixels, order, offsets, table, result->error, selectors);
        if (error < result->error) {
            result->error = error;
            result->table = table;
            for (int i = 0; i < 8; i++)
                result->selectors[i] = selectors[i];
        }
    }
}

// Two base colours in one mode, with their sub-blocks
struct Pair {
    bool differential;
    int levels[2][3];
    SubBlock sub[2];
    uint32_t error;
};

void EvaluatePair(const int (*pixels)[3], const uint8_t *order, Pair *pair)
{
    for (int s = 0; s < 2; s++) {
        int base[3];
        for (int c = 0; c < 3; c++)
            base[c] = Expand(pair->levels[s][c], pair->differential);
        ChooseTable(pixels, order + s * 8, base, &pair->sub[s]);
    }
    pair->error = pair->sub[0].error + pair->sub[1].error;
}

bool DeltasFit(const int levels[2][3])
{
    for (int c = 0; c < 3; c++) {
        int delta = levels[1][c] - levels[0][c];
        if (delta < -4 || delta > 3)
            return false;
    }
    return true;
}

// Sub-block 1 within the 3-bit deltas
void ClampDeltas(int levels[2][3])
{
    for (int c = 0; c < 3; c++) {
        int low = levels[0][c] - 4 < 0 ? 0 : levels[0][c] - 4;
        int high = levels[0][c] + 3 > 31 ? 31 : levels[0][c] + 3;
        levels[1][c] = levels[1][c] < low ? low : levels[1][c] > high ? high : levels[1][c];
    }
}

// Base levels less the mean clamped modifier
// - false when nothing would change
bool Refine(const int sums[2][3], const Pair &pair, Pair *refined)
{
    refined->differential = pair.differential;
    bool changed = false;
    for (int s = 0; s < 2; s++) {
        const int *modifiers = MODIFIERS[pair.sub[s].table];
        for (int c = 0; c < 3; c++) {
            int base = Expand(pair.levels[s][c], pair.differential);
            int applied = 0;
            for (int i = 0; i < 8; i++) {
                int selector = pair.sub[s].selectors[i];
                int modifier = selector & 2 ? -modifiers[selector & 1] : modifiers[selector & 1];
                applied += Clamp255(base + modifier) - base;
            }
            int target = sums[s][c] - applied;
            target = target < 0 ? 0 : target > FULL_SUM ? FULL_SUM : target;
            refined->levels[s][c] = Quantise(target, pair.differential);
        }
    }
    if (pair.differential)
        ClampDeltas(refined->levels);
    for (int s = 0; s < 2; s++)
        for (int c = 0; c < 3; c++)
            changed = changed || refined->levels[s][c] != pair.levels[s][c];
    return changed;
}

}  // namespace

unsigned int PackEtc1Fast(void *block, const unsigned int *pixels, unsigned int refineAbove, bool greyRounding)
{
    // Column order, as ETC1 numbers pixels
    const uint8_t *source = (const uint8_t *)pixels;
    int column[16][3];
    for (int j = 0; j < 16; j++) {
        const uint8_t *pixel = source + ((j & 3) * 4 + (j >> 2)) * 4;
        column[j][0] = pixel[0];
        column[j][1] = pixel[1];
        column[j][2] = pixel[2];
    }
    Pair best;
    int bestFlip = 0;
    best.error = 0xffffffffu;
    for (int flip = 0; flip < 2; flip++) {
        const uint8_t *order = FLIP_ORDER[flip];
        int sums[2][3] = {{0, 0, 0}, {0, 0, 0}};
        for (int i = 0; i < 16; i++) {
            const int *pixel = column[order[i]];
            sums[i >> 3][0] += pixel[0];
            sums[i >> 3][1] += pixel[1];
            sums[i >> 3][2] += pixel[2];
        }
        Pair pair;
        pair.differential = true;
        for (int s = 0; s < 2; s++)
            for (int c = 0; c < 3; c++)
                pair.levels[s][c] = Quantise(sums[s][c], true);
        if (greyRounding) {
            // Kept if the deltas still fit
            int grey[2][3];
            for (int s = 0; s < 2; s++) {
                for (int c = 0; c < 3; c++)
                    grey[s][c] = pair.levels[s][c];
                GreyLevels(sums[s], true, grey[s]);
            }
            if (DeltasFit(grey) || !DeltasFit(pair.levels))
                for (int s = 0; s < 2; s++)
                    for (int c = 0; c < 3; c++)
                        pair.levels[s][c] = grey[s][c];
        }
        if (DeltasFit(pair.levels)) {
            EvaluatePair(column, order, &pair);
        } else {
            ClampDeltas(pair.levels);
            EvaluatePair(column, order, &pair);
            Pair individual;
            individual.differential = false;
            for (int s = 0; s < 2; s++)
                for (int c = 0; c < 3; c++)
                    individual.levels[s][c] = Quantise(sums[s][c], false);
            if (greyRounding) {
                GreyLevels(sums[0], false, individual.levels[0]);
                GreyLevels(sums[1], false, individual.levels[1]);
            }
            EvaluatePair(column, order, &individual);
            if (individual.error < pair.error)
                pair = individual;
        }
        Pair refined;
        if (pair.error > refineAbove && Refine(sums, pair, &refined)) {
            EvaluatePair(column, order, &refined);
            if (refined.error < pair.error)
                pair = refined;
        }
        if (pair.error < best.error) {
            best = pair;
            bestFlip = flip;
        }
    }
    uint8_t *output = (uint8_t *)block;
    for (int c = 0; c < 3; c++) {
        output[c] = best.differential
                        ? (uint8_t)((best.levels[0][c] << 3) | ((best.levels[1][c] - best.levels[0][c]) & 7))
                        : (uint8_t)((best.levels[0][c] << 4) | best.levels[1][c]);
    }
    output[3] = (uint8_t)((best.sub[0].table << 5) | (best.sub[1].table << 2) | (best.differential ? 2 : 0) |
                          bestFlip);
    const uint8_t *order = FLIP_ORDER[bestFlip];
    uint32_t msb = 0, lsb = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t selector = best.sub[i >> 3].selectors[i & 7];
        msb |= (selector >> 1) << order[i];
        lsb |= (selector & 1) << order[i];
    }
    output[4] = (uint8_t)(msb >> 8);
    output[5] = (uint8_t)msb;
    output[6] = (uint8_t)(lsb >> 8);
    output[7] = (uint8_t)lsb;
    return best.error;
}

}  // namespace TexCache
