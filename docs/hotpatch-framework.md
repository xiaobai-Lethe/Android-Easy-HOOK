# 统一热更新框架与安全注入规范

[← 返回首页](../README.md) · [热更新与注入规范](hotpatch-framework.md) · [插件编写](plugins.md) · [Hook 写法](hooking.md) · [ART hook](art-hook.md) · [内置插件](builtin-plugins.md) · [构建与部署](build.md) · [日志与排查](troubleshooting.md) · [架构](architecture.md)

## 1. 为什么不再强制使用 Zygote（`app_process`）注入

早期方案通过 `patchelf` 修改 `/system/bin/app_process64` 的 `DT_NEEDED` 把 Hook 库强行注入 Zygote。虽然实现直接，但存在明显风险：

- **故障半径过大**：Zygote 是所有 Android 应用进程的父进程，一旦库初始化、符号解析或系统升级出现兼容性问题，可能波及全部应用甚至导致无法开机。
- **进程污染**：绝大多数系统与应用进程根本不需要 Hook，却被迫映射整个 Hook 引擎并继承其状态。
- **维护成本高**：每次调整 `system` 分区的 `app_process64` 都会破坏原厂二进制一致性。

### 当前推荐的安全注入规范

本框架默认采用 **零 Zygote 侵入 + 零 APK 修改** 的精准按需注入方案：

1. **Android 应用进程**：保持原厂 `app_process64` 完整不动，由守护进程 `white_hookd` 按配置动态设置 Android 原生系统属性：
   ```text
   wrap.<target.package.name> = LD_PRELOAD=/system_ext/lib64/libwhite_hook.so
   ```
   仅当目标应用拉起时，系统才会通过 `LD_PRELOAD` 将 `libwhite_hook.so` 注入该进程；其余无关进程完全不加载。
2. **原生系统二进制**：通过 `LD_PRELOAD=/system_ext/lib64/libwhite_hook.so` 启动目标二进制，`libwhite_hook.so` 自动识别无 ART/JVM 环境，走纯原生快速通道直接加载对应 Native 补丁。
3. **独立系统级修复**：补丁包可声明 `"kind": "native_helper"`，由 `white_hookd` 验签释放到受控 tmpfs 目录并统一管理生命周期（支持一次性执行或守护自启，停用/移除补丁时自动 `SIGTERM` 清理），无需使用高风险 `ptrace` 注入。

---

## 2. 统一架构（`white-hook-framework` v2）

框架底座由两个精简二进制组成（均仅依赖系统 `libc/libdl/liblog/libm/libz`，零第三方 `DT_NEEDED` 泄漏）：

| 组件 | 安装路径 | 职责 |
| --- | --- | --- |
| `white_hookd` | `/system_ext/bin/white_hookd` | 设备授权校验、签名补丁解压与校验、SELinux tmpfs 镜像（`/mnt/eh_lib`）、`wrap.<pkg>` 下发、`native_helper` 生命周期管理、本地环回鉴权 IPC、硬件直控桥接 |
| `libwhite_hook.so` | `/system_ext/lib64/libwhite_hook.so` | 进程内授权复核、崩溃熔断守卫、Dobby + LSPlant 统一运行时、内置 `WhiteHookBridge` v2 与 `WhiteHookApi` v2 |

### SELinux Enforcing 兼容机制

普通 App（如 `untrusted_app` / `system_app`）在 SELinux Enforcing 模式下无权直接读取 `/data/easyhook/`。
`white_hookd` 会在校验通过后，将目标计划 JSON、补丁 DEX / `.so` 镜像到内存文件系统 `/mnt/eh_lib/` 并标记为 `u:object_r:system_lib_file:s0`，使目标应用可在 Enforcing 模式下只读加载；未授权或停用补丁时立即清空镜像并撤销 `wrap.<pkg>`。

### 安全模式崩溃熔断

为了保证「坏补丁绝不拖死应用」，`libwhite_hook.so` 内置了 **30 秒 / 3 次崩溃熔断机制**：

- 加载热更新补丁前，在应用私有缓存目录写入基于 `CLOCK_BOOTTIME` 的时间戳记录（`cache/.wh_crash_guard`）。
- 若应用正常存活满 5 秒，后台线程自动清除记录。
- 若 30 秒内连续闪退 3 次，下一次启动自动进入**安全模式**，跳过全部热更新补丁以恢复应用可用（同时保留内置管理入口，便于用户停用或移除问题补丁）。

### 免 Root 本地鉴权 IPC

`white_hookd` 监听仅限本机环回的 `127.0.0.1:47921` 控制通道，并在每次连接时解析内核 `/proc/net/tcp`（及 `/proc/net/tcp6`）获取对端真实 UID，与 `/data/system/packages.list` 校验，**仅放行指定管理端应用（及 `root`/`shell`）**，拒绝所有第三方应用。
借助该通道，未授予 Root 的用户也可直接完成 ID 授权包导入、补丁包导入、模块开关与目标应用重启。

---

## 3. 热更新补丁包规范（API v2）

底座冻结部署后，后续新增或更新任意补丁只需发布一个签名的 ZIP 压缩包：

