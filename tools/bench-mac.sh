#!/usr/bin/env bash
# Unattended frame-rate benchmark of the macOS build (run-mac.sh, out/mac/bb-probe).
#
#   tools/bench-mac.sh CONFIG [CONFIG ...]
#
# For each configuration: restores a benchmark copy of the user folder (out/mac/bench-user, made
# once from out/mac/user; the real one is only read), writes the configuration into the copy's
# bbport.ini, starts run-mac.sh on the copy, walks title -> Play Offline -> Continue through a pad
# file (BB_PAD_FILE), waits until the world is drawn and the shader/pipeline compiles have
# stopped, measures MEASURE seconds standing still, captures the game's own window, stops the
# game and prints one summary line. Logs, captures and samples go to out/mac/runs/bench/.
#
# Configurations (names are what the report uses):
#   A  1920x1080, upscaler off           B  3840x2160, upscaler off (native 4K scene)
#   C  3840x2160, FSR 3.1 Quality        D  3840x2160, FSR 3.1 Balanced
#   E  3840x2160, FSR 3.1 Performance    U  3840x2160, FSR 3.1 Ultra Performance
#   T  3840x2160, port TAA               BL 3840x2160, upscaler off, live_resolution=1
#   CL 3840x2160, FSR 3.1 Quality, live_resolution=1
# Environment: MEASURE (s, default 75), SETTLE (s after the world appears, default 30),
#   TAG (suffix for the log names, default r1), BENCH_UNCAP=1 (BB_FPS_LIMIT=0 and Immediate
#   present mode; on KosmicKrisp presentation still holds 60 Hz, see the report),
#   CAPTURE=1 (a command list capture, vk_command_capture.h, at the title screen and one after
#   the measurement, through the trigger file; they land in out/mac/bench-user/captures/).
#
# Limits: macOS only (Vision OCR and CoreGraphics through tools/bench-mac-win.swift, built here
# with swiftc). The menu checks read menu texts by OCR, not which item is highlighted: it relies
# on Play Offline and Continue being the highlighted defaults (they are with this save) and stops
# when the screen after a press is not the expected one. The character must stand where the save
# puts it; the savedata is restored from out/mac/user before every run so autosaves of a previous
# run cannot move it. FPS statistics are over the 5 s "Frame stats" intervals, so min/max are
# 5 s averages; the worst single frame comes from the same lines. Written for bash 3.2.
set -uo pipefail
cd -- "$(dirname -- "$0")/.."
root=$PWD
user=out/mac/user
bench=out/mac/bench-user
dir=out/mac/runs/bench
mkdir -p "$dir"
helper=$dir/bench-mac-win
MEASURE=${MEASURE:-75}
SETTLE=${SETTLE:-30}
TAG=${TAG:-r1}

if [[ ! -x $helper || tools/bench-mac-win.swift -nt $helper ]]; then
    swiftc -O -o "$helper" tools/bench-mac-win.swift || exit 1
fi
if [[ ! -d $bench ]]; then
    cp -Rp "$user" "$bench" || exit 1
fi
# The settings every configuration starts from: the user's own at the first benchmark run.
if [[ ! -f $bench/bbport.ini.base ]]; then cp "$bench/bbport.ini" "$bench/bbport.ini.base"; fi

# A bb-probe that this script did not start (the user's game) would share the GPU: refuse.
if pgrep -f 'out/mac/bb-probe' >/dev/null; then
    echo "bench: a bb-probe is already running; not starting another." >&2; exit 1
fi

set_key() { # set_key file key value: replaces key=..., or appends it
    local file=$1 key=$2 value=$3
    if grep -q "^$key=" "$file"; then
        sed -i '' -e "s/^$key=.*/$key=$value/" "$file"
    else
        echo "$key=$value" >> "$file"
    fi
}

