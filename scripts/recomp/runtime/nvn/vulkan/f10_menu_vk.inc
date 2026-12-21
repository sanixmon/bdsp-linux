// In-game F10 overlay settings menu, Performance HUD, Turbo Fast-Forward, Toast notifications & F12 Screenshots
// Included by swkbd_overlay_vk.c (reuses the Vulkan 2D pipeline, SDF focus frame, and stb_truetype Nintendo font atlas).
#include <sys/stat.h>
#include <time.h>

#include "audio_output.h"

extern volatile int g_bdsp_paused;
extern volatile int g_bdsp_fps;
extern void bdsp_set_fps(int fps);
extern void vk_pipeline_cache_save(void);

enum {
    F10_ROW_FPS = 0,
    F10_ROW_TURBO_SPEED,
    F10_ROW_HUD,
    F10_ROW_WINMODE,
    F10_ROW_WINSIZE,
    F10_ROW_PROFILE,
    F10_ROW_MSAA,
    F10_ROW_AUDIO,
    F10_ROW_VOLUME,
    F10_ROW_PAUSE,
    F10_ROW_UNFOCUS,
    F10_ROW_SHOT,
    F10_ROW_BACKUP,
    F10_ROW_RESUME,
    F10_ROW_QUIT,
    F10_ROW_COUNT
};

static const int kF10FpsVals[4] = {30, 60, 120, 240};
static const int kF10WinSizes[4][2] = {{960, 540}, {1280, 720}, {1920, 1080}, {2560, 1440}};

static struct {
    pthread_mutex_t lock;
    int inited;
    int open;
    int selected;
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
    float row_y0, row_step;
    // status & toast notification
    char backup_status[48];
    char toast_msg[96];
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

static void f10_toast_locked(const char *msg) {
    snprintf(M.toast_msg, sizeof M.toast_msg, "%s", msg);
    M.toast_until_ns = SDL_GetTicksNS() + 2400000000ull;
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
    }
    fclose(f);
    if (cfg_fps && !getenv("BDSP_FPS")) { M.base_fps = cfg_fps; f10_apply_fps_locked(); }
    audio_output_set_gain((float)M.volume_pct / 100.0f);
    if (M.muted) audio_output_set_active(0);
}

