// Persona-style Victory Cry hook: intercepts MainModule::MainLoop (0x7002390890) via -Wl,--wrap=f_7002390890.
// MainLoop is called cross-TU from BattleSystem (main_003a6_0.o -> U f_7002390890), so GNU ld --wrap
// intercepts every battle tick. On the single frame MainLoop returns 1, storeBattleResult() has just
// finished applying post-battle EXP, EVs, friendship, forms, items, and party HP/PP.
#include "victory_cry.h"
#include "bdsp.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static pthread_mutex_t g_vc_lock = PTHREAD_MUTEX_INITIALIZER;
static VictoryCryConfig g_vc = {
    .enabled = 0,
    .restore_hp = 1,
    .restore_pp = 1,
    .cure_status = 1,
    .revive_fainted = 0,
    .trigger_mode = VC_TRIGGER_WIN_CAPTURE,
    .show_toast = 1,
};

__attribute__((weak)) void victory_cry_notify_toast(const char *msg) { (void)msg; }

void victory_cry_get(VictoryCryConfig *out) {
    if (!out) return;
    pthread_mutex_lock(&g_vc_lock);
    *out = g_vc;
    pthread_mutex_unlock(&g_vc_lock);
}

void victory_cry_set(const VictoryCryConfig *in) {
    if (!in) return;
    pthread_mutex_lock(&g_vc_lock);
    g_vc.enabled = in->enabled != 0;
    g_vc.restore_hp = in->restore_hp != 0;
    g_vc.restore_pp = in->restore_pp != 0;
    g_vc.cure_status = in->cure_status != 0;
    g_vc.revive_fainted = in->revive_fainted != 0;
    g_vc.trigger_mode = (in->trigger_mode >= 0 && in->trigger_mode <= 2) ? in->trigger_mode : VC_TRIGGER_WIN_CAPTURE;
    g_vc.show_toast = in->show_toast != 0;
    pthread_mutex_unlock(&g_vc_lock);
}

int victory_cry_available(void) {
#ifdef BDSP_HAS_VICTORY_CRY
    return 1;
#else
    return 0;
#endif
}

#ifdef BDSP_HAS_VICTORY_CRY
// Verified BDSP v1.0.0 IL2CPP guest addresses (from global-metadata.dat / main.img)
#define ADDR_COREPARAM_RECOVER_HP_FULL  0x70023a6d40ull
#define ADDR_COREPARAM_IS_HP_ZERO       0x70023a6de0ull
#define ADDR_COREPARAM_RECOVER_SICK     0x70023a6ef0ull
#define ADDR_COREPARAM_RECOVER_PP_ALL   0x70023a6f00ull

// BtlResult enum (verified in MainModule::storeBattleResult / checkWinner)
enum {
    BTL_RESULT_LOSE = 0,
    BTL_RESULT_WIN = 1,
    BTL_RESULT_DRAW = 2,
    BTL_RESULT_RUN = 3,
    BTL_RESULT_RUN_ENEMY = 4,
    BTL_RESULT_CAPTURE = 5,
};

static int result_matches(uint32_t res, int mode) {
    if (mode == VC_TRIGGER_WIN_ONLY) return res == BTL_RESULT_WIN;
    if (mode == VC_TRIGGER_WIN_CAPTURE) return res == BTL_RESULT_WIN || res == BTL_RESULT_CAPTURE;
    return res == BTL_RESULT_WIN || res == BTL_RESULT_CAPTURE || res == BTL_RESULT_RUN ||
           res == BTL_RESULT_RUN_ENEMY || res == BTL_RESULT_DRAW;
}

static const char *result_name(uint32_t res) {
    switch (res) {
    case BTL_RESULT_LOSE: return "LOSE";
    case BTL_RESULT_WIN: return "WIN";
    case BTL_RESULT_DRAW: return "DRAW";
    case BTL_RESULT_RUN: return "RUN";
    case BTL_RESULT_RUN_ENEMY: return "ENEMY_RUN";
    case BTL_RESULT_CAPTURE: return "CAPTURE";
    default: return "OTHER";
    }
}

static int valid_guest_ptr(uint64_t p) {
    return p >= 0x7000000000ull && p < 0x7400000000ull && (p & 7ull) == 0;
}

static uint64_t vc_call1(Cpu *c, uint64_t fn, uint64_t arg0) {
    uint64_t saved_x[31];
    __uint128_t saved_v[32];
    uint32_t saved_nzcv = c->nzcv;
    memcpy(saved_x, c->x, sizeof saved_x);
    memcpy(saved_v, c->v, sizeof saved_v);
    c->x[0] = arg0;
    c->x[1] = 0;
    guest_call(c, fn);
    uint64_t ret = c->x[0];
    memcpy(c->x, saved_x, sizeof saved_x);
    memcpy(c->v, saved_v, sizeof saved_v);
    c->nzcv = saved_nzcv;
    return ret;
}

