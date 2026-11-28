#include "rng.h"
#include "../game/rand_constants.h"
#include <limits.h>
#include <stdlib.h>

_Static_assert(UINT_MAX == UINT32_MAX, "Game ABI requires 32-bit unsigned int");
uint32_t gRand_dwSeed;
void (*Memories_RandHook)(void *caller);

int Memories_Rand(void)
{
    if (Memories_RandHook) Memories_RandHook(__builtin_return_address(0));
    gRand_dwSeed = gRand_dwSeed * UINT32_C(1103515245) + UINT32_C(12345);
    return (int)((gRand_dwSeed >> 16) & UINT32_C(0x7fff));
}

void Memories_Srand(unsigned int seed)
{
    if (seed == RAND_BOOT_SEED) {
        const char *value = getenv("MEMORIES_BOOT_SEED");
        if (value && *value) {
            char *end;
            unsigned long requested = strtoul(value, &end, 16);
            if (*end == '\0' && requested <= INT32_MAX) seed = (uint32_t)requested;
        }
    }
    gRand_dwSeed = seed;
}
