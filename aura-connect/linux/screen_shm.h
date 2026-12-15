#ifndef AURA_SCREEN_SHM_H
#define AURA_SCREEN_SHM_H

#include <stdint.h>

#define AURA_SCREEN_SHM_MAGIC 0x41555253u /* 'AURS' */
#define AURA_SCREEN_MAX_BYTES (1600u * 1600u * 4u)

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t active_slot;
    uint32_t width;
    uint32_t height;
    uint8_t  slots[2][AURA_SCREEN_MAX_BYTES];
} aura_screen_shm_t;

#endif
