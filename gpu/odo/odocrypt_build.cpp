// Host-side OdoCrypt table builder. Mirrors the OdoCrypt constructor
// in algo/odo/odocrypt.cpp exactly so the device tables match what the
// CPU reference would produce for the same key.

#include "odocrypt_gpu.h"
#include <string.h>

namespace {

struct OdoRandom
{
    static const uint64_t BASE_MULTIPLICAND = 6364136223846793005ull;
    static const uint64_t BASE_ADDEND       = 1442695040888963407ull;

    OdoRandom(uint32_t seed)
        : current(seed), multiplicand(1), addend(0) {}

    uint32_t NextInt() {
        addend       += multiplicand * BASE_ADDEND;
        multiplicand *= BASE_MULTIPLICAND;
        current       = current * multiplicand + addend;
        return (uint32_t)(current >> 32);
    }
    uint64_t NextLong() {
        uint64_t hi = NextInt();
        return (hi << 32) | NextInt();
    }
    int Next(int N) {
        return (int)(((uint64_t)NextInt() * (uint64_t)N) >> 32);
    }

    template<class T>
    void Permutation(T *arr, size_t sz) {
        for (size_t i = 0; i < sz; i++) arr[i] = (T)i;
        for (size_t i = 1; i < sz; i++) {
            size_t j = (size_t)Next((int)(i+1));
            T t = arr[i]; arr[i] = arr[j]; arr[j] = t;
        }
    }

    uint64_t current;
    uint64_t multiplicand;
    uint64_t addend;
};

} // namespace

extern "C" void dgb_odo_build_tables(DgbOdoTables *out, uint32_t key)
{
    OdoRandom r(key);
    memset(out, 0, sizeof(*out));

    // Sbox1 (40 x 64 permutations of 6-bit values).
    for (int i = 0; i < DGB_ODO_SMALL_SBOX_COUNT; i++)
        r.Permutation(out->sbox1[i], 64);

    // Sbox2 (10 x 1024 permutations of 10-bit values).
    for (int i = 0; i < DGB_ODO_LARGE_SBOX_COUNT; i++)
        r.Permutation(out->sbox2[i], 1024);

    // Two Pboxes.
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < DGB_ODO_PBOX_SUBROUNDS; j++)
            for (int k = 0; k < DGB_ODO_STATE_SIZE/2; k++)
                out->pbox[i].mask[j][k] = r.NextLong();
        for (int j = 0; j < DGB_ODO_PBOX_SUBROUNDS-1; j++)
            for (int k = 0; k < DGB_ODO_STATE_SIZE/2; k++)
                out->pbox[i].rotation[j][k] = r.Next(63) + 1;
    }

    // Rotations: distinct, non-zero, odd sum.
    {
        int bits[63];  // WORD_BITS-1 = 63
        r.Permutation(bits, 63);
        int sum = 0;
        for (int j = 0; j < DGB_ODO_ROTATION_COUNT-1; j++) {
            out->rotations[j] = bits[j] + 1;
            sum += out->rotations[j];
        }
        for (int j = DGB_ODO_ROTATION_COUNT-1; ; j++) {
            if ((bits[j] + 1 + sum) % 2) {
                out->rotations[DGB_ODO_ROTATION_COUNT-1] = bits[j] + 1;
                break;
            }
        }
    }

    // Round keys.
    for (int i = 0; i < DGB_ODO_ROUNDS; i++)
        out->roundKey[i] = (uint16_t)r.Next(1 << DGB_ODO_STATE_SIZE);
}
