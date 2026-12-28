#!/usr/bin/env bash
set -euo pipefail

TIMER_BIN="./rtcw_spawntimer"
TARGET_PROC="wolfmp|iowolfmp|rtcwpro|wolfmp_vk_x64"
ADDED_TO_INPUT=0
ORIG_PTRACE_SCOPE=""
PTRACE_CHANGED=0

KBD_DEV="${1:-$(ls /dev/input/by-id/*-event-kbd 2>/dev/null | head -n 1)}"
if [[ -z "${KBD_DEV}" || ! -e "${KBD_DEV}" ]]; then
    echo "Could not find a keyboard device under /dev/input/by-id/*-event-kbd"
    exit 1
fi
echo "[*] Using keyboard: ${KBD_DEV}"

cleanup() {
    echo ""
    if [[ -n "${TIMER_PID:-}" ]] && kill -0 "${TIMER_PID}" 2>/dev/null; then
        echo "[*] Stopping spawntimer (PID ${TIMER_PID})..."
        sudo kill "${TIMER_PID}" 2>/dev/null || true
        wait "${TIMER_PID}" 2>/dev/null || true
    fi

    if [[ "${PTRACE_CHANGED}" -eq 1 && -n "${ORIG_PTRACE_SCOPE}" ]]; then
        echo "[*] Restoring kernel.yama.ptrace_scope=${ORIG_PTRACE_SCOPE}..."
        sudo sysctl -qw "kernel.yama.ptrace_scope=${ORIG_PTRACE_SCOPE}" || true
    fi

    if [[ "${ADDED_TO_INPUT}" -eq 1 ]]; then
        echo "[*] Removing ${USER} from 'input' group..."
        sudo gpasswd -d "${USER}" input >/dev/null || true
    fi
    echo "[*] Done."
}
trap cleanup EXIT INT TERM

if ! id -nG "${USER}" | grep -qw "input"; then
    echo "[*] Temporarily adding ${USER} to 'input' group..."
    sudo usermod -aG input "${USER}"
    ADDED_TO_INPUT=1
fi

if [[ -r /proc/sys/kernel/yama/ptrace_scope ]]; then
    ORIG_PTRACE_SCOPE="$(cat /proc/sys/kernel/yama/ptrace_scope)"
    if [[ "${ORIG_PTRACE_SCOPE}" != "0" ]]; then
        echo "[*] Temporarily setting kernel.yama.ptrace_scope=0 (was ${ORIG_PTRACE_SCOPE})..."
        sudo sysctl -qw kernel.yama.ptrace_scope=0
        PTRACE_CHANGED=1
    fi
fi

echo "[*] Starting rtcw_spawntimer..."
sudo -g input -u "${USER}" "${TIMER_BIN}" -d "${KBD_DEV}" &
TIMER_PID=$!

echo "[*] Waiting for RtCW process (${TARGET_PROC})..."
while ! pgrep -if "${TARGET_PROC}" >/dev/null 2>&1; do
    if ! kill -0 "${TIMER_PID}" 2>/dev/null; then
        echo "[!] Spawntimer exited early."
        exit 1
    fi
    sleep 2
done

echo "[*] Game detected. Watching until it closes..."
while pgrep -if "${TARGET_PROC}" >/dev/null 2>&1; do
    if ! kill -0 "${TIMER_PID}" 2>/dev/null; then
        break
    fi
    sleep 2
done

echo "[*] Game closed."
