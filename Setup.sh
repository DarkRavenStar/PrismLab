#!/bin/sh
# Setup.sh - lists what the PrismLab build needs, asks before it installs what is missing, then builds and starts the editor.
# Arguments go to Tools/Setup.py; ./Setup.sh --check only looks.
cd "$(dirname "$0")" || exit 1

# Git Bash on Windows: the Windows setup is Setup.bat.
case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) exec ./Setup.bat "$@" ;;
esac

new_enough() {
    python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' 2>/dev/null
}

if ! command -v python3 >/dev/null 2>&1; then
    echo "Python 3.11 or newer is missing; the setup itself needs it."
    if [ "$1" = "--check" ] || ! command -v apt-get >/dev/null 2>&1; then
        exit 1
    fi
    if [ "$1" != "--yes" ]; then
        printf 'Install python3 with apt-get? [y/N] '
        read -r answer
        case "$answer" in y | Y | yes) ;; *) exit 1 ;; esac
    fi
    if [ "$(id -u)" -eq 0 ]; then
        apt-get update && apt-get install --yes python3
    elif command -v sudo >/dev/null 2>&1; then
        sudo apt-get update && sudo apt-get install --yes python3
    fi
    if ! command -v python3 >/dev/null 2>&1; then
        echo "python3 is still missing. Install it as root (apt-get install python3), then start ./Setup.sh again."
        exit 1
    fi
fi
if ! new_enough; then
    echo "PrismLab needs Python 3.11 or newer, and this system has $(python3 --version 2>&1). Ubuntu 24.04 has a new enough one."
    exit 1
fi
exec python3 -I Tools/Setup.py "$@"
