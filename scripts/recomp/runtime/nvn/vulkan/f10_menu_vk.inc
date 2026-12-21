// In-game 3-Tab F10 overlay settings menu (SETTINGS + VICTORY CRY + EXP & SHARE), Perf HUD, Turbo, Toast & F12 Shots
// Included by swkbd_overlay_vk.c (reuses the Vulkan 2D pipeline, SDF focus frame, and stb_truetype Nintendo font atlas).
#include <sys/stat.h>
#include <time.h>

#include "audio_output.h"
#include "input.h"
#include "victory_cry.h"
#include "exp_mult.h"

extern volatile int g_bdsp_paused;
extern volatile int g_bdsp_fps;
extern void bdsp_set_fps(int fps);
extern void vk_pipeline_cache_save(void);

enum {
    F10_TAB_SETTINGS = 0,
    F10_TAB_VICTORY_CRY = 1,
    F10_TAB_EXP = 2,
    F10_TAB_COUNT = 3
};

// Tab 0: General & Video
enum {
    SET_ROW_FPS = 0,
    SET_ROW_TURBO_SPEED,
    SET_ROW_HUD,
    SET_ROW_WINMODE,
    SET_ROW_WINSIZE,
    SET_ROW_PROFILE,
    SET_ROW_MSAA,
    SET_ROW_AUDIO,
    SET_ROW_VOLUME,
    SET_ROW_PAUSE,
    SET_ROW_UNFOCUS,
    SET_ROW_SHOT,
    SET_ROW_BACKUP,
    SET_ROW_RESUME,
    SET_ROW_QUIT,
    SET_ROW_COUNT
};

// Tab 1: Victory Cry (Persona-style post-battle recovery)
enum {
    VC_ROW_ENABLED = 0,
    VC_ROW_HP,
    VC_ROW_PP,
    VC_ROW_STATUS,
    VC_ROW_REVIVE,
    VC_ROW_TRIGGER,
    VC_ROW_TOAST,
    VC_ROW_PRESET_FULL,
    VC_ROW_PRESET_NUZLOCKE,
    VC_ROW_PRESET_PP_GRIND,
    VC_ROW_STATS,
    VC_ROW_RESUME,
    VC_ROW_COUNT
};

// Tab 2: EXP & Exp. Share Multiplier
enum {
    EXP_ROW_ENABLED = 0,
    EXP_ROW_SHARE_MULT,
    EXP_ROW_ACTIVE_MULT,
    EXP_ROW_TOAST,
    EXP_ROW_PRESET_CLASSIC,
    EXP_ROW_PRESET_HALF,
    EXP_ROW_PRESET_FULL_SHARE,
    EXP_ROW_PRESET_2X,
    EXP_ROW_PRESET_5X,
    EXP_ROW_STATS,
    EXP_ROW_RESUME,
    EXP_ROW_COUNT
};

static const int kF10FpsVals[4] = {30, 60, 120, 240};
static const int kF10WinSizes[4][2] = {{960, 540}, {1280, 720}, {1920, 1080}, {2560, 1440}};
static const int kExpSharePcts[9] = {0, 25, 50, 100, 150, 200, 300, 500, 1000};
static const int kExpActivePcts[7] = {50, 100, 150, 200, 300, 500, 1000};

static struct {
    pthread_mutex_t lock;
    int inited;
    int open;
    int tab;            // 0=Settings, 1=Victory Cry, 2=EXP & Share
    int selected[F10_TAB_COUNT];
    int base_fps;       // normal FPS cap when Turbo is off (30/60/120/240)
    int turbo_fps;      // 120 or 240
    int turbo_hold;     // Tab held
    int turbo_toggle;   // F8 toggled
    int hud;            // 0=Off, 1=Compact, 2=Detailed
    int fullscreen;     // 0=Windowed, 1=Fullscreen
    int size_idx;       // 0..3 into kF10WinSizes
    int handheld;       // 0=1080p Docked, 1=720p Handheld (saved for next launch)
    int no_msaa;        // 1=Off (Fast iGPU), 0=4x MSAA (saved for next launch)
    int pause_in_menu;  // 1=pause game while F10 menu is open
    int pause_unfocus;  // 1=auto-pause & mute when window loses focus
    int unfocused;      // current window focus state
    int volume_pct;     // 0..100 in steps of 10
    int muted;          // 0=On, 1=Muted
    // pending window/capture requests applied on main/present thread
    int req_fullscreen; // -1 none, 0/1 target
    int req_size_idx;   // -1 none, 0..3 target
    int req_shot;       // 1=capture next clean frame via vk_frame_end
    int req_quit;
    // layout geometry in swapchain pixels for mouse hit-testing
    float win_scale_x, win_scale_y;
    float panel_x, panel_y, panel_w, panel_h;
    float tab_y0, tab_y1;
    float row_y0, row_step;
    int cur_row_count;
    // status & toast notification
    char backup_status[48];
    char toast_msg[96];
    int toast_style;    // 0 = cyan, 1 = gold (Victory Cry), 2 = emerald (EXP)
    uint64_t toast_until_ns;
    // live perf telemetry
    uint64_t last_game_ns;
    uint64_t fps_win_ns;
    uint32_t fps_frames;
    float cur_fps;
    float cur_ms;
    float cur_rss_mb;
    uint64_t last_rss_ns;
    // keepalive redraw thread while paused in menu
    int keepalive_running;
    pthread_t keepalive_th;
    // gamepad polling state (250 Hz from pad_sdl.c: Start+Select / +/- toggle & full menu nav)
    uint64_t pad_prev_buttons;
    uint64_t pad_suppress_mask;
    int pad_chord_prev;
    int pad_stick_dir;
    int pad_prev_dir;
    int pad_rep_dir;
    uint64_t pad_rep_next_ns;
    // keyboard +/- chord state
    int kb_plus_held;
    int kb_minus_held;
} M = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .base_fps = 60,
    .turbo_fps = 240,
    .hud = 1,
    .size_idx = 1,
    .handheld = 1,
    .no_msaa = 1,
    .pause_in_menu = 1,
    .pause_unfocus = 0,
    .volume_pct = 100,
    .req_fullscreen = -1,
    .req_size_idx = -1,
    .win_scale_x = 1.0f,
    .win_scale_y = 1.0f,
};

static const char *f10_cfg_path(void) {
    const char *p = getenv("BDSP_MENU_CONFIG");
    return (p && *p) ? p : "work/recomp/bdsp_menu.cfg";
}

static int f10_tab_rows(int tab) {
    if (tab == F10_TAB_VICTORY_CRY) return VC_ROW_COUNT;
    if (tab == F10_TAB_EXP) return EXP_ROW_COUNT;
    return SET_ROW_COUNT;
}

static void f10_toast_locked(const char *msg, int style) {
    snprintf(M.toast_msg, sizeof M.toast_msg, "%s", msg);
    M.toast_style = style;
    M.toast_until_ns = SDL_GetTicksNS() + (style > 0 ? 3200000000ull : 2400000000ull);
}

void victory_cry_notify_toast(const char *msg) {
    pthread_mutex_lock(&M.lock);
    f10_toast_locked(msg, 1);
    pthread_mutex_unlock(&M.lock);
}

void exp_mult_notify_toast(const char *msg) {
    pthread_mutex_lock(&M.lock);
    f10_toast_locked(msg, 2);
    pthread_mutex_unlock(&M.lock);
}

static void f10_sync_pause_audio_locked(void) {
    int want_pause = (M.open && M.pause_in_menu) || (M.unfocused && M.pause_unfocus);
    g_bdsp_paused = want_pause;
    int want_audio = !M.muted && !(M.unfocused && M.pause_unfocus);
    audio_output_set_active(want_audio);
}

static void f10_apply_fps_locked(void) {
    int target = (M.turbo_hold || M.turbo_toggle) ? M.turbo_fps : M.base_fps;
    bdsp_set_fps(target);
}

static void f10_save_cfg_locked(void) {
    VictoryCryConfig vc;
    victory_cry_get(&vc);
    ExpMultConfig em;
    exp_mult_get(&em);
    const char *path = f10_cfg_path();
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "fps=%d\n", M.base_fps);
    fprintf(f, "turbo_fps=%d\n", M.turbo_fps);
    fprintf(f, "hud=%d\n", M.hud);
    fprintf(f, "fullscreen=%d\n", M.fullscreen);
    fprintf(f, "size_idx=%d\n", M.size_idx);
    fprintf(f, "handheld=%d\n", M.handheld);
    fprintf(f, "no_msaa=%d\n", M.no_msaa);
    fprintf(f, "pause_in_menu=%d\n", M.pause_in_menu);
    fprintf(f, "pause_unfocus=%d\n", M.pause_unfocus);
    fprintf(f, "volume=%d\n", M.volume_pct);
    fprintf(f, "muted=%d\n", M.muted);
    fprintf(f, "vc_enabled=%d\n", vc.enabled);
    fprintf(f, "vc_hp=%d\n", vc.restore_hp);
    fprintf(f, "vc_pp=%d\n", vc.restore_pp);
    fprintf(f, "vc_status=%d\n", vc.cure_status);
    fprintf(f, "vc_revive=%d\n", vc.revive_fainted);
    fprintf(f, "vc_trigger=%d\n", vc.trigger_mode);
    fprintf(f, "vc_toast=%d\n", vc.show_toast);
    fprintf(f, "exp_enabled=%d\n", em.enabled);
    fprintf(f, "exp_active_pct=%d\n", em.active_pct);
    fprintf(f, "exp_share_pct=%d\n", em.share_pct);
    fprintf(f, "exp_toast=%d\n", em.show_toast);
    if (fclose(f) == 0) rename(tmp, path);
}