configure() { # configure NAME: writes the configuration into the bench bbport.ini
    local ini=$bench/bbport.ini out=3840x2160 up=fsr3 preset=0 live=0
    case $1 in
        A) out=1920x1080 up=off ;;
        B) up=off ;;
        C) preset=1 ;;
        D) preset=2 ;;
        E) preset=3 ;;
        U) preset=4 ;;
        T) up=taa ;;
        BL) up=off live=1 ;;
        CL) preset=1 live=1 ;;
        *) echo "bench: unknown configuration $1" >&2; return 1 ;;
    esac
    cp "$bench/bbport.ini.base" "$ini"
    set_key "$ini" output_res "$out"
    set_key "$ini" upscaler "$up"
    set_key "$ini" preset "$preset"
    set_key "$ini" live_resolution "$live"
    set_key "$ini" frame_cap ''
    set_key "$ini" fps_mode uncap
}

# Host input off: the game window takes the keyboard focus when it opens, so whatever the user
# types elsewhere (and a connected controller or the mouse) would move the character, as it did
# in the first 4K runs. The game re-adds the default bindings to an input file without any
# controller or keyboard line, so this one binds only L3 (nothing while standing) to Scroll Lock
# and the controller's L3. The pad file is injected after the bindings and is not affected.
input_ini=$root/$dir/bench-input.ini
printf '%s\n' '# tools/bench-mac.sh: no host input during the benchmark' 'l3 = scrolllock' 'l3 = l3' > "$input_ini"

pid=''
stop_game() { # SIGTERM to the game this script started; SIGKILL if it is still there after 15 s
    [[ -z $pid ]] && return
    kill "$pid" 2>/dev/null
    local i=0
    while kill -0 "$pid" 2>/dev/null && (( i < 30 )); do sleep 0.5; i=$((i+1)); done
    kill -9 "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    pid=''
}
trap 'stop_game; exit 130' INT TERM

shot() { # shot FILE: captures this game's window only (never the screen)
    local id
    id=$("$helper" id "$pid" 2>/dev/null) || return 1
    screencapture -x -o -l"$id" "$1" 2>/dev/null && sips -Z 1400 "$1" >/dev/null 2>&1
}
screen_text() { # screen_text NAME: captures and prints the OCR text of the window
    local f=$dir/$name-$1.png
    shot "$f" && "$helper" ocr "$f"
}
press() { # press TOKEN: held 0.3 s, then released (the game polls the file every 20 ms)
    echo "$1" > "$pad"; sleep 0.3; : > "$pad"
    echo "  $(date +%T) press $1" >> "$marks"
}
alive() { kill -0 "$pid" 2>/dev/null; }
capture_frame() { # capture_frame WHAT: one command list capture through the trigger file
    [[ ${CAPTURE:-0} == 1 ]] || return 0
    local before t0=$SECONDS
    before=$(grep -c 'Command capture: .*frame.json' "$log")
    : > "$trigger"
    while alive && (( SECONDS - t0 < 30 )); do
        if (( $(grep -c 'Command capture: .*frame.json' "$log") > before )); then
            echo "  $(date +%T) capture ($1): $(grep 'Command capture: .*frame.json' "$log" | tail -1)" >> "$marks"
            return 0
        fi
        sleep 1
    done
    echo "  $(date +%T) capture ($1): none written in 30 s" >> "$marks"
}
draws_now() { # draws/frame of the latest Frame stats line
    grep 'Frame stats' "$log" | tail -1 | sed -nE 's/.* ([0-9]+) draws\/frame.*/\1/p'
}

# Waits up to $2 s until the window's OCR text matches the extended regex $1; prints the text.
wait_text() {
    local re=$1 limit=$2 t0=$SECONDS text
    while alive && (( SECONDS - t0 < limit )); do
        text=$(screen_text "$3")
        if echo "$text" | grep -qE "$re"; then echo "  $(date +%T) saw /$re/" >> "$marks"; return 0; fi
        sleep 3
    done
    return 1
}

