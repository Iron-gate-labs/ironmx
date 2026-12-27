# IronMX 0.14.0-alpha.7

Linux alpha. A new profile starts offline. IronMX connects when you press Connect or choose
"Connect to the WinMX Peer Network now" at the end of the Setup Wizard, or at start if you turn that on.
The release notes on the download page say what is new, tested and missing.

## Build and launch

Install a C++17 compiler, CMake 3.27 or newer, SQLite, OpenSSL 3.0 or newer,
standalone Asio, libcurl, miniupnpc, and wxWidgets 3.2 or newer (wxGTK 3 on Linux; the Arch package
requires 3.4).

```sh
cmake --fresh -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/ironmx
```

Settings are in `~/.IronMX`. A new profile opens the Setup Wizard. An existing
one does not. `--profile-dir FOLDER` uses another profile.

## Arch Linux and CachyOS

```sh
sudo pacman -S --needed base-devel cmake asio sqlite openssl curl miniupnpc ca-certificates wxwidgets-gtk3 wxwidgets-common python
pkgwork=$(mktemp -d)
cp packaging/arch/PKGBUILD "$pkgwork/"
# From a Git checkout of the repository:
git archive --format=tar.gz --prefix=ironmx-0.14.0alpha7/ \
    -o "$pkgwork/ironmx-0.14.0alpha7.tar.gz" HEAD
# Or, from the released source archive: cp ironmx-0.14.0-alpha.7-source.tar.gz "$pkgwork/ironmx-0.14.0alpha7.tar.gz"
(cd "$pkgwork" && makepkg)
sudo pacman -U "$pkgwork"/ironmx-0.14.0alpha7-*-x86_64.pkg.tar.zst
```

`sudo pacman -R ironmx` removes the package and leaves `~/.IronMX`.

## Other installs

```sh
cmake --install build --prefix "$HOME/.local"
cpack --config build/CPackConfig.cmake
```

`cpack` makes a portable archive. It needs the same library versions as the
system it was built on. `ldd ./bin/ironmx` shows what is missing. To remove a
CMake install, delete the files listed in `build/install_manifest.txt`.

## Safety

- The networks offer no real privacy: OpenNap is not encrypted, and WinMX's old scrambling is not modern
  encryption. Other users and the servers can read what you search for, write and send, and see your network
  address.
- IronMX asks your router to open a port only if you choose that. It removes its
  own entry when you close it, and changes no other.
- Stop Everything on the Networks page, or Ctrl+Shift+X, ends all network activity at once.
- The primary connection is experimental and off until you choose it. Other primary users then see your
  address, and their searches pass through your computer. IronMX asks each time.
- Nothing is shared until you add a folder and turn sharing on.
- A WinMX hash is a sampled checksum. It cannot prove what a file contains.