static void f10_load_cfg_locked(void) {
    if (M.inited) return;
    M.inited = 1;
    M.base_fps = (int)g_bdsp_fps;
    snprintf(M.backup_status, sizeof M.backup_status, "[ CREATE BACKUP ]");
    const char *hh_env = getenv("BDSP_HANDHELD");
    if (hh_env && *hh_env) M.handheld = atoi(hh_env) != 0;
    const char *msaa_env = getenv("BDSP_NO_MSAA");
    if (msaa_env && *msaa_env) M.no_msaa = atoi(msaa_env) != 0;
    const char *hud_env = getenv("BDSP_PERF_HUD");
    if (hud_env && *hud_env) {
        int h = atoi(hud_env);
        if (h >= 0 && h <= 2) M.hud = h;
    }
    if (getenv("BDSP_F10_OPEN") && atoi(getenv("BDSP_F10_OPEN"))) M.open = 1;
    if (getenv("BDSP_F10_TAB")) {
        int t = atoi(getenv("BDSP_F10_TAB"));
        if (t >= 0 && t < F10_TAB_COUNT) M.tab = t;
    }
    VictoryCryConfig vc;
    victory_cry_get(&vc);
    ExpMultConfig em;
    exp_mult_get(&em);
    FILE *f = fopen(f10_cfg_path(), "r");
    if (!f) return;
    char line[128];
    int cfg_fps = 0;
    while (fgets(line, sizeof line, f)) {
        int v = 0;
        if (sscanf(line, "fps=%d", &v) == 1) cfg_fps = v;
        else if (sscanf(line, "turbo_fps=%d", &v) == 1 && (v == 120 || v == 240)) M.turbo_fps = v;
        else if (sscanf(line, "hud=%d", &v) == 1 && v >= 0 && v <= 2) M.hud = v;
        else if (sscanf(line, "fullscreen=%d", &v) == 1) { M.fullscreen = v != 0; M.req_fullscreen = M.fullscreen; }
        else if (sscanf(line, "size_idx=%d", &v) == 1 && v >= 0 && v < 4) M.size_idx = v;
        else if (sscanf(line, "handheld=%d", &v) == 1 && !hh_env) M.handheld = v != 0;
        else if (sscanf(line, "no_msaa=%d", &v) == 1 && !msaa_env) M.no_msaa = v != 0;
        else if (sscanf(line, "pause_in_menu=%d", &v) == 1) M.pause_in_menu = v != 0;
        else if (sscanf(line, "pause_unfocus=%d", &v) == 1) M.pause_unfocus = v != 0;
        else if (sscanf(line, "volume=%d", &v) == 1 && v >= 0 && v <= 100) M.volume_pct = (v / 10) * 10;
        else if (sscanf(line, "muted=%d", &v) == 1) M.muted = v != 0;
        else if (sscanf(line, "vc_enabled=%d", &v) == 1) vc.enabled = v != 0;
        else if (sscanf(line, "vc_hp=%d", &v) == 1) vc.restore_hp = v != 0;
        else if (sscanf(line, "vc_pp=%d", &v) == 1) vc.restore_pp = v != 0;
        else if (sscanf(line, "vc_status=%d", &v) == 1) vc.cure_status = v != 0;
        else if (sscanf(line, "vc_revive=%d", &v) == 1) vc.revive_fainted = v != 0;
        else if (sscanf(line, "vc_trigger=%d", &v) == 1 && v >= 0 && v <= 2) vc.trigger_mode = v;
        else if (sscanf(line, "vc_toast=%d", &v) == 1) vc.show_toast = v != 0;
        else if (sscanf(line, "exp_enabled=%d", &v) == 1) em.enabled = v != 0;
        else if (sscanf(line, "exp_active_pct=%d", &v) == 1) em.active_pct = v;
        else if (sscanf(line, "exp_share_pct=%d", &v) == 1) em.share_pct = v;
        else if (sscanf(line, "exp_toast=%d", &v) == 1) em.show_toast = v != 0;
    }
    fclose(f);
    victory_cry_set(&vc);
    exp_mult_set(&em);
    if (cfg_fps && !getenv("BDSP_FPS")) { M.base_fps = cfg_fps; f10_apply_fps_locked(); }
    audio_output_set_gain((float)M.volume_pct / 100.0f);
    if (M.muted) audio_output_set_active(0);
}

static void f10_backup_save_locked(void) {
    const char *src = "work/recomp/save/save_1/SaveData.bin";
    FILE *in = fopen(src, "rb");
    if (!in) {
        snprintf(M.backup_status, sizeof M.backup_status, "NO SAVE YET");
        f10_toast_locked("No SaveData.bin found yet", 0);
        return;
    }
    mkdir("work/recomp/save", 0755);
    mkdir("work/recomp/save/backups", 0755);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char dst[256];
    snprintf(dst, sizeof dst, "work/recomp/save/backups/SaveData-%04d%02d%02d-%02d%02d%02d.bin",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        snprintf(M.backup_status, sizeof M.backup_status, "WRITE FAILED");
        f10_toast_locked("Save backup failed", 0);
        return;
    }
    uint8_t buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    if (ferror(in) || fclose(out) != 0) ok = 0;
    fclose(in);
    if (ok) {
        snprintf(M.backup_status, sizeof M.backup_status, "SAVED (%02d:%02d:%02d)", tm.tm_hour, tm.tm_min, tm.tm_sec);
        f10_toast_locked("Save backed up!", 0);
    } else {
        snprintf(M.backup_status, sizeof M.backup_status, "BACKUP FAILED");
        f10_toast_locked("Save backup failed", 0);
    }
}

static void *f10_keepalive_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&M.lock);
        int open = M.open;
        pthread_mutex_unlock(&M.lock);
        if (!open) break;
        uint64_t now = SDL_GetTicksNS();
        if (now - vk_last_game_present_ns() > 25000000ull && !swkbd_ui_visible()) {
            backend_represent();
        }
        SDL_Delay(16);
    }
    pthread_mutex_lock(&M.lock);
    M.keepalive_running = 0;
    pthread_mutex_unlock(&M.lock);
    return NULL;
}

static void f10_set_open_locked(int open) {
    if (M.open == open) return;
    M.open = open;
    f10_sync_pause_audio_locked();
    if (open && !M.keepalive_running) {
        M.keepalive_running = 1;
        if (pthread_create(&M.keepalive_th, NULL, f10_keepalive_main, NULL) == 0)
            pthread_detach(M.keepalive_th);
        else
            M.keepalive_running = 0;
    }
}

static void f10_step_settings_locked(int row, int dir) {
    switch (row) {
    case SET_ROW_FPS: {
        int cur = M.base_fps, idx = 1;
        for (int i = 0; i < 4; i++) if (kF10FpsVals[i] == cur) idx = i;
        idx = (idx + dir + 4) % 4;
        M.base_fps = kF10FpsVals[idx];
        f10_apply_fps_locked();
        f10_save_cfg_locked();
        break;
    }
    case SET_ROW_TURBO_SPEED:
        M.turbo_fps = (M.turbo_fps == 240) ? 120 : 240;
        f10_apply_fps_locked();
        f10_save_cfg_locked();
        break;
    case SET_ROW_HUD:
        M.hud = (M.hud + dir + 3) % 3;
        f10_save_cfg_locked();
        break;
    case SET_ROW_WINMODE:
        M.fullscreen = !M.fullscreen;
        M.req_fullscreen = M.fullscreen;
        f10_save_cfg_locked();
        break;
    case SET_ROW_WINSIZE:
        M.size_idx = (M.size_idx + dir + 4) % 4;
        M.req_size_idx = M.size_idx;
        f10_save_cfg_locked();
        break;
    case SET_ROW_PROFILE:
        M.handheld = !M.handheld;
        f10_save_cfg_locked();
        break;
    case SET_ROW_MSAA:
        M.no_msaa = !M.no_msaa;
        f10_save_cfg_locked();
        break;
    case SET_ROW_AUDIO:
        M.muted = !M.muted;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case SET_ROW_VOLUME:
        M.volume_pct += dir * 10;
        if (M.volume_pct < 0) M.volume_pct = 0;
        if (M.volume_pct > 100) M.volume_pct = 100;
        audio_output_set_gain((float)M.volume_pct / 100.0f);
        if (M.volume_pct > 0 && M.muted) { M.muted = 0; f10_sync_pause_audio_locked(); }
        f10_save_cfg_locked();
        break;
    case SET_ROW_PAUSE:
        M.pause_in_menu = !M.pause_in_menu;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case SET_ROW_UNFOCUS:
        M.pause_unfocus = !M.pause_unfocus;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case SET_ROW_SHOT:
        f10_set_open_locked(0);
        M.req_shot = 1;
        break;
    case SET_ROW_BACKUP:
        f10_backup_save_locked();
        break;
    case SET_ROW_RESUME:
        f10_set_open_locked(0);
        break;
    case SET_ROW_QUIT:
        M.req_quit = 1;
        break;
    default: break;
    }
}

