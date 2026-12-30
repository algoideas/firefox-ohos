# Firefox for OpenHarmony

将 Firefox 浏览器（Gecko 引擎 + GTK3 工具套件）移植到 OpenHarmony。

本仓库**只包含移植胶水层**：针对上游源码的补丁、构建脚本、锁定版本的依赖清单、
HAP 工程骨架和原生桥接层。仓库内不含 Firefox 源码、不含任何依赖的源码树，也不含
构建产物 —— `./build.sh` 会自动下载全部锁定版本的上游发布包，交叉编译整条依赖链，
最终产出已签名的 HAP。

```
./build.sh
hdc install build/dist/Firefox-158.0.hap
```

[English README](README.en.md)

---

## 目录

1. [界面截图](#界面截图)
2. [目录结构](#目录结构)
3. [构建环境要求](#构建环境要求)
4. [快速开始](#快速开始)
5. [依赖清单](#依赖清单)
6. [构建流程](#构建流程)
7. [补丁说明](#补丁说明)
8. [产物](#产物)
9. [常见问题](#常见问题)
10. [开源协议](#开源协议)

---

## 界面截图

以下截图均取自 OpenHarmony 设备实机运行。

### 主页

![主页](docs/images/homepage.jpeg)

### 菜单

![菜单](docs/images/menu.jpeg)

### 设置页

![设置页](docs/images/settings.jpeg)

### 关于界面

![关于界面](docs/images/about.jpeg)

### 最大化界面

![最大化界面](docs/images/maximized.jpeg)

---

## 目录结构

```
firefox-ohos/
├── build.sh                    一键构建入口
├── deps/
│   ├── manifest.toml           锁定的版本、下载地址、SHA-256、协议
│   ├── cache/                  下载的源码包（按需生成）
│   └── src/                    解压后的源码（按需生成）
├── scripts/
│   ├── env.sh                  工具链、安装前缀、cross 文件、mozconfig
│   ├── fetch-deps.py           下载并校验全部源码包
│   ├── build-base.sh           18 个基础库
│   ├── build-ffmpeg.sh         仅解码的 FFmpeg
│   ├── build-gtk3.sh           GTK3 + atk（含 OpenHarmony 后端）
│   ├── build-deps.sh           调度上述三层
│   ├── build-firefox.sh        Gecko configure / build / package
│   ├── rebuild-libxul.sh       将 mozglue 静态库重新链入 libxul.so
│   ├── build-hap.sh            收集库文件、打包并签名 HAP
│   └── pyfix-inject.sh         为 mach 虚拟环境注入 sqlite3 扩展
├── native/cross/               meson cross file 模板
├── mozconfig/                  mozconfig 模板
├── host-include/               NDK libc++ 的 std::source_location 垫片
├── host-python/pyext/          宿主 Python 3.10 的 _sqlite3 扩展
├── openharmony/
│   ├── patches/firefox/        引擎补丁（以 -p1 应用）
│   ├── patches/deps/           依赖补丁（以 -p2 应用）
│   └── hap/                    HAP 工程（ArkTS UI + 原生桥接）
├── docs/images/                应用界面截图
├── licenses/                   每个组件的完整协议文本
└── build/                      全部构建产物（按需生成）
```

构建期只会写入 `build/`：

| 路径 | 内容 |
|---|---|
| `build/prefix/<abi>/` | 基础库、GTK3 栈与引擎的安装前缀 |
| `build/ffmpeg/<abi>/` | FFmpeg 安装前缀 |
| `build/obj/<abi>/` | 依赖库的树外构建目录 |
| `build/cross/` | 渲染后的 meson cross 文件与 mozconfig |
| `build/dist/` | 已签名的 HAP |

Gecko 的目标目录为 `deps/src/firefox/objdir-arm64`（mozconfig 中 `MOZ_OBJDIR`
相对于 `$topsrcdir`），该路径由 `scripts/env.sh` 解析为 `FF_MOZ_OBJDIR` 供其他脚本使用。

---

## 构建环境要求

**宿主机**：Linux x86_64。开发和验证环境为 Ubuntu 20.04。

| 工具 | 版本 | 说明 |
|---|---|---|
| Python | 3.10 及以上 | mach 要求 3.10+；构建脚本本身 3.8+ 即可 |
| clang / clang++ | 10 | Gecko 宿主工具（`HOST_CC`）的编译器 |
| gcc / g++ | 较新版本即可 | 依赖栈的宿主编译器 |
| rustc / cargo | 由 Firefox 源码包内的 `rust-toolchain.toml` 锁定 | mach 会自动安装 |
| node | 16 及以上 | mach 构建系统需要 |
| meson | 1.3 及以上 | glib 2.89 要求 |
| ninja | 1.10 及以上 | |
| cmake | 3.20 及以上 | |
| autoconf / automake | 2.71 / 1.16 | |
| pkg-config | 0.29 | |
| patch | GNU patch 2.7 | |
| patchelf | 0.14 及以上 | |
| llvm 工具 | `llvm-strip`、`llvm-readelf`、`llvm-nm` | 使用 NDK 自带版本 |
| java | 8 及以上 | 仅用于 HAP 签名 |
| gperf | 3.1 | glib 的 gperf 生成源码需要 |

**OpenHarmony SDK**：API 18 的 native SDK（NDK），以及用于 `hvigorw` / `ohpm`
的命令行工具。

```
~/tools/openharmony/Sdk/18/native/          NDK（clang、sysroot、llvm 工具）
~/tools/toolchain/command-line-tools/       DevEco 命令行工具
```

如果安装在其他位置，设置 `OHOS_SDK`、`TOOL_HOME` 和 `OHOS_BASE_SDK_HOME`；
`scripts/env.sh` 也会自动探测 `$OHOS_SDK_HOME/18/native` 与
`$HOME/tools/openharmony/Sdk/18/native`。

**宿主 Python 说明**：部分发行版的 Python 3.10 编译时未包含 `_sqlite3` 扩展，
而 mach 需要它。`host-python/pyext/` 提供了该扩展的独立构建产物，
`scripts/pyfix-inject.sh` 会将其接入 mach 的虚拟环境；如果系统 Python 已自带
`_sqlite3`，该垫片不会产生副作用。

---

## 快速开始

```bash
git clone <本仓库> firefox-ohos
cd firefox-ohos

# 1. 下载并校验全部锁定版本的源码（约 1 GB，支持断点续传）
python3 scripts/fetch-deps.py

# 2. 其余全部工作：依赖库、引擎、HAP
./build.sh --no-fetch

# 3. 安装
hdc install build/dist/Firefox-158.0.hap
```

直接执行 `./build.sh` 会连下载一起完成。可用选项：

| 选项 | 作用 |
|---|---|
| `--fetch-only` | 只下载并校验源码，然后退出 |
| `--no-fetch` | 跳过下载步骤 |
| `--rebuild` | 从头重新编译依赖栈 |
| `--jobs N` | 并行任务数（默认 `nproc`） |
| `--abi arm64\|x86_64\|both` | 目标架构（默认 `arm64`；`both` 同时构建并打包双架构 HAP） |

也可以单独执行某一层：

```bash
bash scripts/build-deps.sh base      # 18 个基础库
bash scripts/build-deps.sh ffmpeg    # FFmpeg
bash scripts/build-deps.sh gtk3      # GTK3 + atk
bash scripts/build-deps.sh check     # 校验基础栈
bash scripts/build-firefox.sh        # Gecko 引擎
bash scripts/build-hap.sh            # 打包并签名
```

每一层都是幂等的：已完成的库记录在 `build/obj/<abi>/.base-stamps/`，下次自动跳过。

下载器把源码包保存在 `deps/cache/`，重复构建不会再次下载；`--verify` 重新校验
缓存中所有文件的 SHA-256，`--list` 打印清单。

---

## 依赖清单

所有版本都锁定在 `deps/manifest.toml` 中，同时记录下载地址、备用镜像和压缩包的
SHA-256；校验失败会直接中断构建。

### 引擎

| 组件 | 版本 | 协议 |
|---|---|---|
| Firefox (Gecko) | 158.0b5 | MPL-2.0 |

### 基础栈 —— 18 个库，按构建顺序排列

| 组件 | 版本 | 协议 |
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

### 媒体、工具套件与构建期子项目

| 组件 | 版本 | 协议 | 用途 |
|---|---|---|---|
| FFmpeg | 8.0.1 | LGPL-2.1-or-later | H.264/HEVC/AAC 等解码 |
| GTK3 | 3.24.38 | LGPL-2.1-or-later | 工具套件（cairo-gtk3） |
| atk | 2.38.0 | LGPL-2.1-or-later | 无障碍支持 |
| pcre2 | 10.46 | BSD-3-Clause | glib 子项目 |
| pcre2 meson patch | 10.46-1 | BSD-3-Clause | 为 pcre2 提供 meson 构建文件 |
| proxy-libintl | 0.5 | WTFPL | glib / GTK3 子项目 |

`gvdb` 是 glib 的另一个子项目，已随 glib 源码包一起提供，无需单独下载。

### 随 HAP 一起分发的资源

HAP 内置 DejaVu Sans / Sans Mono / Sans Bold 三款字体（Bitstream Vera 协议，
见 `licenses/dejavu-fonts/`），以及 Mozilla Add-ons 发布的简体中文语言包
（MPL-2.0，见 `licenses/langpack-zh-cn/`）。

---

## 构建流程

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

### 依赖栈

每个库都用 NDK clang + sysroot 在树外配置，安装到同一个前缀。
`scripts/build-base.sh` 中记录了各个 recipe 中不显然的部分，要点如下：

- **meson 子项目** —— glib 和 GTK3 通过 wrap 文件声明构建期依赖。
  `build-base.sh` 与 `build-gtk3.sh` 会把 `deps/src/` 下的源码包复制到
  `subprojects/`，并统一传 `--wrap-mode=nodownload`，meson 全程不访问网络。
- **宿主代码生成器** —— 安装到前缀里的 glib 工具是 OpenHarmony 可执行文件，
  无法在宿主机运行。`build-gtk3.sh` 把它们替换为转发到同名宿主工具的包装脚本；
  这些工具只产出与架构无关的 C 代码。
- **zlib** —— motley 版 configure 对未知 host 会忽略 `--shared`（`SHAREDLIB`
  为空，只产出 `libz.a`），因此 `libz.so.1` 由归档成员直接链接生成。
- **fontconfig** —— 使用 meson 构建（2.18 已自带），交叉编译无需 autotools
  所需的本地生成 `test/Makefile.in`；安装时不执行 `fc-cache`。
- **OpenSSL** —— 以 `linux-aarch64` 为目标，交叉编译器通过环境变量传入；
  自动生成的 `.pc` 文件被重写为指向实际安装前缀。

### 引擎

`build-firefox.sh` 先应用 `openharmony/patches/firefox/series`，再依次执行
`./mach configure`、`./mach build`、`./mach package`。两处与 OpenHarmony 相关：

- NDK 的 libc++ 不自带 `<source_location>` 头文件，构建前把垫片复制到
  `dist/include/`（该目录始终在 include 路径上）；
- mach 的虚拟环境需要 `_sqlite3`，由 `pyfix-inject.sh` 在 `env.sh` 中以及
  `./mach configure` 之后各注入一次（第一次运行才会创建虚拟环境）。

### libxul 重新链接

`rebuild-libxul.sh` 把 `mozglue`、`memory`、`mfbt`、`third_party/fmt` 的目标文件
打包成 `libmozglue.a`，加入两个 `backend.mk`（分别驱动 `libxul_s.a` 和
`libxul.so` 的链接）的 `STATIC_LIBS`，并为归档能提供的每一个弱未定义符号
生成 `-Wl,-u,<symbol>`。缺了这一步，这些符号在共享对象里保持未解析，第一个调用它
的静态初始化器会在地址 0 处崩溃。脚本会在安装前验证这些符号已全部解析。

### HAP

`build-hap.sh` 默认同时打包 `arm64-v8a` 与 `x86_64`（可用 `-a arm64|x86_64|both`
或 `OHOS_ABIS` 覆盖，缺失引擎产物的 ABI 会自动跳过），把引擎、GTK3 和 FFmpeg 的库收集到
`openharmony/hap/entry/src/main/cpp/libs/<abi>/`，将 `SONAME` 与 `DT_NEEDED`
规范化为裸名（加载器按加载名去重，`libgtk-3.so` 与 `libgtk-3.so.0` 混用会重复
加载并拆散 GDK 单例），剥离符号表，把 Gecko 运行期资源复制到
`resources/rawfile/firefox-distro/`，最后执行 `ohpm install` +
`hvigorw assembleHap` + `sign.sh`。

FFmpeg 的库保留带版本的 soname（`libavcodec.so.62`、`libavutil.so.60`、
`libswresample.so.6`），因为 `FFmpegRuntimeLinker` 按精确名字 `dlopen()` 它们。

---

## 补丁说明

| 目录 | 作用对象 | strip 级别 |
|---|---|---|
| `openharmony/patches/firefox/` | Gecko 源码树 | `-p1` |
| `openharmony/patches/deps/<name>/` | `deps/src/<name>` | `-p2` |

每个目录内的 `series` 文件按顺序列出补丁。`scripts/env.sh` 中的 `apply_series`
幂等地应用整组补丁：已应用的补丁会被识别并跳过，无法干净应用的补丁会中断构建。

引擎补丁按子系统划分：

| 补丁 | 范围 |
|---|---|
| `0001-build-system-ohos-target.patch` | `moz.configure`、`mozbuild`、工具链头文件 |
| `0002-security-sandbox-chromium.patch` | Chromium 沙箱基础、进程启动 |
| `0003-widget-gtk-ohos-backend.patch` | GDK 后端、窗口与输入通路 |
| `0004-gfx-egl-compositor.patch` | 基于原生窗口的 EGL 合成器 |
| `0005-audio-ohaudio-backend.patch` | cubeb 的 OHAudio 播放后端 |
| `0006-xre-uriloader-docshell.patch` | 单进程启动、下载、文件选择器 |
| `0007-browser-ui-ohos.patch` | 浏览器界面适配 |
| `0008-ohos-158.0.8-fixes.patch` | 手机形态桥接、about 页首帧优化（JIT RWX）、扩展安装弹层修复 |

依赖补丁为 fribidi、gdk-pixbuf、glib、GTK3、harfbuzz、libffi、libpng、pango
添加 OpenHarmony 构建支持。其中 GTK3 补丁新增 `gdk/ohos/` 后端；
`deps/gtk3/0002-ohos-popup-render-x86_64.patch` 修复 XUL popup 表面绘制并支持
x86_64 sysroot 库路径。

---

## 产物

```
build/prefix/arm64-v8a/lib/      基础栈、GTK3 栈与引擎的库
build/prefix/arm64-v8a/firefox/  Gecko dist 目录树（omni.ja、defaults、字体）
build/ffmpeg/arm64-v8a/lib/      FFmpeg 库
build/dist/Firefox-158.0.hap     已签名的 HAP
```

HAP 使用 OpenHarmony 公开测试证书（`openharmony application release`）签名，
开发设备可直接安装。对外分发时请替换 `openharmony/hap/signature/` 以及
`openharmony/hap/sign.sh` 中的密钥库路径为你自己的证书。

---

## 常见问题

**`ModuleNotFoundError: No module named '_sqlite3'`**
mach 使用的 Python 缺少该扩展。`scripts/pyfix-inject.sh` 会处理；如果仍然失败，
确认 `host-python/pyext/_sqlite3.cpython-310-*.so` 与你的 Python ABI 一致，
并且 `~/.mozbuild/srcdirs/*/_virtualenvs/*` 已存在。

**配置 FFmpeg 时出现 `C compiler test failed`**
缺少 `--enable-cross-compile`，或 `CC` 指向了宿主编译器。

**meson 尝试下载子项目**
`deps/src/pcre2` 或 `deps/src/proxy-libintl` 缺失，先执行
`python3 scripts/fetch-deps.py`。

**`Directory already configured`**
残留了旧的构建目录。构建脚本在每次 `meson setup` 前都会删除它；如果是手工配置的，
请自行删除。

**HAP 能安装但页面空白**
引擎库没有被收集。检查 `build/prefix/arm64-v8a/lib/libxul.so` 是否存在，以及
`openharmony/hap/entry/src/main/cpp/libs/arm64-v8a/` 在 `build-hap.sh` 之后是否
有内容。

**`weak undefined symbol` 在地址 0 处崩溃**
`rebuild-libxul.sh` 没有执行，或它的强制链接列表丢失。删除
`build/obj/arm64-v8a/.ohos-weak-undef-force.list` 后重新执行。

---

## 开源协议

本仓库的移植胶水层使用 MPL-2.0（见 `LICENSE`）。所有上游组件保留各自的协议：
上表给出了每个组件的 SPDX 标识，完整文本位于 `licenses/<组件>/`。

MPL-2.0 是文件级 copyleft，因此 `openharmony/patches/firefox/` 中的补丁与其所修改
的文件一并以 MPL-2.0 分发；依赖补丁遵循其对应组件的协议。

Firefox 是 Mozilla Foundation 的商标。本项目与 Mozilla 无隶属关系，也未获其背书。
