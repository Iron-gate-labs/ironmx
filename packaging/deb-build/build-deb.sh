#!/usr/bin/env bash
# Build a Debian/Ubuntu package in a clean, pinned container, offline.
#
#   build-deb.sh TARGET ORIG_TARBALL DEBIAN_DIR OUTPUT_DIR
#
# TARGET is a line of targets.conf. ORIG_TARBALL is the published source
# archive, used byte for byte as the .orig.tar.gz. DEBIAN_DIR is the packaging
# (packaging/debian). The package version gets the target's suffix in a
# changelog entry dated like the base entry (reproducible SOURCE_DATE_EPOCH).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 4 ] || { sed -n '2,10p' "$0"; exit 2; }
target=$1; orig=$(realpath "$2"); debdir=$(realpath "$3"); out=$(realpath -m "$4")
[ -e "$out" ] && { echo "Output folder exists: $out" >&2; exit 2; }

read -r _ base suite backports suffix < <(awk -v t="$target" '$1==t' "$here/targets.conf")
[ -n "${base:-}" ] || { echo "Unknown target $target" >&2; exit 2; }
[ "$backports" = "-" ] && backports=""

src=$(sed -n '1s/^\([^ ]*\) .*/\1/p' "$debdir/changelog")
basever=$(sed -n '1s/^[^ ]* (\([^)]*\)).*/\1/p' "$debdir/changelog")
upver=${basever%-*}
version="${basever}${suffix}"
trailer=$(grep -m1 '^ -- ' "$debdir/changelog")
basedate=${trailer##*>  }
# The target entry is dated one minute after the base entry: deterministic, and newer.
trailer="${trailer%>  *}>  $(date -u -R -d "@$(( $(date -u -d "$basedate" +%s) + 60 ))")"

work=$(mktemp -d "$HOME/.cache/irongate-deb-build.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/ctx" "$work/build"
cp "$debdir/control" "$work/ctx/control"
cp "$orig" "$work/build/${src}_${upver}.orig.tar.gz"
tar -xzf "$orig" -C "$work/build"
tree=$(cd "$work/build" && find . -mindepth 1 -maxdepth 1 -type d -printf "%f\n")
[ "$(printf "%s\n" "$tree" | wc -l)" -eq 1 ] || { echo "Archive must hold one top folder" >&2; exit 1; }
mv "$work/build/$tree" "$work/build/$src-$upver"
cp -r "$debdir" "$work/build/$src-$upver/debian"
{
    printf '%s (%s) %s; urgency=medium\n\n  * Build for %s.\n\n%s\n\n' "$src" "$version" "$suite" "$suite" "$trailer"
    cat "$debdir/changelog"
} > "$work/build/$src-$upver/debian/changelog"

image="irongate-deb-build:$src-$target"
docker build -q -t "$image" --build-arg BASE="$base" --build-arg BACKPORTS="$backports" \
    --build-arg BUILD_UID="$(id -u)" --build-arg BUILD_GID="$(id -g)" -f "$here/Dockerfile" "$work/ctx" >/dev/null 2>"$work/docker-build.err" \
    || { cat "$work/docker-build.err" >&2; exit 1; }

set +e
docker run --rm --network none -v "$work/build:/srv/build" "$image" \
    sh -c "cd $src-$upver && dpkg-buildpackage -us -uc -sa" > "$work/build.log" 2>&1
status=$?
set -e
mkdir -p "$out"
cp "$work/build.log" "$out/build.log"
if [ $status -eq 0 ]; then
    # Tests that need a private user and network namespace skip (status 77) under
    # Docker's default seccomp profile. Run them again on the same build tree, still
    # with no network and as the unprivileged user, with only seccomp, AppArmor and the
    # /proc masks relaxed (the test mounts its own /proc in a new namespace).
    docker run --rm --network none --security-opt seccomp=unconfined --security-opt apparmor=unconfined --security-opt systempaths=unconfined \
        -v "$work/build:/srv/build" "$image" \
        sh -c "cd $src-$upver/obj-* && ctest --output-on-failure -R 'port-mapping-router'" > "$work/namespace-tests.log" 2>&1 || status=$?
    cp "$work/namespace-tests.log" "$out/namespace-tests.log"
    grep -q "Skipped" "$work/namespace-tests.log" && { echo "port-mapping-router still skipped" >&2; status=1; }
fi
if [ $status -ne 0 ]; then
    tail -40 "$work/build.log" >&2
    echo "Build failed for $target (status $status); log in $out/build.log" >&2
    exit 1
fi
docker run --rm --network none -v "$work/build:/srv/build" "$image" \
    sh -c "lintian --info --display-info --pedantic ./*.changes" > "$out/lintian.log" 2>&1 || true
(cd "$work/build" && cp ./*.deb ./*.dsc ./*.debian.tar.* ./*.orig.tar.gz ./*.buildinfo ./*.changes "$out/")
docker run --rm --network none "$image" dpkg-query -W -f '${Package} ${Version}\n' > "$out/build-environment-packages.txt"
{
    echo "target: $target ($suite)"
    echo "base image: $base"
    echo "backports: ${backports:-none} (cmake only)"
    echo "image id: $(docker image inspect "$image" --format '{{.Id}}')"
    echo "version: $version"
} > "$out/build-environment.txt"
(cd "$out" && sha256sum ./*.deb | sed 's| \./| |' > SHA256SUMS)
echo "Built $target: $(cd "$out" && ls ./*.deb | tr '\n' ' ')"