static void f10_step_vc_locked(int row, int dir) {
    VictoryCryConfig vc;
    victory_cry_get(&vc);
    switch (row) {
    case VC_ROW_ENABLED:
        vc.enabled = !vc.enabled;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        f10_toast_locked(vc.enabled ? "* VICTORY CRY: ENABLED" : "Victory Cry: OFF", vc.enabled);
        break;
    case VC_ROW_HP:
        vc.restore_hp = !vc.restore_hp;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_PP:
        vc.restore_pp = !vc.restore_pp;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_STATUS:
        vc.cure_status = !vc.cure_status;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_REVIVE:
        vc.revive_fainted = !vc.revive_fainted;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_TRIGGER:
        vc.trigger_mode = (vc.trigger_mode + dir + 3) % 3;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_TOAST:
        vc.show_toast = !vc.show_toast;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        break;
    case VC_ROW_PRESET_FULL:
        vc.enabled = 1; vc.restore_hp = 1; vc.restore_pp = 1; vc.cure_status = 1;
        vc.revive_fainted = 1; vc.trigger_mode = VC_TRIGGER_WIN_CAPTURE; vc.show_toast = 1;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        f10_toast_locked("* Preset: Persona Full + Revive!", 1);
        break;
    case VC_ROW_PRESET_NUZLOCKE:
        vc.enabled = 1; vc.restore_hp = 1; vc.restore_pp = 1; vc.cure_status = 1;
        vc.revive_fainted = 0; vc.trigger_mode = VC_TRIGGER_WIN_CAPTURE; vc.show_toast = 1;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        f10_toast_locked("* Preset: Nuzlocke Safe (Alive Only)", 1);
        break;
    case VC_ROW_PRESET_PP_GRIND:
        vc.enabled = 1; vc.restore_hp = 0; vc.restore_pp = 1; vc.cure_status = 0;
        vc.revive_fainted = 0; vc.trigger_mode = VC_TRIGGER_WIN_CAPTURE; vc.show_toast = 1;
        victory_cry_set(&vc);
        f10_save_cfg_locked();
        f10_toast_locked("* Preset: PP Grind Only", 1);
        break;
    case VC_ROW_STATS:
        break;
    case VC_ROW_RESUME:
        f10_set_open_locked(0);
        break;
    default: break;
    }
}

