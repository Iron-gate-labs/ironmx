# Building the IronMX Debian and Ubuntu packages

The packages on the release page are built with these scripts, from the release's source archive and
`packaging/debian/`. Each build runs in a container made from an official Debian or Ubuntu image, pinned by
digest, against that distribution's own libraries, with no network.

You need Docker. Nothing else is installed on your computer.

## Which package for which system

| Package built on | Use it on |
|---|---|
| Debian 12 | Debian 12 and Ubuntu 24.04 LTS (tested). Linux Mint 22 and LMDE 6 are expected to work, not tested. |
| Debian 13 | Debian 13 (tested). LMDE 7 is expected to work, not tested. |
| Ubuntu 26.04 | Ubuntu 26.04 LTS (tested). |

Ubuntu 24.04's own libraries provide what the Debian 12 package needs, so one package serves both. The other
systems ship different versions of the miniupnpc library, so they each need their own package. Ubuntu 22.04 and
Linux Mint 21 are not supported: they have wxWidgets 3.0, and IronMX needs 3.2.

## Build

The packaging was added after the `v0.14.0-alpha.7` tag, so it is not inside that release's source archive.
Use a checkout of this repository for the scripts and `packaging/debian/`, and the release's source archive as
the source:

```sh
git clone https://github.com/Iron-gate-labs/ironmx.git && cd ironmx
packaging/deb-build/build-deb.sh debian12 ../ironmx-0.14.0-alpha.7-source.tar.gz packaging/debian ../out/debian12
```

The release also publishes `ironmx-0.14.0-alpha.7-debian-source.tar`. It contains the exact Debian source
packages (`.dsc`, `.debian.tar.xz` and `.orig.tar.gz`) for each published package. `dpkg-source -x` unpacks any
of them into a tree that `dpkg-buildpackage` builds.

Targets are listed in `targets.conf`: `debian12`, `debian13`, `ubuntu24.04` and `ubuntu26.04`. Building each
target is optional; the release uses the Debian 12 package for Ubuntu 24.04.

`build-deb.sh` runs these steps:
1. It uses the source archive byte for byte as `ironmx_<version>.orig.tar.gz` and adds `packaging/debian` as
   `debian/`.
2. It adds a changelog entry for the target, dated one minute after the base entry. The build is reproducible:
   the same inputs give byte-identical packages.
3. It installs the build dependencies from `debian/control` out of the distribution's archive. Debian 12 takes
   CMake, a build tool only, from Debian's own `bookworm-backports`.
4. It runs `dpkg-buildpackage` with no network as an unprivileged user, including the test suite.
5. It runs the port-mapping test a second time, which needs a private network namespace. This run still has no
   network and the same user; only Docker's seccomp, AppArmor and `/proc` restrictions are relaxed.
6. It runs `lintian` and writes the build log, the list of packages in the build environment and `SHA256SUMS`.

## Check a package

```sh
packaging/deb-build/verify-deb.sh debian12 ../out/debian12/ironmx_*_amd64.deb ../out/verify-debian12
packaging/deb-build/verify-deb.sh debian12 ../out/debian12/ironmx_*_amd64.deb ../out/verify-ubuntu24.04 ubuntu24.04
```

`verify-deb.sh` installs the package with apt in a fresh container of the target (the fourth argument checks it
on another target). It then checks:
- the files, the man pages and the desktop entry;
- the desktop's first start under Xvfb: the Setup Wizard opens, and no network connection is made;
- the headless program;
- that `~/.IronMX` is unchanged after reinstall, remove and purge, and that nothing of the package is left.

It writes `verify.log` and a screenshot of the desktop start.