navigate() { # title -> Play Offline -> Continue -> world; 0 when the world is drawn
    # Logos, then the title with Play Online / Play Offline (Offline highlighted here).
    wait_text 'Play Offline' 240 title || { echo "no title screen"; return 1; }
    sleep 2
    capture_frame title
    press cross
    # The main menu of the offline game: Continue (highlighted), Load Game, New Game, ...
    wait_text 'Load Game' 40 menu || { echo "no main menu after Play Offline"; return 1; }
    sleep 2
    # Last check before the press that loads the save: Continue must be on screen.
    "$helper" ocr "$dir/$name-menu.png" | grep -qx 'Continue' || { echo "no Continue item"; return 1; }
    press cross
    # The world: Frame stats with hundreds of draws a frame (menus draw under ~50), 3 in a row.
    local t0=$SECONDS n=0 last=0 count d
    while alive && (( SECONDS - t0 < 180 )); do
        count=$(grep -c 'Frame stats' "$log")
        if (( count != last )); then
            last=$count; d=$(draws_now)
            if (( ${d:-0} >= 200 )); then n=$((n+1)); else n=0; fi
            if (( n >= 3 )); then echo "  $(date +%T) world (draws $d)" >> "$marks"; return 0; fi
        fi
        sleep 1
    done
    echo "world not reached"; return 1
}

# Summary of the Frame stats / pacing / latency lines from line $1 of the log on, plus samples.
summarize() {
    local from=$1
    tail -n +"$from" "$log" | awk -v name="$name" -v gpu="$dir/$name.gpu" -v rss="$rss_kb" '
        /^Frame stats:/ {
            fps=$3; n++; s+=fps; if (n==1||fps<mn) mn=fps; if (fps>mx) mx=fps
            if (match($0,/worst frame [0-9.]+/)) { w=substr($0,RSTART+12,RLENGTH-12)+0; if (w>worst) worst=w }
            if (match($0,/[0-9]+ shader\/pipeline compiles/)) comp+=substr($0,RSTART,RLENGTH)+0
            if (match($0,/[0-9]+ draws\/frame/)) dr+=substr($0,RSTART,RLENGTH)+0
            if (match($0,/idle [0-9.]+%/)) idle+=substr($0,RSTART+5,RLENGTH-6)+0
            if (match($0,/GPU ticks [0-9.]+%/)) tick+=substr($0,RSTART+10,RLENGTH-11)+0
            if (match($0,/host copies [0-9.]+%/)) hc+=substr($0,RSTART+12,RLENGTH-13)+0
        }
        /^Frame pacing:/ { pn++; if (match($0,/median [0-9.]+/)) pm+=substr($0,RSTART+7,RLENGTH-7)+0
                           if (match($0,/p99 [0-9.]+/)) { p=substr($0,RSTART+4,RLENGTH-4)+0; if (p>p99) p99=p } }
        /^Latency:/ { ln++; lat+=$2; if (match($0,/GPU thread [0-9.]+/)) lg+=substr($0,RSTART+11,RLENGTH-11)+0 }
        END {
            while ((getline line < gpu) > 0) {
                if (match(line,/"Device Utilization %"=[0-9]+/)) { gn++; g+=substr(line,RSTART+23,RLENGTH-23)+0 }
            }
            if (!n) { printf "%s: no Frame stats in the window\n", name; exit }
            printf "%s: FPS mean %.1f min %.1f max %.1f | worst %.1f ms | draws %d | idle %.1f%% | GPU ticks %.1f%% | host copies %.1f%% | compiles %d | pacing median %.2f p99 %.2f ms | latency %.1f ms (GPU thread %.1f) | GPU device %.0f%% (%d samples) | RSS %.0f MiB | %d intervals\n",
                name, s/n, mn, mx, worst, dr/n, idle/n, tick/n, hc/n, comp, pn?pm/pn:0, p99, ln?lat/ln:0, ln?lg/ln:0, gn?g/gn:0, gn, rss/1024, n
        }'
}