static int find_nearest_idx(const int *arr, int n, int v) {
    int best = 0;
    int best_d = 1000000;
    for (int i = 0; i < n; i++) {
        int d = arr[i] > v ? arr[i] - v : v - arr[i];
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

static void f10_step_exp_locked(int row, int dir) {
    ExpMultConfig em;
    exp_mult_get(&em);
    switch (row) {
    case EXP_ROW_ENABLED:
        em.enabled = !em.enabled;
        exp_mult_set(&em);
        f10_save_cfg_locked();
        f10_toast_locked(em.enabled ? "EXP Multiplier: ENABLED" : "EXP Multiplier: OFF (Vanilla)", em.enabled ? 2 : 0);
        break;
    case EXP_ROW_SHARE_MULT: {
        int idx = find_nearest_idx(kExpSharePcts, 9, em.share_pct);
        idx = (idx + dir + 9) % 9;
        em.share_pct = kExpSharePcts[idx];
        exp_mult_set(&em);
        f10_save_cfg_locked();
        break;
    }
    case EXP_ROW_ACTIVE_MULT: {
        int idx = find_nearest_idx(kExpActivePcts, 7, em.active_pct);
        idx = (idx + dir + 7) % 7;
        em.active_pct = kExpActivePcts[idx];
        exp_mult_set(&em);
        f10_save_cfg_locked();
        break;
    }
    case EXP_ROW_TOAST:
        em.show_toast = !em.show_toast;
        exp_mult_set(&em);
        f10_save_cfg_locked();
        break;
    case EXP_ROW_PRESET_CLASSIC:
        em.enabled = 1; em.active_pct = 100; em.share_pct = 0; em.show_toast = 1;
        exp_mult_set(&em); f10_save_cfg_locked();
        f10_toast_locked("EXP Preset: Classic Gen 4 (Exp. Share OFF)", 2);
        break;
    case EXP_ROW_PRESET_HALF:
        em.enabled = 1; em.active_pct = 100; em.share_pct = 50; em.show_toast = 1;
        exp_mult_set(&em); f10_save_cfg_locked();
        f10_toast_locked("EXP Preset: Anti-Overlevel (25% Share)", 2);
        break;
    case EXP_ROW_PRESET_FULL_SHARE:
        em.enabled = 1; em.active_pct = 100; em.share_pct = 200; em.show_toast = 1;
        exp_mult_set(&em); f10_save_cfg_locked();
        f10_toast_locked("EXP Preset: Full Share (100% Bench EXP)", 2);
        break;
    case EXP_ROW_PRESET_2X:
        em.enabled = 1; em.active_pct = 200; em.share_pct = 200; em.show_toast = 1;
        exp_mult_set(&em); f10_save_cfg_locked();
        f10_toast_locked("EXP Preset: Fast Grind (2x All EXP)", 2);
        break;
    case EXP_ROW_PRESET_5X:
        em.enabled = 1; em.active_pct = 500; em.share_pct = 500; em.show_toast = 1;
        exp_mult_set(&em); f10_save_cfg_locked();
        f10_toast_locked("EXP Preset: Turbo Leveling (5x All EXP)", 2);
        break;
    case EXP_ROW_STATS:
        break;
    case EXP_ROW_RESUME:
        f10_set_open_locked(0);
        break;
    default: break;
    }
}

static void f10_step_row_locked(int row, int dir) {
    if (M.tab == F10_TAB_VICTORY_CRY) f10_step_vc_locked(row, dir);
    else if (M.tab == F10_TAB_EXP) f10_step_exp_locked(row, dir);
    else f10_step_settings_locked(row, dir);
}

static int f10_row_is_steppable(int tab, int row) {
    if (tab == F10_TAB_VICTORY_CRY) return row < VC_ROW_PRESET_FULL;
    if (tab == F10_TAB_EXP) return row < EXP_ROW_PRESET_CLASSIC;
    return row < SET_ROW_SHOT;
}

int menu_take_screenshot_path(char *out, size_t cap) {
    pthread_mutex_lock(&M.lock);
    if (!M.req_shot) {
        pthread_mutex_unlock(&M.lock);
        return 0;
    }
    M.req_shot = 0;
    mkdir("work/recomp/shots", 0755);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(out, cap, "work/recomp/shots/bdsp-%04d%02d%02d-%02d%02d%02d.png",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    char msg[96];
    snprintf(msg, sizeof msg, "Screenshot saved: bdsp-%02d%02d%02d.png", tm.tm_hour, tm.tm_min, tm.tm_sec);
    f10_toast_locked(msg, 0);
    pthread_mutex_unlock(&M.lock);
    return 1;
}

bool menu_is_open(void) {
    pthread_mutex_lock(&M.lock);
    int o = M.open;
    pthread_mutex_unlock(&M.lock);
    return o != 0;
}

bool menu_handle_event(const SDL_Event *e) {
    if (!e || swkbd_ui_active()) return false;
    pthread_mutex_lock(&M.lock);
    f10_load_cfg_locked();

    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST || e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        M.unfocused = (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) ? 1 : 0;
        if (M.unfocused) { M.turbo_hold = 0; f10_apply_fps_locked(); }
        f10_sync_pause_audio_locked();
        pthread_mutex_unlock(&M.lock);
        return false;
    }

    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
        SDL_Keycode k = e->key.key;
        if (k == SDLK_EQUALS || k == SDLK_PLUS || k == SDLK_KP_PLUS) M.kb_plus_held = 1;
        if (k == SDLK_MINUS || k == SDLK_KP_MINUS) M.kb_minus_held = 1;
        if (k == SDLK_F10 || (M.kb_plus_held && M.kb_minus_held &&
            (k == SDLK_EQUALS || k == SDLK_PLUS || k == SDLK_KP_PLUS || k == SDLK_MINUS || k == SDLK_KP_MINUS))) {
            f10_set_open_locked(!M.open);
            pthread_mutex_unlock(&M.lock);
            return true;
        }
        if (!M.open) {
            if (k == SDLK_TAB) {
                M.turbo_hold = 1;
                f10_apply_fps_locked();
                pthread_mutex_unlock(&M.lock);
                return true;
            }
            if (k == SDLK_F8) {
                M.turbo_toggle = !M.turbo_toggle;
                f10_apply_fps_locked();
                char msg[96];
                if (M.turbo_toggle) snprintf(msg, sizeof msg, "Turbo Fast-Forward: ON (%d FPS)", M.turbo_fps);
                else snprintf(msg, sizeof msg, "Turbo Fast-Forward: OFF (%d FPS)", M.base_fps);
                f10_toast_locked(msg, 0);
                pthread_mutex_unlock(&M.lock);
                return true;
            }
            if (k == SDLK_F9) {
                M.muted = !M.muted;
                f10_sync_pause_audio_locked();
                f10_save_cfg_locked();
                f10_toast_locked(M.muted ? "Audio: Muted" : "Audio: On", 0);
                pthread_mutex_unlock(&M.lock);
                return true;
            }
            if (k == SDLK_F12) {
                M.req_shot = 1;
                pthread_mutex_unlock(&M.lock);
                return true;
            }
            if (k == SDLK_F5 || k == SDLK_F6 || k == SDLK_F7) {
                M.base_fps = (k == SDLK_F5) ? 30 : (k == SDLK_F6) ? 60 : 120;
                M.turbo_toggle = 0;
                f10_apply_fps_locked();
                f10_save_cfg_locked();
                char msg[64];
                snprintf(msg, sizeof msg, "Frame Rate: %d FPS", M.base_fps);
                f10_toast_locked(msg, 0);
                pthread_mutex_unlock(&M.lock);
                return true;
            }
        }
    } else if (e->type == SDL_EVENT_KEY_UP) {
        SDL_Keycode k = e->key.key;
        if (k == SDLK_EQUALS || k == SDLK_PLUS || k == SDLK_KP_PLUS) M.kb_plus_held = 0;
        if (k == SDLK_MINUS || k == SDLK_KP_MINUS) M.kb_minus_held = 0;
        if (k == SDLK_TAB && M.turbo_hold) {
            M.turbo_hold = 0;
            f10_apply_fps_locked();
            pthread_mutex_unlock(&M.lock);
            return true;
        }
    }

    if (!M.open) {
        pthread_mutex_unlock(&M.lock);
        return false;
    }

    int nrows = f10_tab_rows(M.tab);
    int *sel = &M.selected[M.tab];
    bool consumed = false;
    if (e->type == SDL_EVENT_KEY_DOWN) {
        SDL_Keycode k = e->key.key;
        if (k == SDLK_ESCAPE) {
            f10_set_open_locked(0);
            consumed = true;
        } else if (k == SDLK_Q || k == SDLK_LEFTBRACKET) {
            M.tab = (M.tab + F10_TAB_COUNT - 1) % F10_TAB_COUNT;
            consumed = true;
        } else if (k == SDLK_E || k == SDLK_TAB || k == SDLK_RIGHTBRACKET) {
            M.tab = (M.tab + 1) % F10_TAB_COUNT;
            consumed = true;
        } else if (k == SDLK_UP || k == SDLK_W) {
            *sel = (*sel + nrows - 1) % nrows;
            consumed = true;
        } else if (k == SDLK_DOWN || k == SDLK_S) {
            *sel = (*sel + 1) % nrows;
            consumed = true;
        } else if (k == SDLK_LEFT || k == SDLK_A) {
            if (f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, -1);
            consumed = true;
        } else if (k == SDLK_RIGHT || k == SDLK_D) {
            if (f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, +1);
            consumed = true;
        } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE || k == SDLK_K) {
            f10_step_row_locked(*sel, +1);
            consumed = true;
        } else if (k == SDLK_BACKSPACE || k == SDLK_J) {
            f10_set_open_locked(0);
            consumed = true;
        } else {
            consumed = true;
        }
    } else if (e->type == SDL_EVENT_KEY_UP) {
        consumed = true;
    } else if (e->type == SDL_EVENT_MOUSE_MOTION) {
        float mx = e->motion.x * M.win_scale_x, my = e->motion.y * M.win_scale_y;
        if (mx >= M.panel_x && mx <= M.panel_x + M.panel_w && M.row_step > 0) {
            int r = (int)((my - M.row_y0) / M.row_step);
            if (r >= 0 && r < M.cur_row_count) *sel = r;
        }
        consumed = true;
    } else if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && e->button.button == SDL_BUTTON_LEFT) {
        float mx = e->button.x * M.win_scale_x, my = e->button.y * M.win_scale_y;
        if (mx < M.panel_x || mx > M.panel_x + M.panel_w || my < M.panel_y || my > M.panel_y + M.panel_h) {
            f10_set_open_locked(0);
        } else if (my >= M.tab_y0 && my <= M.tab_y1) {
            int t = (int)((mx - M.panel_x) / (M.panel_w / (float)F10_TAB_COUNT));
            if (t < 0) t = 0;
            if (t >= F10_TAB_COUNT) t = F10_TAB_COUNT - 1;
            M.tab = t;
        } else if (M.row_step > 0) {
            int r = (int)((my - M.row_y0) / M.row_step);
            if (r >= 0 && r < M.cur_row_count) {
                *sel = r;
                int dir = (mx < M.panel_x + M.panel_w * 0.72f && f10_row_is_steppable(M.tab, r)) ? -1 : +1;
                if (!f10_row_is_steppable(M.tab, r)) dir = +1;
                f10_step_row_locked(r, dir);
            }
        }
        consumed = true;
    } else if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        int b = e->gbutton.button;
        if (b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)
            M.tab = (M.tab + F10_TAB_COUNT - 1) % F10_TAB_COUNT;
        else if (b == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)
            M.tab = (M.tab + 1) % F10_TAB_COUNT;
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_UP) *sel = (*sel + nrows - 1) % nrows;
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_DOWN) *sel = (*sel + 1) % nrows;
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_LEFT && f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, -1);
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_RIGHT && f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, +1);
        else if (b == SDL_GAMEPAD_BUTTON_SOUTH) f10_step_row_locked(*sel, +1);
        else if (b == SDL_GAMEPAD_BUTTON_EAST) f10_set_open_locked(0);
        consumed = true;
    }
    pthread_mutex_unlock(&M.lock);
    return consumed;
}

// Called at 250 Hz by pad_sdl.c before passing PadState to the game.
// Handles Start+Select (+/-) menu toggle and full D-Pad / Left-Stick / L,R / A,B navigation.
int menu_handle_pad(PadState *s) {
    if (!s || swkbd_ui_active()) return 0;
    pthread_mutex_lock(&M.lock);
    f10_load_cfg_locked();

    uint64_t b = s->buttons;
    const uint64_t kChord = (1ull << PB_PLUS) | (1ull << PB_MINUS);
    int chord_now = ((b & kChord) == kChord);
    int toggled_this_tick = 0;

    if (chord_now && !M.pad_chord_prev) {
        f10_set_open_locked(!M.open);
        M.pad_suppress_mask |= kChord;
        M.pad_rep_dir = 0;
        toggled_this_tick = 1;
    }
    M.pad_chord_prev = chord_now;

    if (!M.open) {
        M.pad_prev_buttons = b;
        M.pad_stick_dir = 0;
        M.pad_prev_dir = 0;
        M.pad_rep_dir = 0;
        if (M.pad_suppress_mask) {
            M.pad_suppress_mask &= b;
            s->buttons &= ~M.pad_suppress_mask;
        }
        pthread_mutex_unlock(&M.lock);
        return 0;
    }

    if (!toggled_this_tick) {
        uint64_t now = SDL_GetTicksNS();
        int nrows = f10_tab_rows(M.tab);
        int *sel = &M.selected[M.tab];

        // Analog left stick -> dominant cardinal direction with hysteresis (ly > 0 is UP)
        int32_t lx = s->stick[0], ly = s->stick[1];
        int32_t ax = lx < 0 ? -lx : lx;
        int32_t ay = ly < 0 ? -ly : ly;
        int sdir = M.pad_stick_dir;
        if (ax < 10000 && ay < 10000) {
            sdir = 0;
        } else if (ax >= 18000 || ay >= 18000) {
            if (ax > ay) sdir = (lx > 0) ? 8 : 4;   // RIGHT : LEFT
            else sdir = (ly > 0) ? 1 : 2;           // UP : DOWN
        }
        M.pad_stick_dir = sdir;

        int dir_now = sdir;
        if (b & (1ull << PB_UP))    dir_now |= 1;
        if (b & (1ull << PB_DOWN))  dir_now |= 2;
        if (b & (1ull << PB_LEFT))  dir_now |= 4;
        if (b & (1ull << PB_RIGHT)) dir_now |= 8;

        int dir_edge = dir_now & ~M.pad_prev_dir;
        int fire_dir = 0;
        if (dir_edge) {
            // Prioritize vertical over horizontal if pressed on same tick
            fire_dir = (dir_edge & 1) ? 1 : (dir_edge & 2) ? 2 : (dir_edge & 4) ? 4 : 8;
            M.pad_rep_dir = fire_dir;
            M.pad_rep_next_ns = now + 320000000ull; // 320 ms initial delay
        } else if (M.pad_rep_dir && (dir_now & M.pad_rep_dir)) {
            if (now >= M.pad_rep_next_ns) {
                fire_dir = M.pad_rep_dir;
                M.pad_rep_next_ns = now + 95000000ull; // 95 ms repeat
            }
        } else {
            M.pad_rep_dir = 0;
        }
        M.pad_prev_dir = dir_now;

        if (fire_dir == 1) *sel = (*sel + nrows - 1) % nrows;
        else if (fire_dir == 2) *sel = (*sel + 1) % nrows;
        else if (fire_dir == 4 && f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, -1);
        else if (fire_dir == 8 && f10_row_is_steppable(M.tab, *sel)) f10_step_row_locked(*sel, +1);

        uint64_t pressed = b & ~M.pad_prev_buttons;
        if (pressed & ((1ull << PB_L) | (1ull << PB_ZL))) {
            M.tab = (M.tab + F10_TAB_COUNT - 1) % F10_TAB_COUNT;
        } else if (pressed & ((1ull << PB_R) | (1ull << PB_ZR))) {
            M.tab = (M.tab + 1) % F10_TAB_COUNT;
        } else if (pressed & (1ull << PB_A)) {
            f10_step_row_locked(*sel, +1);
            if (!M.open) M.pad_suppress_mask |= b;
        } else if (pressed & (1ull << PB_B)) {
            f10_set_open_locked(0);
            M.pad_suppress_mask |= b;
        }
    }

    M.pad_prev_buttons = b;
    int block_game = M.open || M.pad_suppress_mask != 0;
    if (!M.open && M.pad_suppress_mask) {
        M.pad_suppress_mask &= b;
        s->buttons &= ~M.pad_suppress_mask;
        block_game = 0;
    }
    pthread_mutex_unlock(&M.lock);
    return block_game;
}