```text
my_patch.zip
├── manifest.json        # 补丁元信息、目标列表、开关定义与 files_sha256 哈希表
├── manifest.sig         # 对 manifest.json 原文的 64 字节 Ed25519 离线签名
├── dex/patch.dex        # （可选）Java/ART 热更新补丁 DEX
├── lib/arm64/libx.so    # （可选）Native 热更新补丁共享库
├── bin/my_helper        # （可选）独立 native_helper 可执行文件
└── rules.json           # （可选）系统属性 / sysfs 声明式规则
```

### `manifest.json` 示例

```json
{
  "type": "hotpatch",
  "id": "example_patch",
  "name": "示例跨版本补丁",
  "version": "2.0.0",
  "description": "无需修改框架底座即可热部署与开关",
  "features": [
    {
      "key": "enable_fix",
      "title": "启用主修复",
      "summary": "可在管理界面独立开关",
      "default_enabled": true
    }
  ],
  "targets": [
    {
      "kind": "app",
      "package": "com.example.target",
      "all_processes": false,
      "dex": "dex/patch.dex",
      "dex_entry": "org.whitehook.patch.ExamplePatch",
      "native_lib": "lib/arm64/libexample_patch.so"
    }
  ]
}
```

`targets[].kind` 支持三种模式：
- `"app"`（默认）：通过 `wrap.<package>` 注入应用主进程；设置 `"all_processes": true` 时自动覆盖 `package:子进程`。
- `"native_binary"`：生成目标计划 JSON 供 `LD_PRELOAD` 启动的纯原生二进制读取，不写入 `wrap.*` 属性。
- `"native_helper"`：声明 `"name"`、`"binary"`、`"args"`、`"restart_on_exit"`，由 `white_hookd` 验签释放并托管运行。

### Java 补丁入口与跨版本查找器（`WhiteHookBridge` v2）

DEX 补丁入口只需提供一个静态方法：

```java
public static void onLoad(Object bridge, Object application, String enabledFeaturesCsv)
```

`bridge`（`org.whitehook.runtime.WhiteHookBridge`）直接提供以下能力，补丁无需自建 DEX 解析器：

- `hookMethod(Method, InvocationHandler)`：同时支持实例方法与 `static` 方法
- `hookConstructor(Constructor<?>, InvocationHandler)`：支持构造函数 Hook
- `deoptimize(Member)`：自动反优化避免内联逃逸
- `isFeatureEnabled(String)` / `getPatchId()` / `getApiVersion()`
- `getApkFingerprint(Application)`：获取 APK 指纹用于本地缓存
- `findClassByString(apkPath, classPrefixDot, anchorString)`：按字符串锚点跨版本定位混淆类
- `findMethodByString(apkPath, classPrefixDot, anchorString, protoOrNull, wantStaticOrNull)`：按锚点与签名定位混淆方法
- `findMethodsCalling(apkPath, ownerDot, targetOwnerDot, targetMethodName, targetProtoOrNull)`：按调用关系反查混淆方法

### Native 补丁入口（`WhiteHookApi` v2）

Native 补丁共享库只需导出一个入口，无需链接 Dobby 或 LSPlant（头文件见 [`plugins/white-framework/sdk/white_patch_api.h`](../plugins/white-framework/sdk/white_patch_api.h)）：

```c
#include "white_patch_api.h"

extern "C" __attribute__((visibility("default")))
int white_patch_init(const WhiteHookApi* api) {
    if (!api->is_feature_enabled("enable_fix")) return 0;
    // 支持延迟 dlopen 自动补装与跨版本特征码定位
    api->hook_pattern_lazy("libtarget.so", "FF 83 00 D1 ?? ?? 00 F9",
                           (void*)MyReplacement, (void**)&g_orig);
    return 0;
}
```

### 离线签名打包

```bash
python3 tools/pack_white_patch.py \
  --patch-dir plugins/white-framework/patches/sogou-tablet-vibrate \
  --key /path/to/private_key.pem \
  --out build-white-framework/sogou_tablet_vibrate.zip
```

打包脚本会自动计算所有载荷文件的 SHA-256 写入 `manifest.json`，并用 Ed25519 私钥生成 `manifest.sig`。

---

## 4. 开发与 ROM 集成安全规范

1. **禁止在 `init .rc` 中对 `/data/<自定义目录>` 使用默认 `mkdir`**：Android 11+ FBE 环境下 `init` 的 `mkdir /data/...` 会强制调用 `fscrypt_set_policy()`，脏刷已有非加密目录时将触发 Rescue Party；应交由守护进程通过普通 POSIX `mkdir()` 创建，且切勿对已存在的 `/data`（`0771`）等系统父目录执行 `chmod`。
2. **禁止提交私密签名密钥与用户设备清单**：Ed25519 私钥与用户列表仅在离线打包环境保留，仓库中只存公钥与框架源码。
3. **ROM 配置文件严格使用 UTF-8 无 BOM + LF 换行**：所有 `.rc`、`*_fs_config`、`*_file_contexts` 写入后必须检查无 `\r`（CRLF）。
