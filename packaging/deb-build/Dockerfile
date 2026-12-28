# Clean Debian/Ubuntu build environment for Iron Gate Labs .deb releases.
# BASE is an official image pinned by digest (see targets.conf). Build
# dependencies come from the package's own debian/control, from the
# distribution's archive. BACKPORTS, when set, adds that official backports
# suite pinned for cmake only (a build tool; no runtime library comes from it).
ARG BASE
FROM ${BASE}
ARG BACKPORTS=""
ARG BUILD_UID=1000
ARG BUILD_GID=1000
ENV DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8
COPY control /tmp/control
RUN set -e; \
    if [ -n "$BACKPORTS" ]; then \
        echo "deb http://deb.debian.org/debian $BACKPORTS main" > /etc/apt/sources.list.d/backports.list; \
        printf 'Package: cmake cmake-data\nPin: release n=%s\nPin-Priority: 500\n' "$BACKPORTS" > /etc/apt/preferences.d/cmake-backports; \
    fi; \
    apt-get update; \
    apt-get install -y --no-install-recommends build-essential dpkg-dev debhelper devscripts equivs fakeroot lintian ca-certificates; \
    cd /tmp && mk-build-deps -i -r -t "apt-get -y --no-install-recommends" /tmp/control; \
    rm -rf /var/lib/apt/lists/* /tmp/*.deb /tmp/*.buildinfo /tmp/*.changes
RUN set -e; \
    if getent passwd "$BUILD_UID" >/dev/null; then userdel -r "$(getent passwd "$BUILD_UID" | cut -d: -f1)" 2>/dev/null || true; fi; \
    getent group "$BUILD_GID" >/dev/null || groupadd -g "$BUILD_GID" builder; \
    useradd -u "$BUILD_UID" -g "$BUILD_GID" -M -d /srv/build builder; \
    mkdir -p /srv/build && chown "$BUILD_UID:$BUILD_GID" /srv/build
USER builder
WORKDIR /srv/build