void menu_apply_window_requests(void *sdl_window) {
    SDL_Window *win = (SDL_Window *)sdl_window;
    pthread_mutex_lock(&M.lock);
    f10_load_cfg_locked();
    if (M.req_quit) {
        M.req_quit = 0;
        pthread_mutex_unlock(&M.lock);
        vk_pipeline_cache_save();
        exit(0);
    }
    if (win && (uintptr_t)win > 1) {
        int lw = 0, lh = 0, pw = 0, ph = 0;
        if (SDL_GetWindowSize(win, &lw, &lh) && SDL_GetWindowSizeInPixels(win, &pw, &ph) && lw > 0 && lh > 0) {
            M.win_scale_x = (float)pw / (float)lw;
            M.win_scale_y = (float)ph / (float)lh;
        }
        M.fullscreen = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) ? 1 : 0;
        if (M.req_fullscreen >= 0) {
            int fs = M.req_fullscreen;
            M.req_fullscreen = -1;
            pthread_mutex_unlock(&M.lock);
            SDL_SetWindowFullscreen(win, fs != 0);
            return;
        }
        if (M.req_size_idx >= 0 && M.req_size_idx < 4) {
            int idx = M.req_size_idx;
            M.req_size_idx = -1;
            int is_fs = M.fullscreen;
            pthread_mutex_unlock(&M.lock);
            if (!is_fs) SDL_SetWindowSize(win, kF10WinSizes[idx][0], kF10WinSizes[idx][1]);
            return;
        }
    }
    pthread_mutex_unlock(&M.lock);
}

// ---- lightweight immediate-mode 2D draw list for F10 menu, Perf HUD & Toasts
typedef struct {
    SwkbdVtx *v;
    int nv, cap;
    struct { int first, count, kind; float a[4], b[4]; } d[512]; // kind: 0=white, 1=atlas, 2=frame
    int nd;
} F10Draw;

static F10Draw g_f10d;

static void f10d_reset(void) { g_f10d.nv = 0; g_f10d.nd = 0; }

static SwkbdVtx *f10d_alloc(int n) {
    if (g_f10d.nv + n > g_f10d.cap) {
        int nc = g_f10d.cap ? g_f10d.cap * 2 : 8192;
        while (nc < g_f10d.nv + n) nc *= 2;
        SwkbdVtx *nv = realloc(g_f10d.v, (size_t)nc * sizeof *nv);
        if (!nv) return NULL;
        g_f10d.v = nv; g_f10d.cap = nc;
    }
    SwkbdVtx *p = g_f10d.v + g_f10d.nv;
    g_f10d.nv += n;
    return p;
}

static void f10d_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    if (g_f10d.nd >= 512 || w <= 0 || h <= 0) return;
    int first = g_f10d.nv;
    SwkbdVtx *v = f10d_alloc(6);
    if (!v) return;
    float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    float px[6] = {x0, x1, x0, x1, x1, x0}, py[6] = {y0, y0, y1, y0, y1, y1};
    for (int i = 0; i < 6; i++) {
        v[i].pos[0] = px[i]; v[i].pos[1] = py[i]; v[i].uv[0] = 0.5f; v[i].uv[1] = 0.5f;
        v[i].col[0] = r; v[i].col[1] = g; v[i].col[2] = b; v[i].col[3] = a;
    }
    if (g_f10d.nd > 0 && g_f10d.d[g_f10d.nd - 1].kind == 0 && g_f10d.d[g_f10d.nd - 1].first + g_f10d.d[g_f10d.nd - 1].count == first) {
        g_f10d.d[g_f10d.nd - 1].count += 6;
    } else {
        g_f10d.d[g_f10d.nd].first = first; g_f10d.d[g_f10d.nd].count = 6; g_f10d.d[g_f10d.nd].kind = 0;
        g_f10d.nd++;
    }
}

static void f10d_frame(float x, float y, float w, float h, float rad, float r, float g, float b, float a) {
    if (g_f10d.nd >= 512) return;
    int first = g_f10d.nv;
    SwkbdVtx *v = f10d_alloc(6);
    if (!v) return;
    float pad = 10.0f;
    float hw = w * 0.5f, hh = h * 0.5f;
    float x0 = x - pad, y0 = y - pad, x1 = x + w + pad, y1 = y + h + pad;
    float u0 = -hw - pad, v0 = -hh - pad, u1 = hw + pad, v1 = hh + pad;
    float px[6] = {x0, x1, x0, x1, x1, x0}, py[6] = {y0, y0, y1, y0, y1, y1};
    float ux[6] = {u0, u1, u0, u1, u1, u0}, uy[6] = {v0, v0, v1, v0, v1, v1};
    for (int i = 0; i < 6; i++) {
        v[i].pos[0] = px[i]; v[i].pos[1] = py[i]; v[i].uv[0] = ux[i]; v[i].uv[1] = uy[i];
        v[i].col[0] = r; v[i].col[1] = g; v[i].col[2] = b; v[i].col[3] = a;
    }
    int idx = g_f10d.nd++;
    g_f10d.d[idx].first = first; g_f10d.d[idx].count = 6; g_f10d.d[idx].kind = 2;
    g_f10d.d[idx].a[0] = hw; g_f10d.d[idx].a[1] = hh; g_f10d.d[idx].a[2] = rad; g_f10d.d[idx].a[3] = 1.0f;
    g_f10d.d[idx].b[0] = r; g_f10d.d[idx].b[1] = g; g_f10d.d[idx].b[2] = b; g_f10d.d[idx].b[3] = a;
}

static void f10d_text(const char *str, float x, float y, float w, float h, float px, int align, float r, float g, float b, float a) {
    if (!str || !*str || g_f10d.nd >= 512) return;
    LytItem it = {0};
    it.str = str;
    it.font_size[0] = px;
    it.origin = (uint8_t)(align & 3);
    float X[4] = {x, x + w, x, x + w};
    float Y[4] = {y, y, y + h, y + h};
    SwkbdGlyph gl[128];
    int ng = swkbd_text_place(&it, 1.0f, X, Y, gl, 128);
    if (ng <= 0) return;
    int first = g_f10d.nv;
    SwkbdVtx *v = f10d_alloc(ng * 6);
    if (!v) return;
    for (int i = 0; i < ng; i++) {
        SwkbdGlyph *q = &gl[i];
        float pxa[6] = {q->x0, q->x1, q->x0, q->x1, q->x1, q->x0};
        float pya[6] = {q->y0, q->y0, q->y1, q->y0, q->y1, q->y1};
        float uxa[6] = {q->u0, q->u1, q->u0, q->u1, q->u1, q->u0};
        float uya[6] = {q->v0, q->v0, q->v1, q->v0, q->v1, q->v1};
        for (int k = 0; k < 6; k++) {
            SwkbdVtx *o = &v[i * 6 + k];
            o->pos[0] = pxa[k]; o->pos[1] = pya[k]; o->uv[0] = uxa[k]; o->uv[1] = uya[k];
            o->col[0] = r; o->col[1] = g; o->col[2] = b; o->col[3] = a;
        }
    }
    if (g_f10d.nd > 0 && g_f10d.d[g_f10d.nd - 1].kind == 1 && g_f10d.d[g_f10d.nd - 1].first + g_f10d.d[g_f10d.nd - 1].count == first) {
        g_f10d.d[g_f10d.nd - 1].count += ng * 6;
    } else {
        g_f10d.d[g_f10d.nd].first = first; g_f10d.d[g_f10d.nd].count = ng * 6; g_f10d.d[g_f10d.nd].kind = 1;
        g_f10d.nd++;
    }
}

