#include "aclock.h"

static int64_t dur_us(const aclock_t *ac, uint64_t samples)
{
    // Exact for any position below 2^63 / 1e6 samples (about 18 years at 16 kHz).
    return (int64_t)(samples * 1000000ULL / (uint64_t)ac->rate);
}

void ac_init(aclock_t *ac, int rate)
{
    ac->rate = rate > 0 ? rate : 16000;
    ac->have = false;
    ac->base_us = 0;
    ac->relax_us = 1;
    ac->jump_us = 50000;
    ac->jump_reads = 16;
    ac->above = 0;
    ac->above_min = 0;
}

void ac_update(aclock_t *ac, int64_t now_us, uint64_t pos_end)
{
    int64_t cand = now_us - dur_us(ac, pos_end);
    if (!ac->have) {
        ac->have = true;
        ac->base_us = cand;
        ac->above = 0;
        return;
    }
    if (cand <= ac->base_us) {
        ac->base_us = cand;
        ac->above = 0;
        return;
    }
    if (cand > ac->base_us + ac->jump_us) {
        if (ac->above == 0 || cand < ac->above_min) {
            ac->above_min = cand;
        }
        if (++ac->above >= ac->jump_reads) {
            ac->base_us = ac->above_min;
            ac->above = 0;
        }
        return;
    }
    ac->above = 0;
    ac->base_us += ac->relax_us;
    if (ac->base_us > cand) {
        ac->base_us = cand;
    }
}

int64_t ac_time_of(const aclock_t *ac, uint64_t pos)
{
    return ac->base_us + dur_us(ac, pos);
}
