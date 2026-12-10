<div align="center">

# Android Easy Hook

**Declarative Native / ART Hook Engine & Ed25519-Signed Hot-Patch Framework for Android 11–16 (`arm64-v8a`)**

Zero `app_process64` / Zygote Intrusion · No APK Repackaging · Signed Hot-Patch Updates Without Flashing ROM

**English** | [简体中文](README.md)

[![Android 11-16](https://img.shields.io/badge/Android-11%20~%2016-3DDC84?logo=android&logoColor=white)](docs/build.md)
[![ABI arm64-v8a](https://img.shields.io/badge/ABI-arm64--v8a-2563EB)](docs/build.md)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)](docs/architecture.md)
[![CMake 3.28+](https://img.shields.io/badge/CMake-3.28%2B-064F8C?logo=cmake&logoColor=white)](docs/build.md)
[![Injection](https://img.shields.io/badge/Injection-wrap.%3Cpkg%3E%20%2B%20LD__PRELOAD-10B981)](docs/hotpatch-framework.md)
[![HotPatch ABI](https://img.shields.io/badge/HotPatch%20ABI-v2-7C3AED)](docs/hotpatch-framework.md)
[![License: LGPL-3.0](https://img.shields.io/badge/License-LGPL--3.0-blue.svg)](LICENSE)

</div>

---

## Why Android Easy Hook?

Traditional Android ROM and system-level hooking approaches suffer from three major pain points:

1. **Risky `app_process64` / Zygote patching**: A single crash can take down every app process or cause bootloops, and modifying system binaries triggers vendor integrity checks.
2. **Heavy boilerplate**: Writing symbol resolution, ELF `load_bias` arithmetic, delayed `dlopen` watchers, LSPlant initialization, and cross-version DEX finders repeatedly is error-prone and tedious.
3. **Rebuild-and-reflash cycle on every app update**: Whenever a target app updates and shifts obfuscated offsets, rebuilding and reflashing the system partition is slow and fragile.

**Android Easy Hook eliminates mandatory Zygote / `app_process64` patching** with two composable layers:

- **Declarative Hook Engine (Core)**: Drop a single `.cpp` file into `user/`, declare *what* to hook and *how* to replace it, and let the engine handle symbol lookup, base offset translation, byte-pattern scanning, delayed `dlopen` re-attachment, and process filtering automatically.
- **Unified Hot-Patch Framework (`white-hook-framework` v2)**: Uses Android's native `wrap.<pkg>` + `LD_PRELOAD` mechanism for **per-process, on-demand injection**. Install the base runtime once, then iterate on Java/Native patches by importing **Ed25519-signed ZIP patch bundles** — complete with rootless manager IPC and a crash safe-mode circuit breaker.

---

## Architecture & Safe Injection Flow

```mermaid
flowchart LR
    UI["Manager App (Rootless)<br/>Import ID / Patch ZIP / Toggle Modules"]
    DAEMON["white_hookd Daemon<br/>127.0.0.1:47921 Kernel UID Auth"]
    VERIFY["Security Verification<br/>Ed25519 Signature + SHA-256 Integrity"]
    STAGE["SELinux Read-Only Mirror<br/>/mnt/eh_lib (system_lib_file)"]
    WRAP["Targeted Injection<br/>setprop wrap.&lt;pkg&gt; LD_PRELOAD=libwhite_hook.so"]
    APP["Target Process Only<br/>Dobby + LSPlant + Safe-Mode Breaker"]

    UI -->|Loopback IPC| DAEMON
    DAEMON --> VERIFY
    VERIFY --> STAGE
    VERIFY --> WRAP
    WRAP -->|Stock app_process64 untouched| APP
    STAGE -.->|Load target plan & DEX/SO| APP
```

### Injection Comparison

| Dimension | Legacy: Patching `app_process64` `DT_NEEDED` (Deprecated) | Recommended: `wrap.<pkg>` + `LD_PRELOAD` |
| --- | --- | --- |
| Stock `app_process64` | Requires `patchelf` ELF modification | **100% untouched stock binary** |
| Blast radius | Injected into Zygote & every app process | **Only explicitly configured target processes** |
| Crash isolation | Can break boot or destabilize the whole system | Per-process isolation + **auto safe-mode breaker (3 crashes in 30s)** |
| Target app updates | Requires APK repackaging or ROM reflash | **Zero APK modification**, cross-version DEX anchors & byte patterns |
| SELinux Enforcing | Frequent Zygote domain denials | Clean `/mnt/eh_lib` (`system_lib_file`) staging under Enforcing mode |
| Patch iteration | Rebuild `.so` and reflash ROM partition | Import signed ZIP hot-patch bundle and restart the target app |

> See [Unified Hot-Patch Framework & Safe Injection Spec](docs/hotpatch-framework.md) for protocol and security details.

---

## Feature Matrix

### 1. Core Hook Engine

| Feature | Status | Details |
| --- | :---: | --- |
| Hook native functions by symbol | ✅ | Resolves both exported symbols and non-exported `.symtab` internal symbols |
| Hook by module + offset | ✅ | Automatic `load_bias` translation with segment bounds validation (paste IDA VA directly) |
| Hook by byte pattern | ✅ | Supports `??` wildcards, restricted to executable segments, rejects ambiguous multi-hits |
| Delayed library load watcher | ✅ | Hooks `android_dlopen_ext` to attach pending hooks as soon as the target `.so` loads |
| Dynamic runtime hooking | ✅ | `easy::HookFunction` / `easy::UnhookFunction` for arbitrary runtime addresses |
| Process allowlist filtering | ✅ | `EASY_HOOK_ONLY_IN` supporting `pkg:subprocess` prefix matching |
| ART (Java method / ctor) hook | ✅ | Statically embeds LSPlant (hidden symbols) for instance, static, and constructor hooks |
| `.gnu_debugdata` symbol parsing | ✅ | Built-in XZ decompressor to resolve stripped `libart.so` symbols with zero external libs |
| Coexistence with LSPosed | ✅ | `-Wl,--exclude-libs,ALL` hides internal symbols with isolated stub naming |
| JNI `RegisterNatives` hooking | 🚧 | Planned |
| Non-`arm64-v8a` ABIs | ❌ | Currently focused on 64-bit ARM devices |

### 2. Unified Hot-Patch Framework (`white-hook-framework` v2)

| Feature | Status | Details |
| --- | :---: | --- |
| Zero-Zygote targeted injection | ✅ | `white_hookd` configures `wrap.<pkg>` dynamically without touching `app_process64` |
| Ed25519-signed hot-patch ZIPs | ✅ | Supports Java DEX patches, Native `.so` patches, multi-process apps, and `native_helper` |
| Cross-version DEX anchor finder | ✅ | `WhiteHookBridge` v2 locates obfuscated classes/methods by string & call-graph anchors |
| Native Patch ABI v2 | ✅ | Exposes `find_symbol`, `find_module_base`, `find_pattern`, and delayed hooks to patch `.so`s |
| Pure native binary fast-path | ✅ | Skips ART initialization wait for pure native system binaries |
| Crash safe-mode circuit breaker | ✅ | Automatically bypasses hot-patches after 3 consecutive crashes within 30 seconds |
| Rootless local UID-authenticated IPC | ✅ | `127.0.0.1:47921` verifies peer UID via `/proc/net/tcp` for trusted manager control |

---

## Quick Start

### Option 1: Write a Declarative Native Hook

1. Create a `user/` directory in the repository root and add any `.cpp` file (no `CMakeLists.txt` edits required):

```cpp
#include "easy_hook/easy_hook.hpp"

EASY_HOOK_ONLY_IN("com.example.target");

EASY_HOOK_SYMBOL(MyAtoi, "libc.so", "atoi", int, const char* text) {
    EASY_LOG("atoi(%s)", text != nullptr ? text : "<null>");
    return EASY_ORIGINAL(text);
}
```

2. Build with one command (Windows + WSL + Android NDK r29):

```powershell
.\scripts\build-android.ps1
```

3. Deploy safely (zero `app_process64` edits): copy the stripped `.so` to `/system_ext/lib64/` and load it into the target package via:

```bash
setprop wrap.<target.package> LD_PRELOAD=/system_ext/lib64/libeasyhook.so
```

### Option 2: Build the Unified Hot-Patch Base (`white-hook-framework` v2)

```bash
cmake -G Ninja -S . -B build-white-framework \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=/opt/android-ndk-r29/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-30 \
  -DANDROID_STL=c++_static \
  -DEASY_HOOK_BUILD_WHITE_FRAMEWORK=ON

cmake --build build-white-framework --target white_hookd white_hook --parallel
```

Outputs `white_hookd` (daemon) and `libwhite_hook.so` (runtime depending only on stock `libc`/`libdl`/`liblog`/`libm`/`libz`). Package and sign hot-patch bundles with:

```bash
python3 tools/pack_white_patch.py --patch-dir <patch-dir> --key <private-key.pem> --out <output.zip>
```

---

## Documentation

| Document | Topic |
| --- | --- |
| [Hot-Patch Framework & Safe Injection](docs/hotpatch-framework.md) | Zero-Zygote spec, `white_hookd`, patch bundle format, ABI v2, safe-mode breaker |
| [Build & Deployment](docs/build.md) | Toolchain setup, CMake flags, ROM deployment, verification checklist |
| [Native Hooking Guide](docs/hooking.md) | Symbol / offset / byte-pattern locators, process filters, delayed loading |
| [ART (Java Method) Hooking](docs/art-hook.md) | LSPlant-based method & constructor hooks and coexistence guidelines |
| [Plugins & Menuconfig](docs/plugins.md) | `user/` vs `plugins/`, `plugins.config`, interactive selector |
| [Built-in Plugins](docs/builtin-plugins.md) | Unified hot-patch runtime and device/ROM fix plugins |
| [Logging & Troubleshooting](docs/troubleshooting.md) | Log tags, install state codes, safe-mode diagnostics |
| [Architecture](docs/architecture.md) | Repository layout and core design principles |

---

## Open-Source Dependencies & License

Native inline hooking is powered by [Dobby](https://github.com/jmpews/Dobby) and ART method hooking by [LSPlant](https://github.com/LSPosed/LSPlant).

| Project | Purpose | License |
| --- | --- | --- |
| [Dobby](https://github.com/jmpews/Dobby) | Native inline hook & symbol resolution | Apache-2.0 |
| [LSPlant](https://github.com/LSPosed/LSPlant) | ART Java method & constructor hook engine | LGPL-3.0 |
| [DexBuilder](https://github.com/LSPosed/DexBuilder) | Runtime stub DEX generation for LSPlant | LGPL-3.0 |
| [parallel-hashmap](https://github.com/greg7mdp/parallel-hashmap) | Hash container for DexBuilder | Apache-2.0 |

This project is licensed under the [GNU Lesser General Public License v3.0 (LGPL-3.0)](LICENSE).
