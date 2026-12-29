#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
TARGET_PROC="wolfmp|iowolfmp|rtcwpro|wolfmp_vk_x64|wolfmp_gl_x64"
ADDED_TO_INPUT=0

# 1. Locate rtcw_spawntimer (local build first, then system-wide install)
if [[ -x "${SCRIPT_DIR}/rtcw_spawntimer" ]]; then
    TIMER_BIN="${SCRIPT_DIR}/rtcw_spawntimer"
elif [[ -x "./rtcw_spawntimer" ]]; then
    TIMER_BIN="./rtcw_spawntimer"
elif command -v rtcw_spawntimer >/dev/null 2>&1; then
    TIMER_BIN="$(command -v rtcw_spawntimer)"
else
    echo "Could not find rtcw_spawntimer binary (run 'make' or 'sudo make install')."
    exit 1
fi

# 2. Separate an optional leading keyboard device path from forwarded flags
KBD_DEV=""
EXTRA_ARGS=()
if [[ $# -gt 0 && -e "$1" ]]; then
    KBD_DEV="$1"
    shift
fi
EXTRA_ARGS=("$@")

# If the user didn't pass -c, pick the local maps.cfg or the installed one
HAS_CONFIG_FLAG=0
for arg in "${EXTRA_ARGS[@]}"; do
    if [[ "${arg}" == "-c" || "${arg}" == -c* ]]; then
        HAS_CONFIG_FLAG=1
        break
    fi
done

if [[ "${HAS_CONFIG_FLAG}" -eq 0 ]]; then
    if [[ -f "${SCRIPT_DIR}/maps.cfg" ]]; then
        EXTRA_ARGS+=(-c "${SCRIPT_DIR}/maps.cfg")
    elif [[ -f "/usr/local/share/rtcw_spawntimer/maps.cfg" ]]; then
        EXTRA_ARGS+=(-c "/usr/local/share/rtcw_spawntimer/maps.cfg")
    fi
fi

# 3. Auto-detect keyboard device if not passed explicitly
if [[ -z "${KBD_DEV}" ]]; then
    KBD_DEV="$(ls /dev/input/by-id/*-event-kbd 2>/dev/null | head -n 1 || true)"
fi
if [[ -z "${KBD_DEV}" || ! -e "${KBD_DEV}" ]]; then
    echo "Could not find a keyboard device under /dev/input/by-id/*-event-kbd"
    exit 1
fi

echo "[*] Binary:   ${TIMER_BIN}"
echo "[*] Keyboard: ${KBD_DEV}"
[[ ${#EXTRA_ARGS[@]} -gt 0 ]] && echo "[*] Flags:    ${EXTRA_ARGS[*]}"

# Cleanup runs on exit, Ctrl+C, or SIGTERM
cleanup() {
    echo ""
    if [[ -n "${TIMER_PID:-}" ]] && kill -0 "${TIMER_PID}" 2>/dev/null; then
        echo "[*] Stopping spawntimer (PID ${TIMER_PID})..."
        sudo kill "${TIMER_PID}" 2>/dev/null || true
        wait "${TIMER_PID}" 2>/dev/null || true
    fi

    if [[ "${ADDED_TO_INPUT}" -eq 1 ]]; then
        echo "[*] Removing ${USER} from 'input' group..."
        sudo gpasswd -d "${USER}" input >/dev/null || true
    fi
    echo "[*] Done."
}
trap cleanup EXIT INT TERM

# 4. Add to input group only if not already a member
if ! id -nG "${USER}" | grep -qw "input"; then
    echo "[*] Temporarily adding ${USER} to 'input' group..."
    sudo usermod -aG input "${USER}"
    ADDED_TO_INPUT=1
fi

# 5. Start spawntimer scoped to the 'input' group
echo "[*] Starting rtcw_spawntimer..."
sudo -g input -u "${USER}" "${TIMER_BIN}" -d "${KBD_DEV}" "${EXTRA_ARGS[@]}" &
TIMER_PID=$!

# 6. Wait until the game process starts, then watch until it exits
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