static void f10_backup_save_locked(void) {
    const char *src = "work/recomp/save/save_1/SaveData.bin";
    FILE *in = fopen(src, "rb");
    if (!in) {
        snprintf(M.backup_status, sizeof M.backup_status, "NO SAVE YET");
        f10_toast_locked("No SaveData.bin found yet");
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
        f10_toast_locked("Save backup failed");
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
        f10_toast_locked("Save backed up!");
    } else {
        snprintf(M.backup_status, sizeof M.backup_status, "BACKUP FAILED");
        f10_toast_locked("Save backup failed");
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

static void f10_step_row_locked(int row, int dir) {
    switch (row) {
    case F10_ROW_FPS: {
        int cur = M.base_fps, idx = 1;
        for (int i = 0; i < 4; i++) if (kF10FpsVals[i] == cur) idx = i;
        idx = (idx + dir + 4) % 4;
        M.base_fps = kF10FpsVals[idx];
        f10_apply_fps_locked();
        f10_save_cfg_locked();
        break;
    }
    case F10_ROW_TURBO_SPEED:
        M.turbo_fps = (M.turbo_fps == 240) ? 120 : 240;
        f10_apply_fps_locked();
        f10_save_cfg_locked();
        break;
    case F10_ROW_HUD:
        M.hud = (M.hud + dir + 3) % 3;
        f10_save_cfg_locked();
        break;
    case F10_ROW_WINMODE:
        M.fullscreen = !M.fullscreen;
        M.req_fullscreen = M.fullscreen;
        f10_save_cfg_locked();
        break;
    case F10_ROW_WINSIZE:
        M.size_idx = (M.size_idx + dir + 4) % 4;
        M.req_size_idx = M.size_idx;
        f10_save_cfg_locked();
        break;
    case F10_ROW_PROFILE:
        M.handheld = !M.handheld;
        f10_save_cfg_locked();
        break;
    case F10_ROW_MSAA:
        M.no_msaa = !M.no_msaa;
        f10_save_cfg_locked();
        break;
    case F10_ROW_AUDIO:
        M.muted = !M.muted;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case F10_ROW_VOLUME:
        M.volume_pct += dir * 10;
        if (M.volume_pct < 0) M.volume_pct = 0;
        if (M.volume_pct > 100) M.volume_pct = 100;
        audio_output_set_gain((float)M.volume_pct / 100.0f);
        if (M.volume_pct > 0 && M.muted) { M.muted = 0; f10_sync_pause_audio_locked(); }
        f10_save_cfg_locked();
        break;
    case F10_ROW_PAUSE:
        M.pause_in_menu = !M.pause_in_menu;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case F10_ROW_UNFOCUS:
        M.pause_unfocus = !M.pause_unfocus;
        f10_sync_pause_audio_locked();
        f10_save_cfg_locked();
        break;
    case F10_ROW_SHOT:
        f10_set_open_locked(0);
        M.req_shot = 1;
        break;
    case F10_ROW_BACKUP:
        f10_backup_save_locked();
        break;
    case F10_ROW_RESUME:
        f10_set_open_locked(0);
        break;
    case F10_ROW_QUIT:
        M.req_quit = 1;
        break;
    default: break;
    }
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
    f10_toast_locked(msg);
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

    // Window focus events for optional Pause on Unfocus
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST || e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        M.unfocused = (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) ? 1 : 0;
        if (M.unfocused) { M.turbo_hold = 0; f10_apply_fps_locked(); }
        f10_sync_pause_audio_locked();
        pthread_mutex_unlock(&M.lock);
        return false;
    }

    // Global QoL hotkeys when menu is closed or open
    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
        SDL_Keycode k = e->key.key;
        if (k == SDLK_F10) {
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
                f10_toast_locked(msg);
                pthread_mutex_unlock(&M.lock);
                return true;
            }
            if (k == SDLK_F9) {
                M.muted = !M.muted;
                f10_sync_pause_audio_locked();
                f10_save_cfg_locked();
                f10_toast_locked(M.muted ? "Audio: Muted" : "Audio: On");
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
                f10_toast_locked(msg);
                pthread_mutex_unlock(&M.lock);
                return true;
            }
        }
    } else if (e->type == SDL_EVENT_KEY_UP && e->key.key == SDLK_TAB) {
        if (M.turbo_hold) {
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

    bool consumed = false;
    if (e->type == SDL_EVENT_KEY_DOWN) {
        SDL_Keycode k = e->key.key;
        if (k == SDLK_ESCAPE) {
            f10_set_open_locked(0);
            consumed = true;
        } else if (k == SDLK_UP || k == SDLK_W) {
            M.selected = (M.selected + F10_ROW_COUNT - 1) % F10_ROW_COUNT;
            consumed = true;
        } else if (k == SDLK_DOWN || k == SDLK_S) {
            M.selected = (M.selected + 1) % F10_ROW_COUNT;
            consumed = true;
        } else if (k == SDLK_LEFT || k == SDLK_A) {
            if (M.selected < F10_ROW_SHOT) f10_step_row_locked(M.selected, -1);
            consumed = true;
        } else if (k == SDLK_RIGHT || k == SDLK_D) {
            if (M.selected < F10_ROW_SHOT) f10_step_row_locked(M.selected, +1);
            consumed = true;
        } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE || k == SDLK_K) {
            f10_step_row_locked(M.selected, +1);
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
            if (r >= 0 && r < F10_ROW_COUNT) M.selected = r;
        }
        consumed = true;
    } else if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && e->button.button == SDL_BUTTON_LEFT) {
        float mx = e->button.x * M.win_scale_x, my = e->button.y * M.win_scale_y;
        if (mx < M.panel_x || mx > M.panel_x + M.panel_w || my < M.panel_y || my > M.panel_y + M.panel_h) {
            f10_set_open_locked(0);
        } else if (M.row_step > 0) {
            int r = (int)((my - M.row_y0) / M.row_step);
            if (r >= 0 && r < F10_ROW_COUNT) {
                M.selected = r;
                int dir = (mx < M.panel_x + M.panel_w * 0.72f && r < F10_ROW_SHOT) ? -1 : +1;
                if (r >= F10_ROW_SHOT) dir = +1;
                f10_step_row_locked(r, dir);
            }
        }
        consumed = true;
    } else if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        int b = e->gbutton.button;
        if (b == SDL_GAMEPAD_BUTTON_DPAD_UP) M.selected = (M.selected + F10_ROW_COUNT - 1) % F10_ROW_COUNT;
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_DOWN) M.selected = (M.selected + 1) % F10_ROW_COUNT;
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_LEFT && M.selected < F10_ROW_SHOT) f10_step_row_locked(M.selected, -1);
        else if (b == SDL_GAMEPAD_BUTTON_DPAD_RIGHT && M.selected < F10_ROW_SHOT) f10_step_row_locked(M.selected, +1);
        else if (b == SDL_GAMEPAD_BUTTON_SOUTH) f10_step_row_locked(M.selected, +1);
        else if (b == SDL_GAMEPAD_BUTTON_EAST) f10_set_open_locked(0);
        consumed = true;
    }
    pthread_mutex_unlock(&M.lock);
    return consumed;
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
    pthread_mutex_lock(&M.lock);
    f10_load_cfg_locked();
    f10_sample_perf_locked();
    int open = M.open;
    int hud = M.hud;
    int sel = M.selected;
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
    float toast_alpha = 0.0f;
    toast[0] = 0;
    if (M.toast_msg[0] && now_ns < M.toast_until_ns) {
        snprintf(toast, sizeof toast, "%s", M.toast_msg);
        uint64_t rem = M.toast_until_ns - now_ns;
        toast_alpha = rem < 400000000ull ? (float)rem / 400000000.0f : 1.0f;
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

    // ---- Performance HUD & Turbo Badge (top-left pill)
    if ((hud > 0 || turbo_on) && !open) {
        float px = 12.0f * s, py = 12.0f * s, ph = 30.0f * s;
        if (hud > 0) {
            char buf[160];
            if (hud == 1)
                snprintf(buf, sizeof buf, "%.1f FPS  |  %.1f ms  |  %.1f GB", cur_fps, cur_ms, cur_rss / 1024.0f);
            else
                snprintf(buf, sizeof buf, "%.1f FPS (%d)  |  %.1f ms  |  %.1f GB  |  %s  |  [F10]",
                         cur_fps, fps_cap, cur_ms, cur_rss / 1024.0f, hh ? "720p HH" : "1080p Dock");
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
        float fpx = 15.0f * s;
        float tw = swkbd_text_measure(toast, fpx, 0) + 28.0f * s;
        float th = 34.0f * s;
        float tx = (float)w - tw - 16.0f * s;
        float ty = (float)h - th - 16.0f * s;
        f10d_rect(tx, ty, tw, th, 0.05f, 0.09f, 0.15f, 0.86f * toast_alpha);
        f10d_rect(tx, ty, 3.0f * s, th, 0.22f, 0.80f, 1.0f, toast_alpha);
        f10d_text(toast, tx + 14.0f * s, ty, tw - 22.0f * s, th, fpx, 1, 0.94f, 0.98f, 1.0f, toast_alpha);
    }

    // ---- F10 Settings Overlay Panel
    if (open) {
        f10d_rect(0, 0, (float)w, (float)h, 0.02f, 0.04f, 0.08f, 0.62f);

        float pw = 580.0f * s;
        if (pw > (float)w * 0.92f) pw = (float)w * 0.92f;
        float row_h = 32.0f * s;
        float hdr_h = 68.0f * s;
        float ftr_h = 46.0f * s;
        float pad_y = 8.0f * s;
        float ph = hdr_h + pad_y + F10_ROW_COUNT * row_h + pad_y + ftr_h;
        if (ph > (float)h * 0.94f) {
            float k = ((float)h * 0.94f) / ph;
            row_h *= k; hdr_h *= k; ftr_h *= k; pad_y *= k; ph = (float)h * 0.94f;
        }
        float px = ((float)w - pw) * 0.5f;
        float py = ((float)h - ph) * 0.5f;
        float row_y0 = py + hdr_h + pad_y;

        pthread_mutex_lock(&M.lock);
        M.panel_x = px; M.panel_y = py; M.panel_w = pw; M.panel_h = ph;
        M.row_y0 = row_y0; M.row_step = row_h;
        pthread_mutex_unlock(&M.lock);

        f10d_rect(px, py, pw, ph, 0.06f, 0.09f, 0.14f, 0.94f);

        // Header
        f10d_rect(px, py, pw, hdr_h, 0.08f, 0.13f, 0.20f, 0.96f);
        f10d_rect(px, py + hdr_h - 2.0f, pw, 2.0f, 0.22f, 0.74f, 0.97f, 0.65f);
        f10d_text("POKEMON BRILLIANT DIAMOND  -  MENU [F10]", px + 22.0f * s, py + 7.0f * s, pw - 44.0f * s, 28.0f * s, 19.0f * s, 1, 0.95f, 0.98f, 1.0f, 1.0f);
        char stats[160];
        snprintf(stats, sizeof stats, "%.1f FPS  |  %.1f ms  |  RAM %.2f GB  |  %s%s",
                 cur_fps, cur_ms, cur_rss / 1024.0f, hh ? "720p HH" : "1080p Dock", no_msaa ? "  |  No MSAA" : "  |  4x MSAA");
        f10d_text(stats, px + 22.0f * s, py + 36.0f * s, pw - 44.0f * s, 24.0f * s, 13.5f * s, 1, 0.55f, 0.82f, 0.98f, 0.95f);

        static const char *const kLabels[F10_ROW_COUNT] = {
            "Frame Rate Cap",
            "Turbo Speed (Tab / F8)",
            "Performance HUD",
            "Window Mode",
            "Window Size",
            "Render Profile (Restart)",
            "MSAA 4x (Restart)",
            "Audio Output (F9)",
            "Master Volume",
            "Pause While Menu Open",
            "Pause on Focus Loss",
            "Take Screenshot (F12)",
            "Backup Save Now",
            "Resume Game",
            "Quit Game",
        };
        char vals[F10_ROW_COUNT][48];
        snprintf(vals[F10_ROW_FPS], 48, base_fps == 240 ? "< 240 FPS (Fast) >" : "< %d FPS >", base_fps);
        snprintf(vals[F10_ROW_TURBO_SPEED], 48, "< %d FPS >", turbo_fps);
        snprintf(vals[F10_ROW_HUD], 48, "< %s >", hud == 0 ? "Off" : hud == 1 ? "Compact" : "Detailed");
        snprintf(vals[F10_ROW_WINMODE], 48, "< %s >", fs ? "Fullscreen" : "Windowed");
        snprintf(vals[F10_ROW_WINSIZE], 48, "< %dx%d >", kF10WinSizes[sz_idx][0], kF10WinSizes[sz_idx][1]);
        snprintf(vals[F10_ROW_PROFILE], 48, "< %s >", hh ? "720p Handheld" : "1080p Docked");
        snprintf(vals[F10_ROW_MSAA], 48, "< %s >", no_msaa ? "Off (Fast iGPU)" : "4x (Original)");
        snprintf(vals[F10_ROW_AUDIO], 48, "< %s >", muted ? "Muted" : "On");
        snprintf(vals[F10_ROW_VOLUME], 48, "< %d%% >", vol);
        snprintf(vals[F10_ROW_PAUSE], 48, "< %s >", pause_opt ? "On" : "Off");
        snprintf(vals[F10_ROW_UNFOCUS], 48, "< %s >", unfocus_opt ? "On" : "Off");
        snprintf(vals[F10_ROW_SHOT], 48, "[ CAPTURE PNG ]");
        snprintf(vals[F10_ROW_BACKUP], 48, "%s", bk);
        snprintf(vals[F10_ROW_RESUME], 48, "[ F10 / ESC ]");
        snprintf(vals[F10_ROW_QUIT], 48, "[ EXIT ]");

        for (int i = 0; i < F10_ROW_COUNT; i++) {
            float ry = row_y0 + i * row_h;
            if (i == sel) {
                f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.14f, 0.34f, 0.50f, 0.82f);
                f10d_rect(px + 10.0f * s, ry + 1.5f * s, 4.0f * s, row_h - 3.0f * s, 0.22f, 0.80f, 1.0f, 1.0f);
            } else if (i % 2 == 1) {
                f10d_rect(px + 10.0f * s, ry + 1.5f * s, pw - 20.0f * s, row_h - 3.0f * s, 0.08f, 0.12f, 0.18f, 0.45f);
            }
            float lr = (i == F10_ROW_QUIT) ? 1.0f : 0.90f;
            float lg = (i == F10_ROW_QUIT) ? 0.45f : (i == sel ? 0.98f : 0.92f);
            float lb = (i == F10_ROW_QUIT) ? 0.45f : 1.0f;
            float vr = (i == sel) ? 0.45f : 0.72f;
            float vg = (i == sel) ? 0.92f : 0.82f;
            float vb = (i == sel) ? 1.0f : 0.92f;
            if (i == F10_ROW_QUIT) { vr = 1.0f; vg = 0.55f; vb = 0.55f; }
            f10d_text(kLabels[i], px + 24.0f * s, ry, pw * 0.54f, row_h, 15.0f * s, 1, lr, lg, lb, 1.0f);
            f10d_text(vals[i], px + pw * 0.54f, ry, pw * 0.46f - 24.0f * s, row_h, 15.0f * s, 2, vr, vg, vb, 1.0f);
        }

        // Footer
        float fy = py + ph - ftr_h;
        f10d_rect(px, fy, pw, 1.0f, 0.22f, 0.74f, 0.97f, 0.30f);
        f10d_text("Hotkeys: Tab/F8 Turbo  F5-F7 FPS  F9 Mute  F10 Menu  F11 Fullscreen  F12 Shot",
                  px + 14.0f * s, fy + 4.0f * s, pw - 28.0f * s, 18.0f * s, 12.0f * s, 0, 0.68f, 0.78f, 0.88f, 0.92f);
        f10d_text("Game Keys: WASD/Arrows  A:Enter/K  B:Bksp/J  X/Y:X/Y  L/R:Q/E  +/-:P/O",
                  px + 14.0f * s, fy + 22.0f * s, pw - 28.0f * s, 18.0f * s, 11.5f * s, 0, 0.52f, 0.64f, 0.76f, 0.88f);

        // Diamond glow border drawn last so all 4 edges stay crisp over the header
        f10d_frame(px, py, pw, ph, 10.0f * s, 0.22f, 0.74f, 0.97f, 0.85f);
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