static void f10_sample_perf_locked(void) {
    uint64_t now = SDL_GetTicksNS();
    uint64_t gns = vk_last_game_present_ns();
    if (gns != M.last_game_ns) {
        M.last_game_ns = gns;
        M.fps_frames++;
    }
    if (!M.fps_win_ns) M.fps_win_ns = now;
    uint64_t dt = now - M.fps_win_ns;
    if (dt >= 500000000ull) {
        if (M.fps_frames > 0) {
            M.cur_fps = (float)M.fps_frames * 1e9f / (float)dt;
            M.cur_ms = 1000.0f / M.cur_fps;
        } else if (!M.open) {
            M.cur_fps = 0.0f;
            M.cur_ms = 0.0f;
        }
        M.fps_frames = 0;
        M.fps_win_ns = now;
    }
    if (now - M.last_rss_ns >= 1000000000ull) {
        M.last_rss_ns = now;
        FILE *f = fopen("/proc/self/statm", "r");
        if (f) {
            unsigned long vm = 0, rss = 0;
            if (fscanf(f, "%lu %lu", &vm, &rss) == 2) {
                long pg = sysconf(_SC_PAGESIZE);
                M.cur_rss_mb = (float)((double)rss * (double)(pg > 0 ? pg : 4096) / (1024.0 * 1024.0));
            }
            fclose(f);
        }
    }
}

static int f10_text_ready;

static void f10_ensure_resources(void) {
    if (!f10_text_ready) {
        const char *root = getenv("BDSP_FIRMWARE_DATA");
        if (swkbd_text_open(root ? root : "")) f10_text_ready = 1;
    }
    if (!V.white.view) {
        uint8_t white[4] = {255, 255, 255, 255};
        if (img_make(&V.white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, kIdentity))
            img_upload(&V.white, white, 4);
    }
}

