#!/usr/bin/env bash
# Tuned native Linux Vulkan launcher for Pokémon Brilliant Diamond (strahlender-xnu)
# Optimized for Intel UHD Graphics 620 (Gen9 KBL GT2, unified memory, 7.5 GiB RAM)
#
# Usage:
#   ./play-bd.sh                   # SDL3 Vulkan, 720p handheld mode, 60 FPS cap, unified-memory zero-copy
#   ./play-bd.sh --docked          # 1080p docked mode (heavier on UHD 620)
#   ./play-bd.sh --fps 30          # Lock 30 FPS (Switch-like smooth frame pacing)
#   ./play-bd.sh --hud             # Enable MangoHud FPS overlay
#   ./play-bd.sh --qt              # Launch with Qt 6 menu bar frontend instead of SDL3
#   ./play-bd.sh --window 960x540  # Custom initial window size
set -euo pipefail

ROOT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
cd "$ROOT"

USE_QT=0
WIN_SIZE="${BDSP_WINDOW:-1280x720}"
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
  case "$1" in
    --qt) USE_QT=1; shift ;;
    --docked) export BDSP_HANDHELD=0; shift ;;
    --handheld) export BDSP_HANDHELD=1; shift ;;
    --msaa) export BDSP_NO_MSAA=0; shift ;;
    --no-msaa) export BDSP_NO_MSAA=1; shift ;;
    --fps) export BDSP_FPS="$2"; shift 2 ;;
    --hud) export BDSP_MANGOHUD=1; shift ;;
    --window) WIN_SIZE="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) EXTRA_ARGS+=("$1"); shift ;;
  esac
done

export BDSP_IMG="${BDSP_IMG:-$ROOT/work/recomp/img_gfx}"
export BDSP_FIRMWARE_DATA="${BDSP_FIRMWARE_DATA:-$ROOT/work/recomp/firmware}"

# Intel Gen9 (UHD 620) critical fix:
# Clips NVN imported buffer from 5069 MiB -> 3277 MiB (< 4 GiB maxStorageBufferRange).
# Prevents black screen, fixes 3D compute skinning vertex explosions, and saves ~1.8 GiB RAM.
export BDSP_NVN_MEM_BASE="${BDSP_NVN_MEM_BASE:-7200000000}"

# Unified memory optimization (Intel iGPU has 1 DEVICE_LOCAL heap, no PCIe bus):
# Skips redundant gmem->gfast->gmem copies & full GPU pipeline barriers per compute dispatch.
export BDSP_VK_GMEM_FAST="${BDSP_VK_GMEM_FAST:-0}"

# Load saved F10 menu defaults (handheld/fps) unless overridden by CLI flags or env
MENU_CFG="${BDSP_MENU_CONFIG:-$ROOT/work/recomp/bdsp_menu.cfg}"
export BDSP_MENU_CONFIG="$MENU_CFG"
if [ -f "$MENU_CFG" ]; then
  if [ -z "${BDSP_HANDHELD:-}" ]; then
    cfg_hh="$(sed -n 's/^handheld=//p' "$MENU_CFG" | tail -n1)"
    [ -n "$cfg_hh" ] && export BDSP_HANDHELD="$cfg_hh"
  fi
  if [ -z "${BDSP_NO_MSAA:-}" ]; then
    cfg_msaa="$(sed -n 's/^no_msaa=//p' "$MENU_CFG" | tail -n1)"
    [ -n "$cfg_msaa" ] && export BDSP_NO_MSAA="$cfg_msaa"
  fi
  if [ -z "${BDSP_FPS:-}" ]; then
    cfg_fps="$(sed -n 's/^fps=//p' "$MENU_CFG" | tail -n1)"
    [ -n "$cfg_fps" ] && export BDSP_FPS="$cfg_fps"
  fi
fi

# Handheld mode (720p internal render = 2.25x less fillrate than 1080p docked on UHD 620).
export BDSP_HANDHELD="${BDSP_HANDHELD:-1}"

# Disable 4x MSAA G-buffer by default on UHD 620 (cuts fillrate & bandwidth up to 4x; override with --msaa or F10 menu).
export BDSP_NO_MSAA="${BDSP_NO_MSAA:-1}"

# Rolling auto-backup of SaveData.bin on launch (only when changed; keeps latest 10 backups).
SAVE_FILE="$ROOT/work/recomp/save/save_1/SaveData.bin"
if [ -s "$SAVE_FILE" ]; then
  BK_DIR="$ROOT/work/recomp/save/backups"
  mkdir -p "$BK_DIR"
  LATEST_BK="$(ls -1t "$BK_DIR"/SaveData-*.bin 2>/dev/null | head -n1 || true)"
  if [ -z "$LATEST_BK" ] || ! cmp -s "$SAVE_FILE" "$LATEST_BK"; then
    cp -f "$SAVE_FILE" "$BK_DIR/SaveData-$(date +%Y%m%d-%H%M%S).bin"
    ls -1t "$BK_DIR"/SaveData-*.bin 2>/dev/null | tail -n +11 | xargs -r rm -f
  fi
fi

# Frame rate cap (in-window hotkeys: F10=Settings Menu, F5=30, F6=60, F7=120; F1-F4=window sizes)
export BDSP_FPS="${BDSP_FPS:-60}"

# Disable global MangoHud unless --hud or BDSP_MANGOHUD=1 is passed
if [ "${BDSP_MANGOHUD:-0}" = "1" ]; then
  export MANGOHUD=1
  unset DISABLE_MANGOHUD
else
  export MANGOHUD=0
  export DISABLE_MANGOHUD=1
fi

# Display session detection (Wayland preferred, X11 fallback)
UID_NUM="$(id -u)"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$UID_NUM}"
if [ -z "${WAYLAND_DISPLAY:-}" ]; then
  WL="$(ls "$XDG_RUNTIME_DIR"/wayland-* 2>/dev/null | grep -v '\.lock$' | head -n1 | xargs -r basename || true)"
  [ -n "$WL" ] && export WAYLAND_DISPLAY="$WL"
fi

if [ "$USE_QT" -eq 1 ]; then
  if [ -n "${WAYLAND_DISPLAY:-}" ]; then
    export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland}"
  else
    export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"
  fi
  export BDSP_WINDOW="$WIN_SIZE"
  exec "$ROOT/work/recomp/bdsp_boot_vk_qt" "${EXTRA_ARGS[@]}"
else
  if [ -n "${WAYLAND_DISPLAY:-}" ]; then
    export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland}"
  fi
  exec "$ROOT/work/recomp/bdsp_boot_vk" --window "$WIN_SIZE" --timeout 86400 "${EXTRA_ARGS[@]}"
fi
