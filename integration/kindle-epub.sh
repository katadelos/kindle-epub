#!/bin/sh
# Name: Native EPUB
# Author: katadelos
# kindle-epub package launcher

FBINK=/mnt/us/libkh/bin/fbink
RUN=/mnt/us/.eink-sdk/control/run
PROGRESS=/var/run/kindle-epub/progress

draw() {
    [ -x "$FBINK" ] || return 0
    "$FBINK" "$@" >/dev/null 2>&1 || true
}

show_screen() {
    draw -c
    draw -S 3 -y 5 -m "Native EPUB"
    draw -S 2 -y 32 -m "Please wait; do not tap Native EPUB again."
}

show_stage() {
    draw -S 2 -y 20 -x 2 -r "$2"
    draw -y 25 -P "$1"
}

status=$("$RUN" epubctl status 2>&1 || true)
case "$status" in
    *runtime=active*)
        draw -c
        draw -S 3 -y 5 -m "Native EPUB"
        draw -S 2 -y 20 -m "Native EPUB is already active."
        draw -S 2 -y 24 -m "Return to your library to open an EPUB."
        sleep 3
        exit 0
        ;;
esac

show_screen
if [ -f /var/run/kindle-epub.lock ] && ! flock -n /var/run/kindle-epub.lock true 2>/dev/null; then
    show_stage 0 "Activation is already in progress..."
else
    show_stage 0 "Starting Native EPUB activation..."
    "$RUN" epubctl start --background >/dev/null 2>&1 || true
fi

started=$(awk '{print $1}' /proc/uptime)
last_message=""
saw_activity=0
stopped_ticks=0

while :; do
    status=$("$RUN" epubctl status 2>/dev/null || true)
    case "$status" in
        *runtime=active*)
            show_stage 100 "Native EPUB is ready."
            draw -S 2 -y 32 -m "Open an EPUB from your library."
            sleep 2
            exit 0
            ;;
        *runtime=recovery-required*)
            saw_activity=1
            stopped_ticks=0
            ;;
        *runtime=stopped*)
            if [ "$saw_activity" = 1 ]; then
                stopped_ticks=$((stopped_ticks + 1))
                if [ "$stopped_ticks" -ge 4 ]; then
                    draw -S 2 -y 20 -x 2 -r "Activation failed (see kindle-epub.log)."
                    sleep 6
                    exit 1
                fi
            fi
            ;;
    esac

    if [ -r "$PROGRESS" ]; then
        percent=""
        message=""
        { IFS= read -r percent; IFS= read -r message; } < "$PROGRESS" 2>/dev/null || true
        if [ -n "$percent" ] && [ -n "$message" ]; then
            saw_activity=1
            if [ "$message" != "$last_message" ]; then
                show_stage "$percent" "$message"
                last_message="$message"
            fi
        fi
    fi

    now=$(awk '{print $1}' /proc/uptime)
    elapsed=$(awk -v a="$started" -v b="$now" 'BEGIN { printf "%d", b - a }')
    if [ "$elapsed" -ge 240 ]; then
        draw -S 2 -y 20 -x 2 -r "Activation timed out (see kindle-epub.log)."
        sleep 6
        exit 1
    fi
    sleep 1
done
