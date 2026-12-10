<div align="center">

# Android Easy Hook

**面向 Android 11–16（arm64-v8a）的声明式原生 / ART Hook 与签名热更新框架**

无需修改 `app_process64`（零 Zygote 侵入） · 无需重打包目标 APK · 支持热更新补丁包免刷机迭代

[English](README.en.md) | **简体中文**

[![Android 11-16](https://img.shields.io/badge/Android-11%20~%2016-3DDC84?logo=android&logoColor=white)](docs/build.md)
[![ABI arm64-v8a](https://img.shields.io/badge/ABI-arm64--v8a-2563EB)](docs/build.md)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)](docs/architecture.md)
[![CMake 3.28+](https://img.shields.io/badge/CMake-3.28%2B-064F8C?logo=cmake&logoColor=white)](docs/build.md)
[![Injection](https://img.shields.io/badge/注入方式-wrap.%3Cpkg%3E%20%2B%20LD__PRELOAD-10B981)](docs/hotpatch-framework.md)
[![HotPatch ABI](https://img.shields.io/badge/HotPatch%20ABI-v2-7C3AED)](docs/hotpatch-framework.md)
[![License: LGPL-3.0](https://img.shields.io/badge/License-LGPL--3.0-blue.svg)](LICENSE)

</div>

---

## 为什么选择 Easy Hook

传统 Android ROM / 系统级 Hook 往往面临三大痛点：

1. **改 `app_process64`（Zygote 注入）风险高**：一处崩溃就拖死全系统进程，且极易触发各家系统安全检测与开机异常。
2. **模板代码繁琐**：手写符号解析、模块基址换算、延迟 `dlopen` 监听、LSPlant 初始化与跨版本查找器耗时耗力。
3. **每次修一个 App 都要重编重刷 ROM**：目标 App 升级混淆偏移一变，整个系统分区又要重新打包刷机。

**Easy Hook 现在彻底告别强制 Zygote / `app_process` 注入**，提供两层开箱即用的能力：

- **声明式 Hook 引擎（核心层）**：在 `user/` 写一个 `.cpp`，只声明「Hook 什么」和「Hook 成什么」，符号解析、基址换算、特征码匹配、延迟补装、进程过滤全部自动完成。
- **统一热更新框架（`white-hook-framework` v2）**：基于 Android 原生 `wrap.<pkg>` + `LD_PRELOAD` 实现**按进程精准按需注入**，底座一次性固化进 ROM 后，后续任意 App / 原生库 / 系统工具修复都只需导入 **Ed25519 签名补丁包（ZIP）** 即可生效，支持免 Root 管理与崩溃安全模式熔断。

---

## 架构与安全注入方案

```mermaid
flowchart LR
    UI["管理端 App（免 Root）<br/>导入 ID 包 / 补丁包 / 模块开关"]
    DAEMON["white_hookd 守护进程<br/>127.0.0.1:47921 内核 UID 鉴权"]
    VERIFY["安全校验层<br/>Ed25519 验签 + SHA-256 完整性"]
    STAGE["SELinux 只读镜像<br/>/mnt/eh_lib (system_lib_file)"]
    WRAP["按需精准注入<br/>setprop wrap.&lt;pkg&gt; LD_PRELOAD=libwhite_hook.so"]
    APP["仅命中目标进程<br/>Dobby + LSPlant + 安全模式熔断"]

    UI -->|Loopback IPC| DAEMON
    DAEMON --> VERIFY
    VERIFY --> STAGE
    VERIFY --> WRAP
    WRAP -->|原厂 app_process64 零改动| APP
    STAGE -.->|读取目标计划与 DEX/SO| APP
```

### 注入规范升级对比

| 对比维度 | 旧方案：`app_process64` 改 `DT_NEEDED`（已废弃） | 新规范：`wrap.<pkg>` + `LD_PRELOAD`（默认推荐） |
| --- | --- | --- |
| 原厂 `app_process64` | 需 `patchelf` 修改 ELF 依赖 | **100% 保持原厂二进制零改动** |
| 影响范围 | 污染 Zygote 及系统内所有 App 进程 | **仅命中明确配置的目标进程**，其余进程零介入 |
| 崩溃隔离 | 严重时影响全系统甚至无法开机 | 单进程隔离 + **30 秒 / 3 次崩溃自动安全模式熔断** |
| 目标 App 升级 | 需改 APK 或重编重刷系统分区 | **零 APK 改动**，补丁内置跨版本 DEX 锚点 / 特征码自适配 |
| SELinux Enforcing | 易与 Zygote 域权限冲突 | 通过 `/mnt/eh_lib`（`system_lib_file`）安全分发，全程 Enforcing 稳定运行 |
| 功能迭代方式 | 重编 `.so` 并重刷 ROM 分区 | 直接导入签名 ZIP 补丁包热更新，重启目标 App 即生效 |

> 详细安全规范与补丁包协议见 [统一热更新框架与安全注入规范](docs/hotpatch-framework.md)。

---

## 功能支持一览

### 1. 核心 Hook 引擎

| 能力 | 状态 | 说明 |
| --- | :---: | --- |
| 按符号名 Hook 原生函数 | ✅ | 同时支持导出符号与 `.symtab` 未导出内部符号 |
| 按模块 + 偏移 Hook | ✅ | 自动用 `load_bias` 换算，直接填 IDA 虚拟地址并做段边界校验 |
| 按字节特征码 Hook | ✅ | 支持 `??` 通配符，限定可执行段扫描，命中多处自动拒绝防误杀 |
| 目标库延迟加载自动补装 | ✅ | 监听 `android_dlopen_ext`，模块加载瞬间自动补装挂起项 |
| 运行期动态 Hook 任意地址 | ✅ | `easy::HookFunction` / `easy::UnhookFunction` |
| 按进程白名单过滤 | ✅ | `EASY_HOOK_ONLY_IN`，支持 `包名:子进程` 前缀匹配 |
| ART（Java 方法 / 构造函数）Hook | ✅ | 静态内嵌 LSPlant（不导出符号），支持普通方法、静态方法与构造函数 |
| `.gnu_debugdata` 符号解析 | ✅ | 内置 XZ 解压，无需外部库即可解析裁剪后的 `libart.so` 符号 |
| 与 LSPosed 共存 | ✅ | `-Wl,--exclude-libs,ALL` 隐藏内部符号，桩类命名隔离 |
| JNI `RegisterNatives` 替换 | 🚧 | 规划中 |
| arm64-v8a 以外的 ABI | ❌ | 当前专注 64 位 ARM 设备 |

### 2. 统一热更新框架底座（`white-hook-framework` v2）

| 能力 | 状态 | 说明 |
| --- | :---: | --- |
| 零 Zygote 精准注入 | ✅ | 由 `white_hookd` 动态下发 `wrap.<pkg>`，彻底告别修改 `app_process64` |
| Ed25519 签名热更新补丁包 | ✅ | 支持 Java DEX 补丁、Native `.so` 补丁、多进程 App 与独立 `native_helper` |
| 内置跨版本 DEX 锚点查找器 | ✅ | `WhiteHookBridge` v2 内置按字符串/调用关系定位混淆类与方法，抗 App 更新 |
| Native 补丁 ABI v2 | ✅ | 向补丁 `.so` 暴露 `find_symbol` / `find_module_base` / `find_pattern` / 延迟 Hook |
| 纯原生二进制快速通道 | ✅ | 对无 JVM/ART 的系统二进制跳过 ART 等待，直接校验并加载 Native 补丁 |
| 崩溃安全模式熔断 | ✅ | 30 秒内连续崩溃 3 次自动跳过热更新补丁，防止坏补丁导致应用闪退死循环 |
| 免 Root 本地鉴权管理 | ✅ | `127.0.0.1:47921` 校验 `/proc/net/tcp` 对端 UID，仅放行指定管理端免 Root 导入与开关 |

---

## 快速开始

### 方式一：编写极简声明式 Native Hook

1. 在仓库根目录新建 `user/` 目录，放入任意 `.cpp` 文件（无需改动 `CMakeLists.txt`）：

```cpp
#include "easy_hook/easy_hook.hpp"

EASY_HOOK_ONLY_IN("com.example.target");

EASY_HOOK_SYMBOL(MyAtoi, "libc.so", "atoi", int, const char* text) {
    EASY_LOG("atoi(%s)", text != nullptr ? text : "<null>");
    return EASY_ORIGINAL(text);
}
```

2. 一键构建（Windows + WSL + Android NDK r29）：

```powershell
.\scripts\build-android.ps1
```

3. 安全部署（无需修改 `app_process64`）：将剥离后的产物放到 `/system_ext/lib64/`，通过 `setprop wrap.<目标包名> LD_PRELOAD=/system_ext/lib64/libeasyhook.so` 精准加载到目标进程。

### 方式二：构建统一热更新框架底座（`white-hook-framework` v2）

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

产物为 `white_hookd`（统一守护进程）与 `libwhite_hook.so`（统一运行时，仅依赖系统 `libc/libdl/liblog/libm/libz`，零第三方 `DT_NEEDED` 泄漏）。后续制作并签名热更新补丁包只需运行：

```bash
python3 tools/pack_white_patch.py --patch-dir <补丁目录> --key <私钥.pem> --out <输出.zip>
```

---

## 文档导航

| 文档 | 内容说明 |
| --- | --- |
| [统一热更新框架与安全注入规范](docs/hotpatch-framework.md) | 零 Zygote 注入规范、`white_hookd`、补丁包协议、ABI v2 与安全模式熔断 |
| [构建与部署](docs/build.md) | 构建环境、核心库与统一底座编译命令、ROM 安全部署规范与自检清单 |
| [Hook 写法](docs/hooking.md) | 符号 / 偏移 / 特征码三种定位、进程过滤、状态查询与延迟加载时机 |
| [ART（Java 方法）hook](docs/art-hook.md) | 基于 LSPlant 的 Java 方法/构造函数 Hook、桥接器与共存注意事项 |
| [插件编写与配置](docs/plugins.md) | `user/` 与 `plugins/` 的区别、代码组织与内置插件开关 |
| [内置插件](docs/builtin-plugins.md) | 统一热更新框架、跨版本搜狗平板震动补丁、Flyme FOD / AOD / 震动修复等 |
| [日志与排查](docs/troubleshooting.md) | 日志标签、安装状态含义、安全模式排查与调试顺序 |
| [项目架构](docs/architecture.md) | 仓库目录结构与核心工程设计要点 |

---

## 开源依赖

原生指令改写基于 Dobby，ART 方法改写基于 LSPlant；本框架将两者收束于统一的声明式引擎与热更新运行时之下，补齐符号解析、延迟加载监听、按进程安全注入、签名校验与崩溃熔断机制。

| 项目 | 用途 | 许可证 |
| --- | --- | --- |
| [Dobby](https://github.com/jmpews/Dobby) | 原生函数 inline hook 与符号解析 | Apache-2.0 |
| [LSPlant](https://github.com/LSPosed/LSPlant) | ART（Java 方法与构造函数）hook 引擎 | LGPL-3.0 |
| [DexBuilder](https://github.com/LSPosed/DexBuilder) | LSPlant 运行期生成桩类 | LGPL-3.0 |
| [parallel-hashmap](https://github.com/greg7mdp/parallel-hashmap) | DexBuilder 哈希容器依赖 | Apache-2.0 |
