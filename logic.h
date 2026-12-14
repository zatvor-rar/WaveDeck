#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { Bins = 60, Rows = 26, Capacity = 16 };

static inline bool valid_khz(int f) {
    return (f >= 300000 && f <= 348000) || (f >= 387000 && f <= 464000) ||
           (f >= 779000 && f <= 928000);
}

static inline int tune(int f, int delta) {
    return valid_khz(f + delta) ? f + delta : f;
}

static inline int bin_khz(int center, int i) {
    return center + (i - Bins / 2) * 100;
}

static inline int length_mm(int khz, int divisor) {
    int scale = khz * divisor;
    return (299792458 + scale / 2) / scale;
}

static inline int level(int db) {
    return db <= -110 ? 0 : db >= -30 ? 80 : db + 110;
}

static inline int tone_hz(int db) {
    return 220 + 22 * level(db);
}

typedef struct {
    uint8_t rows[Rows][Bins];
    int high[Bins];
    int peak;
    bool ready;
} History;

static inline void push_row(History* h, const int* db) {
    memmove(h->rows + 1, h->rows, sizeof(h->rows) - sizeof(h->rows[0]));
    h->peak = 0;
    for(int i = 0; i < Bins; ++i) {
        h->rows[0][i] = level(db[i]);
        if(!h->ready || db[i] > h->high[i]) h->high[i] = db[i];
        if(db[i] > db[h->peak]) h->peak = i;
    }
    h->ready = true;
}

typedef struct {
    int min, max, sum, count;
} Stats;

static inline void measure(Stats* n, int db) {
    if(n->count == 1000000) memset(n, 0, sizeof(*n));
    if(!n->count || db < n->min) n->min = db;
    if(!n->count || db > n->max) n->max = db;
    n->sum += db;
    ++n->count;
}

typedef struct {
    int khz[Capacity];
    int count;
} Favorites;

static inline bool add_freq(Favorites* f, int khz) {
    if(!valid_khz(khz) || f->count >= Capacity) return false;
    for(int i = 0; i < f->count; ++i) {
        if(f->khz[i] == khz) return false;
    }
    f->khz[f->count++] = khz;
    return true;
}

static inline void remove_freq(Favorites* f, int i) {
    if(i < 0 || i >= f->count) return;
    --f->count;
    memmove(f->khz + i, f->khz + i + 1, (f->count - i) * sizeof(int));
}
