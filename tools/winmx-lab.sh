#!/usr/bin/env bash
# Launch only the supplied lab directory and system tools in a loopback-only namespace.
set -eu

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 PRIVATE_LAB_DIRECTORY COMMAND [ARGS...]" >&2
    exit 2
fi
lab=$(realpath -e -- "$1")
shift
case "$lab" in
    /|"$HOME"|"$PWD") echo "Choose a dedicated private lab directory" >&2; exit 2 ;;
esac
if [ ! -d "$lab" ] || [ "$(stat -c %u -- "$lab")" != "$(id -u)" ] ||
   [ "$(stat -c %a -- "$lab")" != 700 ]; then
    echo "The lab must be a private directory owned by the current user (chmod 700)" >&2
    exit 2
fi
mkdir -p -- "$lab/home"

# A different network, IPC, PID and mount namespace are mandatory. There is no
# fallback to a host-network Wine process or to a host graphical session.
exec bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --ro-bind /etc /etc \
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib /lib64 \
    --dev /dev --proc /proc --tmpfs /tmp --tmpfs /run --tmpfs /var \
    --bind "$lab" /lab --chdir /lab \
    --setenv HOME /lab/home --setenv PATH /lab/runtime/usr/bin:/usr/bin \
    --setenv LANG C.UTF-8 --setenv DISPLAY :91 --setenv LD_LIBRARY_PATH /lab/runtime/usr/lib \
    --setenv WINEDLLOVERRIDES 'mscoree,mshtml=' --setenv WINEDEBUG -all \
    /usr/bin/sh -ec '
        test "$(ip -o link show | wc -l)" -eq 1
        ip -o link show dev lo | grep -q "<LOOPBACK,UP"
        test -z "$(ip -4 route show)"
        test -z "$(ip -6 route show default)"
        exec "$@"
    ' winmx-lab "$@"
