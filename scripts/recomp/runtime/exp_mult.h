// Battle EXP & Exp. Share (Gakusyusouti) multiplier hook for Pokémon Brilliant Diamond (v1.0.0)
#pragma once
#include <stdint.h>

typedef struct {
    int enabled;        // master switch (0 = vanilla untouched, 1 = active)
    int active_pct;     // active battler EXP % (50, 100, 150, 200, 300, 500, 1000)
    int share_pct;      // Exp. Share bench EXP % relative to vanilla 50% share (0=OFF, 25, 50, 100, 150, 200=100% full, 300, 500, 1000)
    int show_toast;     // show emerald toast banner when scaled EXP is awarded (0/1)
    // live telemetry
    int calc_count;
    uint32_t last_raw_active;
    uint32_t last_scaled_active;
    uint32_t last_raw_share;
    uint32_t last_scaled_share;
} ExpMultConfig;

void exp_mult_get(ExpMultConfig *out);
void exp_mult_set(const ExpMultConfig *in);
int exp_mult_available(void);

// Weak hook implemented by f10_menu_vk.inc to pop up an emerald EXP toast notification.
void exp_mult_notify_toast(const char *msg);