static uint64_t g_vc_last_done_mod = 0;
extern void __real_f_7002390890(Cpu *c);

void __wrap_f_7002390890(Cpu *c) {
    uint64_t main_mod = c->x[0];
    __real_f_7002390890(c);

    // Fast path: battle still running (MainLoop returned false/0)
    if ((c->x[0] & 1ull) == 0) {
        g_vc_last_done_mod = 0;
        return;
    }
    if (!valid_guest_ptr(main_mod) || main_mod == g_vc_last_done_mod) return;
    g_vc_last_done_mod = main_mod;

    VictoryCryConfig cfg;
    victory_cry_get(&cfg);
    if (!cfg.enabled || (!cfg.restore_hp && !cfg.restore_pp && !cfg.cure_status)) return;

    uint64_t setup = *(const uint64_t *)G2HC(main_mod + 0x10ull);
    if (!valid_guest_ptr(setup)) return;
    // Skip record playback mode (setup->isRecordPlay at +0x3b == 1)
    if (*(const uint8_t *)G2HC(setup + 0x3bull) == 1) return;

    uint32_t res = *(const uint32_t *)G2HC(setup + 0xd4ull);
    if (!result_matches(res, cfg.trigger_mode)) {
        LOG("[victory-cry] battle ended (%s=%u): skipped by trigger mode %d\n", result_name(res), res, cfg.trigger_mode);
        return;
    }

    uint8_t client_id = *(const uint8_t *)G2HC(main_mod + 0x94ull);
    uint64_t party_arr = *(const uint64_t *)G2HC(setup + 0x58ull);
    if (!valid_guest_ptr(party_arr)) return;
    uint32_t party_arr_len = *(const uint32_t *)G2HC(party_arr + 0x18ull);
    if ((uint32_t)client_id >= party_arr_len) return;

    uint64_t party = *(const uint64_t *)G2HC(party_arr + 0x20ull + (uint64_t)client_id * 8ull);
    if (!valid_guest_ptr(party)) return;

    uint32_t member_count = *(const uint32_t *)G2HC(party + 0x18ull);
    uint64_t members_arr = *(const uint64_t *)G2HC(party + 0x10ull);
    if (!member_count || member_count > 6 || !valid_guest_ptr(members_arr)) return;
    uint32_t members_cap = *(const uint32_t *)G2HC(members_arr + 0x18ull);
    if (member_count > members_cap) member_count = members_cap;

    int healed = 0;
    for (uint32_t i = 0; i < member_count; i++) {
        uint64_t poke = *(const uint64_t *)G2HC(members_arr + 0x20ull + (uint64_t)i * 8ull);
        if (!valid_guest_ptr(poke)) continue;
        uint64_t accessor = *(const uint64_t *)G2HC(poke + 0x20ull);
        if (!valid_guest_ptr(accessor)) continue;
        int fainted = (int)(vc_call1(c, ADDR_COREPARAM_IS_HP_ZERO, poke) & 1ull);
        if (fainted && !cfg.revive_fainted) continue;
        if (cfg.restore_hp) vc_call1(c, ADDR_COREPARAM_RECOVER_HP_FULL, poke);
        if (cfg.cure_status) vc_call1(c, ADDR_COREPARAM_RECOVER_SICK, poke);
        if (cfg.restore_pp) vc_call1(c, ADDR_COREPARAM_RECOVER_PP_ALL, poke);
        healed++;
    }

    pthread_mutex_lock(&g_vc_lock);
    g_vc.trigger_count++;
    g_vc.last_healed = healed;
    g_vc.last_party_n = (int)member_count;
    g_vc.last_result = (int)res;
    pthread_mutex_unlock(&g_vc_lock);

    LOG("[victory-cry] triggered (%s): restored %d/%u party members (hp=%d pp=%d status=%d revive=%d)\n",
        result_name(res), healed, member_count, cfg.restore_hp, cfg.restore_pp, cfg.cure_status, cfg.revive_fainted);

    if (cfg.show_toast && healed > 0) {
        char parts[48] = "";
        if (cfg.restore_hp) strcat(parts, "HP");
        if (cfg.restore_pp) { if (parts[0]) strcat(parts, "+"); strcat(parts, "PP"); }
        if (cfg.cure_status) { if (parts[0]) strcat(parts, "+"); strcat(parts, "Status"); }
        char msg[96];
        snprintf(msg, sizeof msg, "* VICTORY CRY: %s restored (%d/%u)!", parts, healed, member_count);
        victory_cry_notify_toast(msg);
    }
}
#endif
