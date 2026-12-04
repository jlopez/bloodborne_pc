#!/usr/bin/env bash
# macOS (Apple Silicon, x86-64 under Rosetta 2): prepares the game image, compiles the patches
# and starts out/mac/bb-probe. The Mac counterpart of run.sh, without the mod view, the menu
# layers (scripts/linux_start.py) and the GPU capability check. Written for the system's bash 3.2.
#
#   ./run-mac.sh [game folder] [bb-probe options]
#
# The game folder (the one with eboot.bin) is remembered in out/mac/game-dir after the first
# start; BB_GAME_DIR overrides it. Settings: out/mac/user/bbport.ini (the in-game menu writes it).
#   BB_MENU_KEY   key that opens the in-game menu (default here F10: Mac keyboards have no Insert)
#   BB_MENU_PAD   l3+r3 (default, both sticks pressed), back+start or off
#   BB_FPS        uncap (default), 90, 60 or 30 (unpatched)
#   BB_LOG        log file (default out/mac/user/last_run.log); "-" writes to the terminal
#   BB_DISPLAY    display the window opens on: an index (0 = first) or part of its name, any
#                 case ("lg", "built-in"); the log lists the displays and the one chosen
set -euo pipefail
cd -- "$(dirname -- "$0")"
data=out/mac
out=$data/img-native   # generated image, eboot.elf and patches.bin
user=${BB_USER_DIR:-$data/user}
probe=$data/bb-probe
mkdir -p "$out" "$user"
export BB_CONFIG=${BB_CONFIG:-$user/bbport.ini}
PYTHON=${PYTHON:-$(command -v python3 || true)}
if [[ -z $PYTHON ]]; then echo 'Install Python 3 or set PYTHON.' >&2; exit 1; fi