static void f10_render(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    if (!w || !h) return;
    uint64_t now_ns = SDL_GetTicksNS();
    VictoryCryConfig vc;
    victory_cry_get(&vc);
    ExpMultConfig em;
    exp_mult_get(&em);

    pthread_mutex_lock(&M.lock);
    f10_load_cfg_locked();
    f10_sample_perf_locked();
    int open = M.open;
    int tab = M.tab;
    int sel = M.selected[tab];
    int hud = M.hud;
    int base_fps = M.base_fps;
    int turbo_fps = M.turbo_fps;
    int turbo_on = M.turbo_hold || M.turbo_toggle;
    int fps_cap = (int)g_bdsp_fps;
    int fs = M.fullscreen;
    int sz_idx = M.size_idx;
    int hh = M.handheld;
    int no_msaa = M.no_msaa;
    int muted = M.muted;
    int vol = M.volume_pct;
    int pause_opt = M.pause_in_menu;
    int unfocus_opt = M.pause_unfocus;
    float cur_fps = M.cur_fps, cur_ms = M.cur_ms, cur_rss = M.cur_rss_mb;
    char bk[48], toast[96];
    snprintf(bk, sizeof bk, "%s", M.backup_status);
    int toast_style = M.toast_style;
    float toast_alpha = 0.0f;
    toast[0] = 0;
    if (M.toast_msg[0] && now_ns < M.toast_until_ns) {
        snprintf(toast, sizeof toast, "%s", M.toast_msg);
        uint64_t rem = M.toast_until_ns - now_ns;
        toast_alpha = rem < 450000000ull ? (float)rem / 450000000.0f : 1.0f;
    }
    pthread_mutex_unlock(&M.lock);

    if (!open && hud == 0 && !turbo_on && toast_alpha <= 0.0f) return;
    if (!pipelines()) return;
    f10_ensure_resources();
    if (!V.white.view) return;

    float sx = (float)w / 1280.0f, sy = (float)h / 720.0f;
    float s = sx < sy ? sx : sy;
    if (s < 0.65f) s = 0.65f;
    if (s > 1.75f) s = 1.75f;

    swkbd_text_frame_begin();
    f10d_reset();

    // ---- Performance HUD & Turbo / Victory Cry Badges (top-left)
    if ((hud > 0 || turbo_on) && !open) {
        float px = 12.0f * s, py = 12.0f * s, ph = 30.0f * s;
        if (hud > 0) {
            char buf[160];
            if (hud == 1)
                snprintf(buf, sizeof buf, "%.1f FPS  |  %.1f ms  |  %.1f GB", cur_fps, cur_ms, cur_rss / 1024.0f);
            else
                snprintf(buf, sizeof buf, "%.1f FPS (%d)  |  %.1f ms  |  %.1f GB  |  %s%s%s  |  [F10]",
                         cur_fps, fps_cap, cur_ms, cur_rss / 1024.0f, hh ? "720p HH" : "1080p Dock",
                         vc.enabled ? "  |  VC:ON" : "", em.enabled ? "  |  EXP" : "");
            float fpx = 16.0f * s;
            float tw = swkbd_text_measure(buf, fpx, 0);
            float pw = tw + 24.0f * s;
            f10d_rect(px, py, pw, ph, 0.04f, 0.07f, 0.12f, 0.76f);
            f10d_rect(px, py, 3.0f * s, ph, 0.22f, 0.74f, 0.97f, 0.95f);
            f10d_text(buf, px + 12.0f * s, py, pw - 20.0f * s, ph, fpx, 1, 0.92f, 0.96f, 1.0f, 0.98f);
            px += pw + 8.0f * s;
        }
        if (turbo_on) {
            const char *tb = ">> TURBO";
            float fpx = 15.0f * s;
            float tw = swkbd_text_measure(tb, fpx, 0) + 22.0f * s;
            f10d_rect(px, py, tw, ph, 0.28f, 0.16f, 0.02f, 0.88f);
            f10d_rect(px, py, 3.0f * s, ph, 0.98f, 0.75f, 0.14f, 1.0f);
            f10d_text(tb, px + 10.0f * s, py, tw - 16.0f * s, ph, fpx, 1, 1.0f, 0.86f, 0.35f, 1.0f);
        }
    }

    // ---- Floating Toast Notification (bottom-right)
    if (toast_alpha > 0.0f && toast[0]) {
        float fpx = 15.5f * s;
        float tw = swkbd_text_measure(toast, fpx, 0) + 30.0f * s;
        float th = 36.0f * s;
        float tx = (float)w - tw - 16.0f * s;
        float ty = (float)h - th - 16.0f * s;
        if (toast_style == 1) {
            f10d_rect(tx, ty, tw, th, 0.16f, 0.11f, 0.03f, 0.92f * toast_alpha);
            f10d_rect(tx, ty, 4.0f * s, th, 1.0f, 0.80f, 0.20f, toast_alpha);
            f10d_text(toast, tx + 15.0f * s, ty, tw - 22.0f * s, th, fpx, 1, 1.0f, 0.92f, 0.55f, toast_alpha);
        } else if (toast_style == 2) {
            f10d_rect(tx, ty, tw, th, 0.04f, 0.15f, 0.10f, 0.92f * toast_alpha);
            f10d_rect(tx, ty, 4.0f * s, th, 0.22f, 0.92f, 0.58f, toast_alpha);
            f10d_text(toast, tx + 15.0f * s, ty, tw - 22.0f * s, th, fpx, 1, 0.72f, 1.0f, 0.84f, toast_alpha);
        } else {
            f10d_rect(tx, ty, tw, th, 0.05f, 0.09f, 0.15f, 0.86f * toast_alpha);
            f10d_rect(tx, ty, 3.0f * s, th, 0.22f, 0.80f, 1.0f, toast_alpha);
            f10d_text(toast, tx + 14.0f * s, ty, tw - 22.0f * s, th, fpx, 1, 0.94f, 0.98f, 1.0f, toast_alpha);
        }
    }

    // ---- 3-Tab F10 Overlay Panel
    if (open) {
        f10d_rect(0, 0, (float)w, (float)h, 0.02f, 0.04f, 0.08f, 0.62f);

        int nrows = f10_tab_rows(tab);
        float pw = 620.0f * s;
        if (pw > (float)w * 0.92f) pw = (float)w * 0.92f;
        float hdr_h = 62.0f * s;
        float tab_h = 34.0f * s;
        float row_h = (tab == F10_TAB_SETTINGS) ? 30.5f * s : 35.0f * s;
        float ftr_h = 44.0f * s;
        float pad_y = 8.0f * s;
        float ph = hdr_h + tab_h + pad_y + nrows * row_h + pad_y + ftr_h;
        if (ph > (float)h * 0.94f) {
            float k = ((float)h * 0.94f) / ph;
            row_h *= k; hdr_h *= k; tab_h *= k; ftr_h *= k; pad_y *= k; ph = (float)h * 0.94f;
        }
        float px = ((float)w - pw) * 0.5f;
        float py = ((float)h - ph) * 0.5f;
        float tab_y0 = py + hdr_h;
        float row_y0 = tab_y0 + tab_h + pad_y;

        pthread_mutex_lock(&M.lock);
        M.panel_x = px; M.panel_y = py; M.panel_w = pw; M.panel_h = ph;
        M.tab_y0 = tab_y0; M.tab_y1 = tab_y0 + tab_h;
        M.row_y0 = row_y0; M.row_step = row_h; M.cur_row_count = nrows;
        pthread_mutex_unlock(&M.lock);

        int is_vc = (tab == F10_TAB_VICTORY_CRY);
        int is_exp = (tab == F10_TAB_EXP);
        float ar = is_vc ? 0.98f : is_exp ? 0.22f : 0.22f;
        float ag = is_vc ? 0.78f : is_exp ? 0.92f : 0.74f;
        float ab = is_vc ? 0.20f : is_exp ? 0.58f : 0.97f;

        // Panel background + Header
        f10d_rect(px, py, pw, ph, 0.06f, 0.09f, 0.14f, 0.94f);
        f10d_rect(px, py, pw, hdr_h, 0.08f, 0.12f, 0.19f, 0.97f);
        f10d_text("POKEMON BRILLIANT DIAMOND  -  MENU [F10]", px + 20.0f * s, py + 6.0f * s, pw - 40.0f * s, 26.0f * s, 18.5f * s, 1, 0.95f, 0.98f, 1.0f, 1.0f);
        char stats[160];
        snprintf(stats, sizeof stats, "%.1f FPS  |  %.1f ms  |  RAM %.2f GB  |  VC: %s  |  EXP: %s",
                 cur_fps, cur_ms, cur_rss / 1024.0f,
                 vc.enabled ? "ON" : "OFF", em.enabled ? "ON" : "OFF");
        f10d_text(stats, px + 20.0f * s, py + 33.0f * s, pw - 40.0f * s, 22.0f * s, 13.0f * s, 1, ar, ag, ab, 0.95f);

        // 3-Tab Bar ([ SETTINGS ] | [ VICTORY CRY ] | [ EXP & SHARE ])
        float tw3 = pw / 3.0f;
        f10d_rect(px, tab_y0, tw3, tab_h, tab == 0 ? 0.12f : 0.05f, tab == 0 ? 0.26f : 0.08f, tab == 0 ? 0.38f : 0.12f, 0.95f);
        f10d_rect(px + tw3, tab_y0, tw3, tab_h, tab == 1 ? 0.28f : 0.05f, tab == 1 ? 0.20f : 0.08f, tab == 1 ? 0.06f : 0.12f, 0.95f);
        f10d_rect(px + tw3 * 2.0f, tab_y0, tw3, tab_h, tab == 2 ? 0.08f : 0.05f, tab == 2 ? 0.28f : 0.08f, tab == 2 ? 0.18f : 0.12f, 0.95f);
        f10d_rect(px + tw3 * (float)tab, tab_y0 + tab_h - 3.0f, tw3, 3.0f, ar, ag, ab, 1.0f);
        f10d_rect(px, tab_y0 + tab_h - 1.0f, pw, 1.0f, ar, ag, ab, 0.35f);
        f10d_text("VIDEO & QOL", px, tab_y0, tw3, tab_h, 14.0f * s, 0,
                  tab == 0 ? 0.96f : 0.60f, tab == 0 ? 0.99f : 0.68f, tab == 0 ? 1.0f : 0.78f, 1.0f);
        f10d_text(vc.enabled ? "* VICTORY CRY (ON)" : "VICTORY CRY", px + tw3, tab_y0, tw3, tab_h, 14.0f * s, 0,
                  tab == 1 ? 1.0f : 0.74f, tab == 1 ? 0.90f : 0.72f, tab == 1 ? 0.45f : 0.60f, 1.0f);
        f10d_text(em.enabled ? "* EXP & SHARE (ON)" : "EXP & SHARE", px + tw3 * 2.0f, tab_y0, tw3, tab_h, 14.0f * s, 0,
                  tab == 2 ? 0.68f : 0.60f, tab == 2 ? 1.0f : 0.74f, tab == 2 ? 0.80f : 0.68f, 1.0f);

        const char *labels[16];
        char vals[16][56];
        int is_danger_row = -1;
        int is_dim_row = -1;
        int is_master_on_row = -1;

        if (tab == F10_TAB_SETTINGS) {
            static const char *const kSetLabels[SET_ROW_COUNT] = {
                "Frame Rate Cap", "Turbo Speed (Tab / F8)", "Performance HUD", "Window Mode", "Window Size",
                "Render Profile (Restart)", "MSAA 4x (Restart)", "Audio Output (F9)", "Master Volume",
                "Pause While Menu Open", "Pause on Focus Loss", "Take Screenshot (F12)", "Backup Save Now",
                "Resume Game", "Quit Game",
            };
            for (int i = 0; i < SET_ROW_COUNT; i++) labels[i] = kSetLabels[i];
            snprintf(vals[SET_ROW_FPS], 56, base_fps == 240 ? "< 240 FPS (Fast) >" : "< %d FPS >", base_fps);
            snprintf(vals[SET_ROW_TURBO_SPEED], 56, "< %d FPS >", turbo_fps);
            snprintf(vals[SET_ROW_HUD], 56, "< %s >", hud == 0 ? "Off" : hud == 1 ? "Compact" : "Detailed");
            snprintf(vals[SET_ROW_WINMODE], 56, "< %s >", fs ? "Fullscreen" : "Windowed");
            snprintf(vals[SET_ROW_WINSIZE], 56, "< %dx%d >", kF10WinSizes[sz_idx][0], kF10WinSizes[sz_idx][1]);
            snprintf(vals[SET_ROW_PROFILE], 56, "< %s >", hh ? "720p Handheld" : "1080p Docked");
            snprintf(vals[SET_ROW_MSAA], 56, "< %s >", no_msaa ? "Off (Fast iGPU)" : "4x (Original)");
            snprintf(vals[SET_ROW_AUDIO], 56, "< %s >", muted ? "Muted" : "On");
            snprintf(vals[SET_ROW_VOLUME], 56, "< %d%% >", vol);
            snprintf(vals[SET_ROW_PAUSE], 56, "< %s >", pause_opt ? "On" : "Off");
            snprintf(vals[SET_ROW_UNFOCUS], 56, "< %s >", unfocus_opt ? "On" : "Off");
            snprintf(vals[SET_ROW_SHOT], 56, "[ CAPTURE PNG ]");
            snprintf(vals[SET_ROW_BACKUP], 56, "%s", bk);
            snprintf(vals[SET_ROW_RESUME], 56, "[ F10 / ESC ]");
            snprintf(vals[SET_ROW_QUIT], 56, "[ EXIT ]");
            is_danger_row = SET_ROW_QUIT;
        } else if (tab == F10_TAB_VICTORY_CRY) {
            static const char *const kVcLabels[VC_ROW_COUNT] = {
                "Victory Cry (Master)",
                "Restore Full HP",
                "Restore Full Move PP",
                "Cure Status (BRN/PAR/PSN/SLP/FRZ)",
                "Revive Fainted Pokemon",
                "Trigger After Battle",
                "Persona Toast Notification",
                "Preset: Persona Full + Revive",
                "Preset: Nuzlocke Safe (Alive Only)",
                "Preset: PP Grind Only",
                "Session Activity",
                "Resume Game",
            };
            for (int i = 0; i < VC_ROW_COUNT; i++) labels[i] = kVcLabels[i];
            snprintf(vals[VC_ROW_ENABLED], 56, "< %s >", vc.enabled ? "ON" : "OFF");
            snprintf(vals[VC_ROW_HP], 56, "< %s >", vc.restore_hp ? "On" : "Off");
            snprintf(vals[VC_ROW_PP], 56, "< %s >", vc.restore_pp ? "On" : "Off");
            snprintf(vals[VC_ROW_STATUS], 56, "< %s >", vc.cure_status ? "On" : "Off");
            snprintf(vals[VC_ROW_REVIVE], 56, "< %s >", vc.revive_fainted ? "On (Full Revive)" : "Off (Nuzlocke Safe)");
            snprintf(vals[VC_ROW_TRIGGER], 56, "< %s >",
                     vc.trigger_mode == VC_TRIGGER_WIN_ONLY ? "Win Only" :
                     vc.trigger_mode == VC_TRIGGER_WIN_CAPTURE ? "Win + Capture" : "Any Non-Loss");
            snprintf(vals[VC_ROW_TOAST], 56, "< %s >", vc.show_toast ? "On" : "Off");
            snprintf(vals[VC_ROW_PRESET_FULL], 56, "[ APPLY ]");
            snprintf(vals[VC_ROW_PRESET_NUZLOCKE], 56, "[ APPLY ]");
            snprintf(vals[VC_ROW_PRESET_PP_GRIND], 56, "[ APPLY ]");
            if (!victory_cry_available())
                snprintf(vals[VC_ROW_STATS], 56, "Hook unavailable (non-v1.0.0)");
            else if (vc.trigger_count > 0)
                snprintf(vals[VC_ROW_STATS], 56, "Triggered %dx (last %d/%d)", vc.trigger_count, vc.last_healed, vc.last_party_n);
            else
                snprintf(vals[VC_ROW_STATS], 56, "Ready (0 battles healed)");
            snprintf(vals[VC_ROW_RESUME], 56, "[ F10 / ESC ]");
            is_dim_row = VC_ROW_STATS;
            if (vc.enabled) is_master_on_row = VC_ROW_ENABLED;
        } else {
            static const char *const kExpLabels[EXP_ROW_COUNT] = {
                "EXP Multiplier (Master)",
                "Exp. Share (Bench) Mult",
                "Active Battler EXP Mult",
                "EXP Gain Toast Alert",
                "Preset: Classic Gen 4 (No Exp Share)",
                "Preset: Anti-Overlevel (25% Share)",
                "Preset: Full Share (100% Bench)",
                "Preset: Fast Grind (2x All)",
                "Preset: Turbo Leveling (5x All)",
                "Session Activity",
                "Resume Game",
            };
            for (int i = 0; i < EXP_ROW_COUNT; i++) labels[i] = kExpLabels[i];
            snprintf(vals[EXP_ROW_ENABLED], 56, "< %s >", em.enabled ? "ON" : "OFF");
            if (em.share_pct == 0)
                snprintf(vals[EXP_ROW_SHARE_MULT], 56, "< 0x (OFF - Classic) >");
            else if (em.share_pct == 100)
                snprintf(vals[EXP_ROW_SHARE_MULT], 56, "< 1.0x (50%% Vanilla) >");
            else if (em.share_pct == 200)
                snprintf(vals[EXP_ROW_SHARE_MULT], 56, "< 2.0x (100%% Full) >");
            else
                snprintf(vals[EXP_ROW_SHARE_MULT], 56, "< %.2gx (%.3g%% Bench) >",
                         (double)em.share_pct / 100.0, (double)em.share_pct * 0.5);
            if (em.active_pct == 100)
                snprintf(vals[EXP_ROW_ACTIVE_MULT], 56, "< 1.0x (Vanilla) >");
            else
                snprintf(vals[EXP_ROW_ACTIVE_MULT], 56, "< %.2gx >", (double)em.active_pct / 100.0);
            snprintf(vals[EXP_ROW_TOAST], 56, "< %s >", em.show_toast ? "On" : "Off");
            snprintf(vals[EXP_ROW_PRESET_CLASSIC], 56, "[ APPLY ]");
            snprintf(vals[EXP_ROW_PRESET_HALF], 56, "[ APPLY ]");
            snprintf(vals[EXP_ROW_PRESET_FULL_SHARE], 56, "[ APPLY ]");
            snprintf(vals[EXP_ROW_PRESET_2X], 56, "[ APPLY ]");
            snprintf(vals[EXP_ROW_PRESET_5X], 56, "[ APPLY ]");
            if (!exp_mult_available())
                snprintf(vals[EXP_ROW_STATS], 56, "Hook unavailable (non-v1.0.0)");
            else if (em.calc_count > 0)
                snprintf(vals[EXP_ROW_STATS], 56, "Scaled %dx (act +%u, shr +%u)",
                         em.calc_count, em.last_scaled_active, em.last_scaled_share);
            else
                snprintf(vals[EXP_ROW_STATS], 56, "Ready (0 EXP calcs)");
            snprintf(vals[EXP_ROW_RESUME], 56, "[ F10 / ESC ]");
            is_dim_row = EXP_ROW_STATS;
            if (em.enabled) is_master_on_row = EXP_ROW_ENABLED;
        }

        for (int i = 0; i < nrows; i++) {
            float ry = row_y0 + i * row_h;
            if (i == sel) {
                if (is_vc) f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.34f, 0.24f, 0.08f, 0.85f);
                else if (is_exp) f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.09f, 0.34f, 0.22f, 0.85f);
                else f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.14f, 0.34f, 0.50f, 0.82f);
                f10d_rect(px + 10.0f * s, ry + 1.5f * s, 4.0f * s, row_h - 3.0f * s, ar, ag, ab, 1.0f);
            } else if (i % 2 == 1) {
                f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.08f, 0.12f, 0.18f, 0.45f);
            }
            float lr = (i == is_danger_row) ? 1.0f : (i == is_dim_row) ? 0.65f : 0.90f;
            float lg = (i == is_danger_row) ? 0.45f : (i == is_dim_row) ? 0.72f : (i == sel ? 0.98f : 0.92f);
            float lb = (i == is_danger_row) ? 0.45f : (i == is_dim_row) ? 0.80f : 1.0f;
            float vr = (i == is_danger_row) ? 1.0f : (i == sel ? (is_vc ? 1.0f : is_exp ? 0.68f : 0.45f) : (is_vc ? 0.92f : is_exp ? 0.68f : 0.72f));
            float vg = (i == is_danger_row) ? 0.55f : (i == sel ? (is_vc ? 0.90f : is_exp ? 1.0f : 0.92f) : (is_vc ? 0.82f : is_exp ? 0.92f : 0.82f));
            float vb = (i == is_danger_row) ? 0.55f : (i == sel ? (is_vc ? 0.45f : is_exp ? 0.80f : 1.0f) : (is_vc ? 0.52f : is_exp ? 0.78f : 0.92f));
            if (i == is_master_on_row) { vr = 0.45f; vg = 1.0f; vb = 0.60f; }
            f10d_text(labels[i], px + 22.0f * s, ry, pw * 0.56f, row_h, 14.5f * s, 1, lr, lg, lb, 1.0f);
            f10d_text(vals[i], px + pw * 0.56f, ry, pw * 0.44f - 22.0f * s, row_h, 14.5f * s, 2, vr, vg, vb, 1.0f);
        }

        // Footer
        float fy = py + ph - ftr_h;
        f10d_rect(px, fy, pw, 1.0f, ar, ag, ab, 0.30f);
        f10d_text("Q/E or L/R: Tab   D-Pad/Stick/Arrows: Move   A/Enter: Select   B/Esc: Close",
                  px + 14.0f * s, fy + 4.0f * s, pw - 28.0f * s, 18.0f * s, 11.8f * s, 0, 0.68f, 0.78f, 0.88f, 0.92f);
        f10d_text("Menu: F10 or Start+Select (+/-)   Tab/F8: Turbo   F9: Mute   F12: Shot",
                  px + 14.0f * s, fy + 21.0f * s, pw - 28.0f * s, 18.0f * s, 11.5f * s, 0, 0.52f, 0.64f, 0.76f, 0.88f);

        // Glow border drawn last so all 4 edges stay crisp over header & tabs
        f10d_frame(px, py, pw, ph, 10.0f * s, ar, ag, ab, 0.85f);
    }

    if (!g_f10d.nv || !g_f10d.nd) return;
    VkSpan vb = vk_transient((uint64_t)g_f10d.nv * sizeof(SwkbdVtx), 16);
    memcpy(vb.ptr, g_f10d.v, (size_t)g_f10d.nv * sizeof(SwkbdVtx));
    vkCmdBindVertexBuffers(cb, 0, 1, &vb.buf, (VkDeviceSize[]){vb.off});
    Push pc = {{(float)w, (float)h}, {0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    const VkShaderStageFlags all = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    vkCmdPushConstants(cb, V.pl, all, 0, sizeof pc, &pc);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe);
    for (int i = 0; i < g_f10d.nd; i++) {
        if (g_f10d.d[i].kind == 2) {
            Push fp = pc;
            memcpy(fp.a, g_f10d.d[i].a, sizeof fp.a);
            memcpy(fp.b, g_f10d.d[i].b, sizeof fp.b);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe_frame);
            bind_tex(cb, &V.white);
            vkCmdPushConstants(cb, V.pl, all, 0, sizeof fp, &fp);
            vkCmdDraw(cb, (uint32_t)g_f10d.d[i].count, 1, (uint32_t)g_f10d.d[i].first, 0);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe);
            vkCmdPushConstants(cb, V.pl, all, 0, sizeof pc, &pc);
            continue;
        }
        const Tex *t = g_f10d.d[i].kind == 0 ? &V.white : atlas_tex();
        if (!t || !t->view) continue;
        bind_tex(cb, t);
        vkCmdDraw(cb, (uint32_t)g_f10d.d[i].count, 1, (uint32_t)g_f10d.d[i].first, 0);
    }
}