run_config() {
    name=$1-$TAG
    log=$dir/$name.log
    marks=$dir/$name.marks
    pad=$root/$dir/$name.pad
    : > "$pad"; : > "$marks"
    configure "$1" || return 1
    # The same spawn point every run: the user's savedata (read only), not the copy's autosaves.
    rm -rf "$bench/savedata" && cp -Rp "$user/savedata" "$bench/savedata"
    local extra=''
    if [[ ${BENCH_UNCAP:-0} == 1 ]]; then extra='BB_FPS_LIMIT=0 BB_PRESENT_MODE=Immediate'; fi
    trigger=$root/$dir/$name.capture-trigger
    rm -f "$trigger"
    if [[ ${CAPTURE:-0} == 1 ]]; then extra="$extra BB_CAPTURE_TRIGGER=$trigger"; fi
    # BB_TIMEOUT is the loader's own watchdog, a safety net (exit 138); the script stops the game.
    env $extra BB_USER_DIR=$bench BB_CONFIG=$bench/bbport.ini BB_PAD_FILE="$pad" BB_FRAME_STATS=1 \
        BB_INPUT_CONFIG="$input_ini" BB_MENU_KEY=none BB_MENU_PAD=off \
        BB_TIMEOUT=$((MEASURE + SETTLE + 600)) BB_LOG="$log" ./run-mac.sh > "$dir/$name.out" 2>&1 &
    pid=$!
    echo "  $(date +%T) started pid $pid ($1: $(grep -E '^(output_res|upscaler|preset|live_resolution)=' "$bench/bbport.ini" | tr '\n' ' '))" >> "$marks"
    local why
    if ! why=$(navigate); then
        echo "$name: FAILED: $why (see $marks and $dir/$name-*.png)"; stop_game; return 1
    fi
    # Settle: at least SETTLE s, and until 3 Frame stats lines in a row have no compiles.
    local t0=$SECONDS quiet=0 last=0 count
    while alive && (( SECONDS - t0 < SETTLE + 120 )); do
        count=$(grep -c 'Frame stats' "$log")
        if (( count != last )); then
            last=$count
            if grep 'Frame stats' "$log" | tail -1 | grep -q ' 0 shader/pipeline compiles'; then quiet=$((quiet+1)); else quiet=0; fi
        fi
        if (( SECONDS - t0 >= SETTLE && quiet >= 3 )); then break; fi
        sleep 1
    done
    # Measure: the log from here on, GPU utilisation once a second, RSS at the end.
    local from=$(( $(wc -l < "$log") + 1 ))
    echo "  $(date +%T) measuring from log line $from" >> "$marks"
    : > "$dir/$name.gpu"
    shot "$dir/$name-start.png"   # with -world.png at the end: shows the view did not change
    t0=$SECONDS
    while alive && (( SECONDS - t0 < MEASURE )); do
        ioreg -r -d 1 -c AGXAccelerator | grep -oE '"(Device|Renderer|Tiler) Utilization %"=[0-9]+' | tr '\n' ' ' >> "$dir/$name.gpu"
        echo >> "$dir/$name.gpu"
        sleep 1
    done
    if ! alive; then echo "$name: FAILED: the game exited during the measurement (see $log)"; pid=''; return 1; fi
    rss_kb=$(ps -o rss= -p "$pid" | tr -d ' ')
    shot "$dir/$name-world.png"
    echo "  $(date +%T) measured" >> "$marks"
    capture_frame world
    stop_game
    # What the start script and the renderer say they set up (proof the configuration took effect).
    local setup
    setup=$( { grep -E '^Output [0-9]+x[0-9]+:' "$dir/$name.out"; \
               grep -E '^(Upscaler: (FSR 3 context|.*unavailable|.*falling back|FSR 3 .*failed)|TAA: context|Output resolution:|VideoOut:)' "$log" | sort -u; } | tr '\n' ';')
    echo "$name: setup: $setup"
    summarize "$from"
}

for config in "$@"; do
    run_config "$config"
done