game=${BB_GAME_DIR:-}
if [[ -z $game && $# -gt 0 && -d $1 ]]; then game=$1; shift; fi
if [[ -z $game && -f $data/game-dir ]]; then game=$(cat "$data/game-dir"); fi
if [[ -z $game || ! -f $game/eboot.bin ]]; then
    echo "No eboot.bin in '${game:-}'. Usage: ./run-mac.sh <game folder> (or set BB_GAME_DIR)." >&2; exit 1
fi
printf '%s\n' "$game" > "$data/game-dir"
export BB_GAME_DIR=$game

if [[ ! -x $probe ]]; then ./build-mac.sh; fi

# The image is made again when the game's executable or a script is newer than it. Rosetta hides
# AVX, BMI1, LZCNT and MOVBE from CPUID unless asked, though it runs them: the Legacy CPU
# translation (scripts/cpu_compat.py) would be chosen for nothing.
export BB_LEGACY_CPU=${BB_LEGACY_CPU:-0}
export ROSETTA_ADVERTISE_AVX=1
stale=0
if [[ ! -f $out/boot-linked.bin || ! -f $out/content.bin || ! -f $out/eboot.elf ]]; then stale=1
elif [[ $game/eboot.bin -nt $out/boot-linked.bin ]]; then stale=1
else
    for script in scripts/prepare.py scripts/link_libc.py scripts/link_modules.py scripts/cpu_compat.py scripts/content_profile.py; do
        if [[ $script -nt $out/boot-linked.bin ]]; then stale=1; fi
    done
fi
if (( stale )); then
    "$PYTHON" scripts/prepare.py "$game" --out "$out"
    "$PYTHON" scripts/link_libc.py "$game" --out "$out"
    "$PYTHON" scripts/link_modules.py "$game" --out "$out"
    "$PYTHON" scripts/content_profile.py "$game" --out "$out" --sku "${BB_CONTENT_SKU:-full}"
fi
if "$PYTHON" -c 'import json,sys; sys.exit(0 if json.load(open(sys.argv[1])).get("cpu_compat",{}).get("enabled") else 1)' "$out/link.json"; then
    export BB_CPU_COMPAT=1
else
    unset BB_CPU_COMPAT
fi

# Quit to Desktop, PC Settings and Rebirth add game code whose texts are layers made by
# scripts/linux_start.py, which is not run here: no game code without the texts (as run.sh).
export BB_QUIT_TO_DESKTOP=0 BB_PC_MENU=0 BB_REBIRTH=0

# Sizes chosen for the previous launch are recomputed after an in-game restart (as run.sh).
if [[ ${BB_AUTO_RENDER_RES:-} == 1 ]]; then
    unset BB_RENDER_RES BB_OUTPUT_RES BB_AUTO_RENDER_RES
fi
fps=${BB_FPS:-uncap}
# The menu's frame cap (bbport.ini frame_cap, as run.py): read at every start, so a cap changed
# in the menu holds after the in-game restart. A BB_FPS_LIMIT given for the first start is kept.
if [[ ${BB_AUTO_FPS_LIMIT:-} == 1 || -z ${BB_FPS_LIMIT:-} ]]; then
    unset BB_FPS_LIMIT
    if [[ -f $BB_CONFIG ]]; then
        while IFS= read -r line || [[ -n $line ]]; do
            if [[ $line =~ ^frame_cap=([0-9]+)$ ]]; then export BB_FPS_LIMIT=${BASH_REMATCH[1]}; fi
        done < "$BB_CONFIG"
    fi
    export BB_AUTO_FPS_LIMIT=1
fi
scaled_render='' scaled_output=''
if [[ -z ${BB_RENDER_RES:-} ]]; then
    read -r scaled_render scaled_output < <("$PYTHON" scripts/patches.py --print-scaled --settings "$BB_CONFIG") || true
fi
# Output above 1080p: the game renders at the preset's share of the output (a patch at start) and
# the upscaler fills the output; live_resolution=1 (bbport.ini) or BB_LIVE_RES=1 keeps the game at
# 1920x1080 and scales the host's targets instead. "auto" needs the GPU check: startup patch here.
live=0
if [[ -n $scaled_output ]]; then
    live=${BB_LIVE_RES:-}
    if [[ -z $live && -f $BB_CONFIG ]]; then
        while IFS= read -r line || [[ -n $line ]]; do
            if [[ $line =~ ^live_resolution=([01]|auto)$ ]]; then live=${BASH_REMATCH[1]}; fi
        done < "$BB_CONFIG"
    fi
    if [[ $live != 1 ]]; then live=0; fi
    if [[ $live == 1 ]]; then
        echo "Output ${scaled_output}: live resolution changes (live_resolution=0: startup patch)"
    else
        export BB_RENDER_RES=$scaled_render BB_OUTPUT_RES=$scaled_output BB_AUTO_RENDER_RES=1
        export BB_DMEM_MB=${BB_DMEM_MB:-9152}
        echo "Output ${scaled_output}: scene ${scaled_render}, direct memory ${BB_DMEM_MB} MiB (live_resolution=1: live changes)"
    fi
fi
"$PYTHON" scripts/patches.py --out "$out" --fps "$fps" --extra "${BB_PATCHES:-}" --settings "$BB_CONFIG" --game-dir "$game" \
    --render-res "${BB_RENDER_RES:-}" --output-res "${BB_OUTPUT_RES:-}" \
    --patches-dir "${BB_PATCHES_DIR:-$data/patches}" --patches-config "${BB_PATCHES_CONFIG:-$data/patches.json}"
# Chosen at every start (as run.sh): a frame rate changed in the menu must not keep the old pacing.
if [[ ${BB_AUTO_VBLANK:-} == 1 || -z ${BB_VBLANK_HZ:-} ]]; then
    case $fps in uncap) export BB_VBLANK_HZ=0 ;; 90) export BB_VBLANK_HZ=90 ;; *) export BB_VBLANK_HZ=60 ;; esac
    export BB_AUTO_VBLANK=1
fi

export BB_GPU_USER_DIR=$PWD/$user
case $user in /*) export BB_GPU_USER_DIR=$user ;; esac
export BB_MENU_KEY=${BB_MENU_KEY:-F10}
# The game's "restart" (a resolution or preset changed in the menu) starts this script again.
export BB_RESTART_SCRIPT=run-mac.sh
log=${BB_LOG:-$user/last_run.log}
if [[ $log != - ]]; then
    # An in-game restart keeps writing the log the first start opened.
    if [[ ${BB_MAC_RESTARTED:-} != 1 ]]; then
        echo "Log: $log"
        exec >"$log" 2>&1
    fi
fi
export BB_MAC_RESTARTED=1
exec "$probe" "$out/boot-linked.bin" --content-profile "$out/content.bin" --patches "$out/patches.bin" \
    --app0 "$game" --user "$user" --timeout "${BB_TIMEOUT:-0}" "$@"
