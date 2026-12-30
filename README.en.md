# Firefox for OpenHarmony

A port of the Firefox browser (Gecko engine, GTK3 toolkit) to OpenHarmony.
This repository holds **only the porting glue**: patches against upstream
sources, the build scripts, the pinned dependency manifest, the HAP project
shell and the native bridge.  No Firefox source, no dependency source tree and
no build output is stored here — `./build.sh` downloads every pinned upstream
release, cross-compiles the whole stack and produces a signed HAP.

```
./build.sh
hdc install build/dist/Firefox-158.0.hap
```

[中文说明](README.md)

---

## Contents

1. [Screenshots](#screenshots)
2. [Layout](#layout)
3. [Build requirements](#build-requirements)
4. [Quick start](#quick-start)
5. [Dependencies](#dependencies)
6. [Build pipeline](#build-pipeline)
7. [Patches](#patches)
8. [Output](#output)
9. [Troubleshooting](#troubleshooting)
10. [Licensing](#licensing)

---

## Screenshots

All screenshots were taken on a real OpenHarmony device.

### Home page

![Home page](docs/images/homepage.jpeg)

### Menu

![Menu](docs/images/menu.jpeg)

### Settings

![Settings](docs/images/settings.jpeg)

### About

![About](docs/images/about.jpeg)

### Maximized window

![Maximized window](docs/images/maximized.jpeg)

---

## Layout

```
firefox-ohos/
├── build.sh                    one-click entry point
├── deps/
│   ├── manifest.toml           pinned versions, URLs, SHA-256, licences
│   ├── cache/                  downloaded archives (created on demand)
│   └── src/                    extracted sources (created on demand)
├── scripts/
│   ├── env.sh                  toolchain, prefix, cross file, mozconfig
│   ├── fetch-deps.py           download and verify every source archive
│   ├── build-base.sh           18 base libraries
│   ├── build-ffmpeg.sh         decode-only FFmpeg
│   ├── build-gtk3.sh           GTK3 + atk with the OpenHarmony backend
│   ├── build-deps.sh           orchestrates the three layers above
│   ├── build-firefox.sh        Gecko configure / build / package
│   ├── rebuild-libxul.sh       relink libxul.so with the mozglue archive
│   ├── build-hap.sh            collect libraries, package and sign the HAP
│   └── pyfix-inject.sh         sqlite3 shim for mach's virtualenvs
├── native/cross/               meson cross-file templates
├── mozconfig/                  mozconfig template
├── host-include/               std::source_location shim for the NDK libc++
├── host-python/pyext/          _sqlite3 extension for the host Python 3.10
├── openharmony/
│   ├── patches/firefox/        engine patches (applied with -p1)
│   ├── patches/deps/           dependency patches (applied with -p2)
│   └── hap/                    HAP project (ArkTS UI + native bridge)
├── docs/images/                application screenshots
├── licenses/                   licence text of every component
└── build/                      all build output (created on demand)
```

`build/` is the only directory written at build time:

| path | content |
|---|---|
| `build/prefix/<abi>/` | install prefix of the base + GTK3 stack and the engine |
| `build/ffmpeg/<abi>/` | FFmpeg install prefix |
| `build/obj/<abi>/` | out-of-tree build directories for the dependencies |
| `build/cross/` | rendered meson cross file and mozconfig |
| `build/dist/` | the signed HAP |

The Gecko object directory is `deps/src/firefox/objdir-arm64`, as required by
mozconfig (`MOZ_OBJDIR` is relative to `$topsrcdir`).

---

## Build requirements

**Host**: Linux x86_64.  The build was developed and tested on Ubuntu 20.04.

| tool | version | notes |
|---|---|---|
| Python | 3.10 or newer | mach requires 3.10+; the build scripts themselves run on 3.8+ |
| clang / clang++ | 10 | host compiler for Gecko's host tools (`HOST_CC`) |
| gcc / g++ | any recent | host compiler for the dependency stack |
| rustc / cargo | as pinned by `rust-toolchain.toml` in the Firefox tarball | mach installs it automatically |
| node | 16 or newer | mach needs it for the build system |
| meson | 1.3 or newer | glib 2.89 requires it |
| ninja | 1.10 or newer | |
| cmake | 3.20 or newer | |
| autoconf / automake | 2.71 / 1.16 | |
| pkg-config | 0.29 | |
| patch | GNU patch 2.7 | |
| patchelf | 0.14 or newer | |
| llvm tools | `llvm-strip`, `llvm-readelf`, `llvm-nm` | the NDK copies are used |
| java | 8 or newer | only for HAP signing |
| gperf | 3.1 | glib's `gperf`-generated sources |

**OpenHarmony SDK**: the native SDK (NDK) for API 18, plus the command-line
tools for `hvigorw` / `ohpm`.

```
~/tools/openharmony/Sdk/18/native/          NDK (clang, sysroot, llvm tools)
~/tools/toolchain/command-line-tools/       DevEco command-line tools
```

Set `OHOS_SDK`, `TOOL_HOME` and `OHOS_BASE_SDK_HOME` if they live elsewhere;
`scripts/env.sh` also probes `$OHOS_SDK_HOME/18/native` and
`$HOME/tools/openharmony/Sdk/18/native`.

**Host Python caveat**: some distributions ship a Python 3.10 built without
the `_sqlite3` extension, which mach needs.  `host-python/pyext/` contains a
self-contained build of that extension and `scripts/pyfix-inject.sh` wires it
into mach's virtualenvs.  If your Python already has `_sqlite3` the shim is
harmless.

---

## Quick start

```bash
git clone <this repository> firefox-ohos
cd firefox-ohos

# 1. download and verify every pinned source (~1 GB, resumable)
python3 scripts/fetch-deps.py

# 2. everything else: dependencies, engine, HAP
./build.sh --no-fetch

# 3. install
hdc install build/dist/Firefox-158.0.hap
```

`./build.sh` on its own does the download as well.  Useful options:

| option | effect |
|---|---|
| `--fetch-only` | download and verify the sources, then stop |
| `--no-fetch` | skip the download step |
| `--rebuild` | rebuild the dependency stack from scratch |
| `--jobs N` | parallel build jobs (default: `nproc`) |
| `--abi arm64\|x86_64\|both` | target architecture (default `arm64`; `both` builds and packages a dual-ABI HAP) |

The individual stages can be run on their own:

```bash
bash scripts/build-deps.sh base      # 18 base libraries
bash scripts/build-deps.sh ffmpeg    # FFmpeg
bash scripts/build-deps.sh gtk3      # GTK3 + atk
bash scripts/build-deps.sh check     # verify the base stack
bash scripts/build-firefox.sh        # Gecko
bash scripts/build-hap.sh            # package and sign
```

Every stage is idempotent: finished libraries are recorded in
`build/obj/<abi>/.base-stamps/` and skipped on the next run.

The downloader keeps the archives in `deps/cache/`, so a rebuild never
downloads again.  `--verify` re-checks the SHA-256 of everything in the cache
and `--list` prints the manifest.

---

## Dependencies

All versions are pinned in `deps/manifest.toml` together with the download
URL, a fallback mirror and the SHA-256 of the archive.  A mismatch aborts the
build.

### Engine

| component | version | licence |
|---|---|---|
| Firefox (Gecko) | 158.0b5 | MPL-2.0 |

### Base stack — 18 libraries, built in this order

| component | version | licence |
|---|---|---|
| zlib | 1.3.2.1-motley | Zlib |
| libffi | 3.7.1 | MIT |
| expat | 2.8.2 | MIT |
| glib | 2.89.2 | LGPL-2.1-or-later |
| pixman | 0.46.5 | MIT |
| libpng | 1.8.0 (git cd08bc1a) | Libpng-2.0 |
| freetype | 2.14.3 | FTL OR GPL-2.0-or-later |
| fontconfig | 2.18.2 | MIT |
| cairo | 1.18.4 | LGPL-2.1-or-later OR MPL-1.1 |
| fribidi | 1.0.16 | LGPL-2.1-or-later OR GPL-2.0-or-later |
| harfbuzz | 14.2.1 | MIT |
| pango | 1.58.0 | LGPL-2.1-or-later |
| libjpeg-turbo | 3.2.1 | BSD-3-Clause AND IJG |
| libtiff | 4.7.2 | Libtiff |
| gdk-pixbuf | 2.44.7 | LGPL-2.1-or-later |
| graphene | 1.11.1 | MIT |
| libepoxy | 1.5.11 | MIT |
| openssl | 3.4.3 | Apache-2.0 |

### Media, toolkit and build-time subprojects

| component | version | licence | role |
|---|---|---|---|
| FFmpeg | 8.0.1 | LGPL-2.1-or-later | H.264/HEVC/AAC/… decoding |
| GTK3 | 3.24.38 | LGPL-2.1-or-later | toolkit (cairo-gtk3) |
| atk | 2.38.0 | LGPL-2.1-or-later | accessibility |
| pcre2 | 10.46 | BSD-3-Clause | glib subproject |
| pcre2 meson patch | 10.46-1 | BSD-3-Clause | meson build files for pcre2 |
| proxy-libintl | 0.5 | WTFPL | glib / GTK3 subproject |

`gvdb`, glib's other subproject, is already bundled inside the glib tarball
and needs no separate download.

### Bundled at run time

The HAP ships DejaVu Sans / Sans Mono / Sans Bold (`licenses/dejavu-fonts/`,
Bitstream Vera licence) and the zh-CN language pack published by Mozilla
Add-ons (`licenses/langpack-zh-cn/`, MPL-2.0).

---

## Build pipeline

```
fetch-deps.py ──> deps/src/*
                      │
                      ├─ build-base.sh    zlib … openssl   ──> build/prefix/<abi>/
                      ├─ build-ffmpeg.sh  libavcodec …     ──> build/ffmpeg/<abi>/
                      └─ build-gtk3.sh    atk, gtk+-3     ──> build/prefix/<abi>/
                                                                  │
build-firefox.sh ──> deps/src/firefox/objdir-arm64 ───────────────┤
                                                                  │
build-hap.sh ──> openharmony/hap/entry/src/main/cpp/libs/<abi>/ ──┘
             └─> hvigorw assembleHap ──> sign.sh ──> build/dist/Firefox-158.0.hap
```

### Dependency stack

Each library is configured out of tree with the NDK clang and the sysroot, and
installed into a single prefix.  `scripts/build-base.sh` documents the
non-obvious parts of each recipe; the points that matter most:

- **meson subprojects** — glib and GTK3 declare build-time dependencies
  through wrap files.  `build-base.sh` and `build-gtk3.sh` copy the tarballs
  from `deps/src/` into `subprojects/` and pass `--wrap-mode=nodownload`, so
  meson never reaches the network.
- **host code generators** — the glib tools installed into the prefix are
  OpenHarmony binaries and cannot run on the build host.  `build-gtk3.sh`
  replaces them with wrappers that forward to the host tools; they only emit
  architecture-independent C code.
- **zlib** — the motley configure script ignores `--shared` for an unknown
  host, so `libz.so.1` is linked from the archive members.
- **fontconfig** — built with its meson build (2.18 ships one), which
  cross-compiles without the `test/Makefile.in` workaround the autotools
  build needs.  `fc-cache` is not run at install time.
- **OpenSSL** — built with `linux-aarch64` and the cross compiler passed
  through the environment; the generated `.pc` files are rewritten.

### Engine

`build-firefox.sh` applies `openharmony/patches/firefox/series` and runs
`./mach configure`, `./mach build` and `./mach package`.  Two details are
OpenHarmony specific:

- the NDK libc++ has no `<source_location>` header, so a shim is copied into
  `dist/include/` before the build;
- mach's virtualenv needs `_sqlite3`, injected by `pyfix-inject.sh` both from
  `env.sh` and again after `./mach configure` (the first run creates the
  virtualenv).

### libxul relink

`rebuild-libxul.sh` packs `libmozglue.a` from the `mozglue`, `memory`, `mfbt`
and `third_party/fmt` objects, adds it to `STATIC_LIBS` in the two
`backend.mk` files that drive the link, and emits a `-Wl,-u,<symbol>` block
for every weak undefined symbol the archive can satisfy.  Without it those
symbols stay unresolved in the shared object and the first static initialiser
that calls one crashes at address 0.  The script verifies that none remain
before installing.

### HAP

`build-hap.sh` packages both `arm64-v8a` and `x86_64` by default (`-a arm64|x86_64|both`
or `OHOS_ABIS` overrides it; an ABI without engine artifacts is skipped with a warning).
It collects the engine, GTK3 and FFmpeg libraries into
`openharmony/hap/entry/src/main/cpp/libs/<abi>/`, normalises `SONAME` and
`DT_NEEDED` to bare names (the loader deduplicates by load name, so a mix of
`libgtk-3.so` and `libgtk-3.so.0` would load the library twice), strips the
symbol tables, copies the Gecko runtime resources into
`resources/rawfile/firefox-distro/`, and runs `ohpm install` +
`hvigorw assembleHap` + `sign.sh`.

FFmpeg libraries keep their versioned sonames (`libavcodec.so.62`,
`libavutil.so.60`, `libswresample.so.6`) because `FFmpegRuntimeLinker`
`dlopen()`s them by exact name.

---

## Patches

| directory | target | strip level |
|---|---|---|
| `openharmony/patches/firefox/` | Gecko source tree | `-p1` |
| `openharmony/patches/deps/<name>/` | `deps/src/<name>` | `-p2` |

Each directory has a `series` file listing the patches in order.  The
`apply_series` helper in `scripts/env.sh` applies a series idempotently: a
patch that is already applied is reported and skipped, a patch that does not
apply cleanly aborts the build.

The engine patches are grouped by subsystem:

| patch | scope |
|---|---|
| `0001-build-system-ohos-target.patch` | `moz.configure`, `mozbuild`, toolchain headers |
| `0002-security-sandbox-chromium.patch` | Chromium sandbox base, process launch |
| `0003-widget-gtk-ohos-backend.patch` | GDK backend, window and input plumbing |
| `0004-gfx-egl-compositor.patch` | EGL compositor on the native window |
| `0005-audio-ohaudio-backend.patch` | OHAudio playback backend for cubeb |
| `0006-xre-uriloader-docshell.patch` | single-process startup, downloads, pickers |
| `0007-browser-ui-ohos.patch` | browser UI adjustments |
| `0008-ohos-158.0.8-fixes.patch` | phone UI bridge, about-page first-paint fix (JIT RWX), extension popup fixes |

Dependency patches add the OpenHarmony build support to fribidi,
gdk-pixbuf, glib, GTK3, harfbuzz, libffi, libpng and pango.  The GTK3 patch
adds the `gdk/ohos/` backend; `deps/gtk3/0002-ohos-popup-render-x86_64.patch`
fixes XUL popup surface painting and the x86_64 sysroot library path.

---

## Output

```
build/prefix/arm64-v8a/lib/      base stack, GTK3 stack and engine libraries
build/prefix/arm64-v8a/firefox/  Gecko dist tree (omni.ja, defaults, fonts)
build/ffmpeg/arm64-v8a/lib/      FFmpeg libraries
build/dist/Firefox-158.0.hap     signed HAP
```

The HAP is signed with the OpenHarmony public test certificate
(`openharmony application release`), which is what a development device
accepts.  For distribution, replace `openharmony/hap/signature/` and the
keystore path in `openharmony/hap/sign.sh` with your own certificate.

---

## Troubleshooting

**`ModuleNotFoundError: No module named '_sqlite3'`**
mach's Python lacks the extension.  `scripts/pyfix-inject.sh` handles it; if
it still fails, check that `host-python/pyext/_sqlite3.cpython-310-*.so`
matches your Python's ABI and that `~/.mozbuild/srcdirs/*/_virtualenvs/*`
exists.

**`C compiler test failed` while configuring FFmpeg**
`--enable-cross-compile` is missing, or `CC` points at the host compiler.

**meson tries to download a subproject**
`deps/src/pcre2` or `deps/src/proxy-libintl` is missing; run
`python3 scripts/fetch-deps.py`.

**`Directory already configured`**
An old build directory survived.  The build scripts remove it before every
`meson setup`; if you configured one by hand, delete it.

**HAP installs but the page is blank**
The engine libraries were not collected.  Check that
`build/prefix/arm64-v8a/lib/libxul.so` exists and that
`openharmony/hap/entry/src/main/cpp/libs/arm64-v8a/` is populated after
`build-hap.sh`.

**`weak undefined symbol` crash at address 0**
`rebuild-libxul.sh` did not run or its force list was lost.  Delete
`build/obj/arm64-v8a/.ohos-weak-undef-force.list` and rerun it.

---

## Licensing

The porting glue in this repository is MPL-2.0 (see `LICENSE`).  Every
upstream component keeps its own licence; the table above lists the SPDX
identifier of each and `licenses/<component>/` holds the full text.

MPL-2.0 is file-level copyleft, so the patches in
`openharmony/patches/firefox/` are distributed under MPL-2.0 together with the
files they modify.  The dependency patches are under the licence of the
component they patch.

Firefox is a trademark of the Mozilla Foundation.  This project is not
affiliated with or endorsed by Mozilla.
