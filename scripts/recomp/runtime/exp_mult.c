// Battle EXP & Exp. Share (Gakusyusouti) multiplier hook:
// Intercepts Dpr.Battle.Logic.ExpCalculator::CalcExp (0x7001d91130) via -Wl,--wrap=f_7001d91130.
// Every caller (main_00483_0.o, main_00470_0.o) is cross-TU (U f_7001d91130), so --wrap intercepts
// both KO EXP and capture EXP cleanly.
//
// Verified BDSP v1.0.0 CalcExpContainer / CalcExpWork layout (main_003b2_0.c):
//   dst = CalcExpContainer* (c->x[0])
//   dst + 0x10 : CalcExpWork[]* (IL2CPP array: len at +0x18, elements at +0x20 + i*8, up to 6 slots)
//   work + 0x10: uint32_t exp
//   work + 0x1d: uint8_t  isExpShareOnly (initialized to 1 in ctor; Marge clears to 0 when src+0x1c == 0,
//                         i.e. when the Pokemon actively participated in defeating/catching the foe)
#include "exp_mult.h"
#include "bdsp.h"

#include <pthread.h>
#include <stdio.h>

static pthread_mutex_t g_exp_lock = PTHREAD_MUTEX_INITIALIZER;
static ExpMultConfig g_exp = {
    .enabled = 0,
    .active_pct = 100,
    .share_pct = 100,
    .show_toast = 1,
};

__attribute__((weak)) void exp_mult_notify_toast(const char *msg) { (void)msg; }

static int clamp_pct(int v, int allow_zero) {
    if (allow_zero && v <= 0) return 0;
    if (v < 25) return 25;
    if (v > 1000) return 1000;
    return v;
}

void exp_mult_get(ExpMultConfig *out) {
    if (!out) return;
    pthread_mutex_lock(&g_exp_lock);
    *out = g_exp;
    pthread_mutex_unlock(&g_exp_lock);
}

void exp_mult_set(const ExpMultConfig *in) {
    if (!in) return;
    pthread_mutex_lock(&g_exp_lock);
    g_exp.enabled = in->enabled != 0;
    g_exp.active_pct = clamp_pct(in->active_pct, 0);
    g_exp.share_pct = clamp_pct(in->share_pct, 1);
    g_exp.show_toast = in->show_toast != 0;
    pthread_mutex_unlock(&g_exp_lock);
}

int exp_mult_available(void) {
#ifdef BDSP_HAS_EXP_MULT
    return 1;
#else
    return 0;
#endif
}

#ifdef BDSP_HAS_EXP_MULT
static int valid_guest_ptr(uint64_t p) {
    return p >= 0x7000000000ull && p < 0x7400000000ull && (p & 7ull) == 0;
}

extern void __real_f_7001d91130(Cpu *c);

void __wrap_f_7001d91130(Cpu *c) {
    uint64_t dst = c->x[0];
    uint32_t prev_exp[6] = {0};
    uint32_t prev_n = 0;

    if (valid_guest_ptr(dst)) {
        uint64_t works = *(const uint64_t *)G2HC(dst + 0x10ull);
        if (valid_guest_ptr(works)) {
            uint32_t n = *(const uint32_t *)G2HC(works + 0x18ull);
            if (n > 6) n = 6;
            prev_n = n;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t w = *(const uint64_t *)G2HC(works + 0x20ull + (uint64_t)i * 8ull);
                if (valid_guest_ptr(w))
                    prev_exp[i] = *(const uint32_t *)G2HC(w + 0x10ull);
            }
        }
    }

    __real_f_7001d91130(c);

    if ((c->x[0] & 1ull) == 0) return;

    ExpMultConfig cfg;
    exp_mult_get(&cfg);
    if (!cfg.enabled || (cfg.active_pct == 100 && cfg.share_pct == 100)) return;
    if (!valid_guest_ptr(dst)) return;

    uint64_t works = *(const uint64_t *)G2HC(dst + 0x10ull);
    if (!valid_guest_ptr(works)) return;
    uint32_t n = *(const uint32_t *)G2HC(works + 0x18ull);
    if (n > 6) n = 6;

    uint32_t raw_act = 0, scaled_act = 0;
    uint32_t raw_shr = 0, scaled_shr = 0;
    int any_delta = 0;
    int any_nonzero_total = 0;

    for (uint32_t i = 0; i < n; i++) {
        uint64_t w = *(const uint64_t *)G2HC(works + 0x20ull + (uint64_t)i * 8ull);
        if (!valid_guest_ptr(w)) continue;
        uint32_t after = *(const uint32_t *)G2HC(w + 0x10ull);
        uint32_t before = (i < prev_n) ? prev_exp[i] : 0;
        if (after <= before) {
            if (after > 0) any_nonzero_total = 1;
            continue;
        }

        uint32_t delta = after - before;
        uint8_t is_share = *(const uint8_t *)G2HC(w + 0x1dull);
        int pct = is_share ? cfg.share_pct : cfg.active_pct;

        uint64_t scaled = 0;
        if (pct > 0) {
            scaled = ((uint64_t)delta * (uint64_t)pct + 50ull) / 100ull;
            if (scaled == 0) scaled = 1;
        }
        uint64_t total = (uint64_t)before + scaled;
        if (total > 9999999ull) total = 9999999ull;
        *(uint32_t *)G2H(w + 0x10ull) = (uint32_t)total;

        if (total > 0) any_nonzero_total = 1;
        any_delta = 1;
        if (is_share) {
            raw_shr += delta;
            scaled_shr += (uint32_t)scaled;
        } else {
            raw_act += delta;
            scaled_act += (uint32_t)scaled;
        }
    }

    if (!any_nonzero_total) c->x[0] = 0;
    if (!any_delta) return;

    pthread_mutex_lock(&g_exp_lock);
    g_exp.calc_count++;
    g_exp.last_raw_active = raw_act;
    g_exp.last_scaled_active = scaled_act;
    g_exp.last_raw_share = raw_shr;
    g_exp.last_scaled_share = scaled_shr;
    pthread_mutex_unlock(&g_exp_lock);

    LOG("[exp-mult] active %u->%u (%d%%) | share %u->%u (%d%%)\n",
        raw_act, scaled_act, cfg.active_pct, raw_shr, scaled_shr, cfg.share_pct);

    if (cfg.show_toast) {
        char msg[96];
        if (cfg.share_pct == 0 && raw_shr > 0 && cfg.active_pct == 100) {
            snprintf(msg, sizeof msg, "EXP Share OFF: bench EXP blocked (+%u active)", scaled_act);
        } else if (raw_shr > 0) {
            snprintf(msg, sizeof msg, "EXP x%.1f / Share x%.2g: +%u act, +%u bench",
                     (double)cfg.active_pct / 100.0, (double)cfg.share_pct / 100.0, scaled_act, scaled_shr);
        } else {
            snprintf(msg, sizeof msg, "EXP x%.1f: +%u EXP", (double)cfg.active_pct / 100.0, scaled_act);
        }
        exp_mult_notify_toast(msg);
    }
}
#endif
