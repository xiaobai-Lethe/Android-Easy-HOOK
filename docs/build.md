# 构建与部署

[← 返回首页](../README.md) · [热更新与注入规范](hotpatch-framework.md) · [插件编写](plugins.md) · [Hook 写法](hooking.md) · [ART hook](art-hook.md) · [内置插件](builtin-plugins.md) · [构建与部署](build.md) · [日志与排查](troubleshooting.md) · [架构](architecture.md)

## 环境要求

| 项目 | 要求 |
| --- | --- |
| 宿主系统 | Windows + WSL（或 Linux） |
| CMake | 3.28+ |
| 构建器 | Ninja |
| Android NDK | r29 |
| 目标 ABI | `arm64-v8a` |
| 最低 API | Android 11 / API 30（已实测至 Android 16） |
| C++ 标准 | C++23 |

## 一、构建独立核心库（`libeasyhook.so`）

```powershell
.\scripts\build-android.ps1

# 自定义路径与选项
.\scripts\build-android.ps1 `
  -NdkPath /opt/android-ndk-r29 `
  -BuildDir build-android-ninja `
  -BuildType Release `
  -DebugLogging ON
```

<details>
<summary>在 WSL 中手动构建 libeasyhook.so</summary>

```bash
cmake -G Ninja -S . -B build-android-ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=/opt/android-ndk-r29/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-30 \
  -DANDROID_STL=c++_static \
  -DEASY_HOOK_DEBUG_DEFAULT=ON

cmake --build build-android-ninja --target easyhook --parallel
```

</details>

## 二、构建统一热更新框架（`white_hookd` + `libwhite_hook.so`）

```powershell
# 若修改了 WhiteHookBridge.java，先重新生成内嵌 DEX 头文件
powershell -ExecutionPolicy Bypass -File .\tools\build_white_hook_bridge_dex.ps1
```

```bash
cmake -G Ninja -S . -B build-white-framework \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=/opt/android-ndk-r29/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-30 \
  -DANDROID_STL=c++_static \
  -DEASY_HOOK_BUILD_WHITE_FRAMEWORK=ON

cmake --build build-white-framework --target white_hookd white_hook --parallel

# Strip 并核对仅依赖系统库（无第三方 DT_NEEDED 泄漏）
STRIP=/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
READELF=/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf
$STRIP --strip-all build-white-framework/white_hookd      -o build-white-framework/white_hookd.stripped
$STRIP --strip-all build-white-framework/libwhite_hook.so -o build-white-framework/libwhite_hook.stripped.so
$READELF -d build-white-framework/libwhite_hook.stripped.so | grep NEEDED
```

## 三、推荐部署方式：零 Zygote 精准按需注入（`wrap.<pkg>` + `LD_PRELOAD`）

**新规范不再修改 `app_process64` / `app_process32`**，完全保持 `system` 分区原厂 `app_process64` 不动，将框架文件部署到 `system_ext` 分区：

### 方式 A：单目标轻量部署（仅使用 `libeasyhook.so`）

1. 将剥离后的 `libeasyhook.so` 放入 `$ROM/system_ext/lib64/libeasyhook.so`。
2. 在 `$ROM/system_ext/etc/init/easyhook.rc` 中只对目标包名设置 `wrap.` 属性（纯 LF 换行）：
   ```rc
   on post-fs-data
       setprop wrap.com.example.target LD_PRELOAD=/system_ext/lib64/libeasyhook.so
   ```
3. 补齐 `config/system_ext_fs_config` 与 `config/system_ext_file_contexts`（纯 LF 换行）：
   ```text
   # system_ext_fs_config
   system_ext/lib64/libeasyhook.so 0 0 0644
   system_ext/etc/init/easyhook.rc 0 0 0644

   # system_ext_file_contexts（注意 . 必须转义）
   /system_ext/lib64/libeasyhook\.so u:object_r:system_lib_file:s0
   /system_ext/etc/init/easyhook\.rc u:object_r:system_file:s0
   ```

### 方式 B：统一热更新底座部署（`white_hookd` + `libwhite_hook.so`）

1. 放置剥离后的产物到 `system_ext`：
   - `$ROM/system_ext/bin/white_hookd`（`0 2000 0755`，`u:object_r:shell_exec:s0`）
   - `$ROM/system_ext/lib64/libwhite_hook.so`（`0 0 0644`，`u:object_r:system_lib_file:s0`）
   - `$ROM/system_ext/etc/init/white_hookd.rc`（`0 0 0644`，`u:object_r:system_file:s0`）
2. 同步补齐 `config/system_ext_fs_config` 与 `config/system_ext_file_contexts`：
   ```text
   # system_ext_fs_config
   system_ext/bin/white_hookd 0 2000 0755
   system_ext/etc/init/white_hookd.rc 0 0 0644
   system_ext/lib64/libwhite_hook.so 0 0 0644

   # system_ext_file_contexts
   /system_ext/bin/white_hookd u:object_r:shell_exec:s0
   /system_ext/etc/init/white_hookd\.rc u:object_r:system_file:s0
   /system_ext/lib64/libwhite_hook\.so u:object_r:system_lib_file:s0
   ```
3. **刷机前必查清单**：
   - 确认 `system/system/bin/app_process64` 为未注入第三方 `DT_NEEDED` 的原厂文件。
   - 确认所有修改过的 `.rc`、`*_fs_config`、`*_file_contexts` 均为 **UTF-8 无 BOM + 纯 LF（无 `\r`）**。
   - 确认 `.rc` 中**没有**对已存在或非加密数据目录写 `mkdir /data/<dir>`（防止触发 FBE `set_policy_failed`）。

---

<details>
<summary>历史方案（已废弃，不推荐）：通过 patchelf 修改 app_process64 DT_NEEDED 注入 Zygote</summary>

> [!WARNING]
> **不推荐在新项目中使用此方案**。修改 `app_process64` 会把库加载进 Zygote 与系统内全部应用进程，故障影响面广且容易引发系统异常；仅在必须介入 `system_server` 等无法使用 `wrap.<pkg>` 的特殊场景下才考虑，且务必做好进程白名单（`EASY_HOOK_ONLY_IN`）与原厂 `app_process64` 备份。

```bash
# 仅作历史参考：
cp build-android-ninja/libeasyhook.so $ROM/system/system/lib64/libeasyhook.so
llvm-strip --strip-all                $ROM/system/system/lib64/libeasyhook.so
patchelf --replace-needed <原依赖库>.so libeasyhook.so $ROM/system/system/bin/app_process64
```

</details>
