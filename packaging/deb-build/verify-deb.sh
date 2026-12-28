#!/usr/bin/env bash
# Check a built .deb in a clean container of a target distribution.
#
#   verify-deb.sh TARGET DEB OUTPUT_DIR [CHECK_IMAGE_TARGET]
#
# Starts from the pinned base image of TARGET (targets.conf), installs the
# package with apt (dependencies come from that distribution's archive), and
# checks: package files, desktop entry and icon, headless start, desktop start
# under Xvfb (screenshot), that ~/.IronMX survives reinstall, remove and purge,
# and that removal leaves no program files. CHECK_IMAGE_TARGET lets one .deb be
# checked on another distribution (cross-compatibility).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 3 ] || { sed -n '2,11p' "$0"; exit 2; }
target=${4:-$1}; deb=$(realpath "$2"); out=$(realpath -m "$3")
read -r _ base _ _ _ < <(awk -v t="$target" '$1==t' "$here/targets.conf")
[ -n "${base:-}" ] || { echo "Unknown target $target" >&2; exit 2; }
mkdir -p "$out"

status=0
docker run --rm -i -e DEBIAN_FRONTEND=noninteractive -e LC_ALL=C.UTF-8 \
    -v "$deb:/pkg/$(basename "$deb"):ro" -v "$out:/out" "$base" bash -s "$(basename "$deb")" \
    > "$out/verify.log" 2>&1 <<'CHECK' || status=$?
set -uo pipefail
deb=/pkg/$1; fail=0
step() { echo; echo "=== $*"; }
check() { if "$@"; then echo "PASS: $*"; else echo "FAIL: $*"; fail=1; fi; }

step "system"; grep PRETTY_NAME /etc/os-release
# Minimal Docker images of Ubuntu tell dpkg to drop docs and man pages; a normal
# installation keeps them, so the check does too.
if [ -e /etc/dpkg/dpkg.cfg.d/excludes ]; then echo "removed the minimal-image dpkg excludes"; rm -f /etc/dpkg/dpkg.cfg.d/excludes; fi
apt-get update -qq
step "install with apt (native dependencies only)"
check apt-get install -y -qq "$deb"
dpkg-query -W -f '${Package} ${Version} ${Status}\n' ironmx
step "declared dependencies"; dpkg-query -W -f '${Depends}\n' ironmx | tr ',' '\n' | sed 's/^ */  /'
step "package files"; dpkg -L ironmx | sort
check dpkg --verify ironmx
check test -x /usr/bin/ironmx
check test -x /usr/bin/ironmx-headless
check test -f /usr/share/doc/ironmx/copyright
check bash -c 'test -f /usr/share/doc/ironmx/THIRD_PARTY.md || test -f /usr/share/doc/ironmx/THIRD_PARTY.md.gz'
check bash -c 'test -f /usr/share/doc/ironmx/README.md || test -f /usr/share/doc/ironmx/README.md.gz'
check test -f /usr/share/man/man1/ironmx.1.gz
check test -f /usr/share/man/man1/ironmx-headless.1.gz
check test -f /usr/share/icons/hicolor/scalable/apps/org.irongatelabs.IronMX.svg
check test -f /usr/share/applications/org.irongatelabs.IronMX.desktop
step "maintainer scripts"; ls /var/lib/dpkg/info/ironmx.* | sed 's|.*/||'
for s in /var/lib/dpkg/info/ironmx.postinst /var/lib/dpkg/info/ironmx.prerm /var/lib/dpkg/info/ironmx.postrm; do
    [ -f "$s" ] && { echo "--- $s"; cat "$s"; }
done
step "missing libraries"
check bash -c '! ldd /usr/bin/ironmx /usr/bin/ironmx-headless | grep "not found"'
step "desktop entry"
apt-get install -y -qq --no-install-recommends desktop-file-utils xvfb x11-utils xauth imagemagick procps iproute2 >/dev/null 2>&1
cat /usr/share/applications/org.irongatelabs.IronMX.desktop
check desktop-file-validate /usr/share/applications/org.irongatelabs.IronMX.desktop

useradd -m tester
as() { su tester -c "$*"; }
step "desktop start under Xvfb (fresh profile)"
as "Xvfb :7 -screen 0 1280x800x24 -nolisten tcp >/tmp/xvfb.log 2>&1 &"
sleep 2
as "DISPLAY=:7 NO_AT_BRIDGE=1 ironmx >/tmp/ironmx-desktop.log 2>&1 & echo \$! > /tmp/ironmx.pid"
sleep 12
pid=$(cat /tmp/ironmx.pid)
check kill -0 "$pid"
as "DISPLAY=:7 xwininfo -root -tree" | grep -E '"[^"]+"' | grep -v -E 'has no name|"Xvfb"' | head -15
check bash -c "su tester -c 'DISPLAY=:7 xwininfo -root -tree' | grep -q -i 'IronMX\|Setup'"
echo "--- sockets of the desktop program"; ss -tunap 2>/dev/null | grep -i ironmx || echo "none"
check bash -c "! ss -tunap 2>/dev/null | grep -i ironmx | grep -q -v -E 'LISTEN|UNCONN'"
as "DISPLAY=:7 import -window root /tmp/desktop.png" && cp /tmp/desktop.png /out/desktop-start.png
echo "--- desktop program output"; cat /tmp/ironmx-desktop.log | head -20
kill "$pid" 2>/dev/null; sleep 1
step "headless start"
as "ironmx-headless --version"
check as "ironmx-headless --version | grep -q 'IronMX 0.14.0-alpha.7'"
check as "ironmx-headless --state-dir ~/.IronMX status | grep -q 'Network: offline'"
as "ironmx-headless --state-dir ~/.IronMX status"

step "profile is kept by reinstall, remove and purge"
as "mkdir -p ~/.IronMX && echo keep > ~/.IronMX/profile-marker"
ls -la /home/tester/.IronMX
before=$(cd /home/tester/.IronMX && find . -type f -exec sha256sum {} + | sort)
check apt-get install -y -qq --reinstall "$deb"
check apt-get remove -y -qq ironmx
check test ! -e /usr/bin/ironmx
check test ! -e /usr/bin/ironmx-headless
check apt-get install -y -qq "$deb"
check test -x /usr/bin/ironmx
check apt-get purge -y -qq ironmx
check test ! -e /usr/bin/ironmx
after=$(cd /home/tester/.IronMX && find . -type f -exec sha256sum {} + | sort)
check test "$before" = "$after"
check test -f /home/tester/.IronMX/profile-marker
step "nothing of the package left"
left=$(find /usr /etc /var/lib/dpkg/info -iname '*ironmx*' 2>/dev/null | grep -v '^/pkg/')
echo "${left:-none}"
check test -z "$left"
step "result"
[ $fail -eq 0 ] && echo "ALL CHECKS PASSED" || echo "SOME CHECKS FAILED"
exit $fail
CHECK
tail -1 "$out/verify.log"
exit $status
