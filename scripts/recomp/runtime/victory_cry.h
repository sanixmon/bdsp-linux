// Persona-style Victory Cry post-battle party recovery hook for Pokémon Brilliant Diamond (v1.0.0)
#pragma once
#include <stdint.h>

enum {
    VC_TRIGGER_WIN_ONLY = 0,       // BTL_RESULT_WIN (1)
    VC_TRIGGER_WIN_CAPTURE = 1,    // BTL_RESULT_WIN (1) | BTL_RESULT_CAPTURE (5)
    VC_TRIGGER_ANY_NON_LOSS = 2,   // Win, Capture, Run, Enemy Run, Draw (not Lose=0)
};

typedef struct {
    int enabled;        // master switch (0/1)
    int restore_hp;     // CoreParam::RecoverHpFull (0/1)
    int restore_pp;     // CoreParam::RecoverWazaPPAll (0/1)
    int cure_status;    // CoreParam::RecoverSick (0/1)
    int revive_fainted; // 0 = Nuzlocke-safe (skip IsHpZero), 1 = revive fainted Pokemon too
    int trigger_mode;   // VC_TRIGGER_*
    int show_toast;     // show golden Persona toast banner when triggered (0/1)
    // live telemetry
    int trigger_count;
    int last_healed;
    int last_party_n;
    int last_result;
} VictoryCryConfig;

void victory_cry_get(VictoryCryConfig *out);
void victory_cry_set(const VictoryCryConfig *in);
int victory_cry_available(void);

// Weak hook implemented by f10_menu_vk.inc to pop up a golden Persona toast notification.
void victory_cry_notify_toast(const char *msg);
