#include "white_hook_runtime_dex.h"

#include "../common/mini_json.hpp"
#include "../common/wid2_verifier.hpp"
#include "../sdk/white_patch_api.h"

#include "easy_hook/art/art_hook.hpp"
#include "easy_hook/core/log.hpp"
#include "easy_hook/core/registration.hpp"
#include "easy_hook/dynamic_hook.hpp"
#include "easy_hook/easy_hook.hpp"
#include "easy_hook/loader/module_load_watcher.hpp"
#include "easy_hook/locator/pattern_locator.hpp"
#include "easy_hook/locator/symbol_locator.hpp"
#include "easy_hook/module/module_lookup.hpp"

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace white_fw::runtime {
namespace {

using easy::art::ArtHook;
using easy::art::ArtHookInitStatus;
using easy::art::ArtHookInitStatusName;
using easy::core::Log;
using easy::core::LogLevel;

constexpr std::string_view kLogTag = "white-hook-rt";
constexpr const char* kBridgeClassName = "org.whitehook.runtime.WhiteHookBridge";
constexpr const char* kSettingsHookerClassName = "org.easyhook.cossettings.AdvancedSettingsHooker";
constexpr const char* kTopLevelClassDot = "com.oplus.settings.feature.homepage.OplusTopLevelSettings";

std::atomic<pid_t> g_installed_pid{-1};
std::atomic<bool> g_vm_ready{false};
std::atomic<JavaVM*> g_java_vm{nullptr};
jobject g_runtime_dex_loader = nullptr;
std::vector<jobject> g_pinned_globals;

// Active process/patch feature set for Native WhiteHookApi::is_feature_enabled
struct NativePatchContext {
    std::string process_name;
    std::string patch_id;
    std::string patch_dir;
    std::unordered_set<std::string> enabled_features;
};
NativePatchContext* g_current_native_ctx = nullptr;

bool ClearExceptionIfAny(JNIEnv* env, const char* stage) noexcept {
    if (!env->ExceptionCheck()) return false;
    Log::Print(LogLevel::kError, kLogTag, "java exception during %s", stage);
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

std::string ReadCmdlineFirstToken() noexcept {
    const int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256] = {};
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    return std::string(buf);
}

bool ReadFileToBytes(const std::string& path, std::vector<uint8_t>& out) noexcept {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uint8_t buf[8192];
    while (out.size() < 16U * 1024U * 1024U) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.insert(out.end(), buf, buf + n);
        } else if (n == 0) {
            break;
        } else {
            close(fd);
            out.clear();
            return false;
        }
    }
    close(fd);
    return !out.empty();
}

bool ReadFileToString(const std::string& path, std::string& out) noexcept {
    std::vector<uint8_t> bytes;
    if (!ReadFileToBytes(path, bytes)) return false;
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

// Pinned lazy hook registrations (TargetSpec holds raw const char* pointers).
struct PinnedLazyHook {
    std::string name;
    std::string module;
    std::string target;
    std::unique_ptr<easy::core::Registration> reg;
};
std::mutex g_lazy_hooks_mutex;
std::vector<std::unique_ptr<PinnedLazyHook>> g_lazy_hooks;

int64_t BootTimeSeconds() noexcept {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec);
}

bool IsZygoteOrAppProcess(std::string_view proc) noexcept {
    return proc == "/system/bin/app_process64" || proc == "app_process64" ||
           proc == "/system/bin/app_process32" || proc == "app_process32" ||
           proc == "zygote64" || proc == "zygote";
}

std::string MainPackageOf(const std::string& proc) noexcept {
    const std::size_t colon = proc.find(':');
    return (colon == std::string::npos) ? proc : proc.substr(0, colon);
}

std::string BasenameOf(const std::string& path) noexcept {
    const std::size_t slash = path.rfind('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

// --- Native Patch API v2 Callbacks -----------------------------------------------------------

int ApiHookSymbol(const char* module_name,
                  const char* symbol_name,
                  void* replacement,
                  void** original_out) {
    if (module_name == nullptr || symbol_name == nullptr || replacement == nullptr) return 0;
    easy::core::TargetSpec spec = easy::core::TargetSpec::Symbol(symbol_name, module_name, symbol_name);
    easy::locator::SymbolLocator locator;
    const auto located = locator.Locate(spec);
    if (!located.resolved()) return 0;
    return easy::HookFunction(reinterpret_cast<void*>(located.address), replacement, original_out) ? 1 : 0;
}

int ApiHookAddress(void* target_address, void* replacement, void** original_out) {
    if (target_address == nullptr || replacement == nullptr) return 0;
    return easy::HookFunction(target_address, replacement, original_out) ? 1 : 0;
}

int ApiIsFeatureEnabled(const char* feature_key) {
    if (feature_key == nullptr || g_current_native_ctx == nullptr) return 0;
    return g_current_native_ctx->enabled_features.count(feature_key) > 0 ? 1 : 0;
}

void ApiLogInfo(const char* tag, const char* fmt, ...) {
    if (fmt == nullptr) return;
    char msg[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    Log::Print(LogLevel::kInfo, tag ? std::string_view(tag) : kLogTag, "%s", msg);
}

void* ApiFindSymbol(const char* module_name, const char* symbol_name) {
    if (module_name == nullptr || symbol_name == nullptr) return nullptr;
    easy::core::TargetSpec spec = easy::core::TargetSpec::Symbol(symbol_name, module_name, symbol_name);
    easy::locator::SymbolLocator locator;
    const auto located = locator.Locate(spec);
    return located.resolved() ? reinterpret_cast<void*>(located.address) : nullptr;
}

uintptr_t ApiFindModuleBase(const char* module_name) {
    if (module_name == nullptr) return 0;
    const auto info = easy::module::ModuleLookup::Find(module_name);
    return info.has_value() ? static_cast<uintptr_t>(info->load_bias) : 0;
}

void* ApiFindPattern(const char* module_name, const char* ida_pattern) {
    if (module_name == nullptr || ida_pattern == nullptr) return nullptr;
    easy::core::TargetSpec spec = easy::core::TargetSpec::Pattern("find_pattern", module_name, ida_pattern);
    easy::locator::PatternLocator locator;
    const auto located = locator.Locate(spec);
    return located.resolved() ? reinterpret_cast<void*>(located.address) : nullptr;
}

int RegisterLazyHookInternal(easy::core::TargetKind kind,
                             const char* module_name,
                             const char* target_str,
                             void* replacement,
                             void** original_out) {
    if (module_name == nullptr || target_str == nullptr || replacement == nullptr) return 0;
    auto entry = std::make_unique<PinnedLazyHook>();
    entry->name = (g_current_native_ctx ? g_current_native_ctx->patch_id : "patch") + ":" + module_name;
    entry->module = module_name;
    entry->target = target_str;

    const easy::core::TargetSpec spec = (kind == easy::core::TargetKind::kSymbol)
        ? easy::core::TargetSpec::Symbol(entry->name.c_str(), entry->module.c_str(), entry->target.c_str())
        : easy::core::TargetSpec::Pattern(entry->name.c_str(), entry->module.c_str(), entry->target.c_str());

    // Registration::Registration adds to Registry and installs immediately if runtime is active.
    entry->reg = std::make_unique<easy::core::Registration>(spec, replacement, original_out);
    const easy::core::InstallState st = entry->reg->state();

    if (st == easy::core::InstallState::kModuleNotLoaded || st == easy::core::InstallState::kNotAttempted) {
        if (!easy::loader::ModuleLoadWatcher::installed()) {
            static_cast<void>(easy::loader::ModuleLoadWatcher::Install());
        }
    }

    const bool ok = (st == easy::core::InstallState::kInstalled ||
                     st == easy::core::InstallState::kModuleNotLoaded ||
                     st == easy::core::InstallState::kNotAttempted);
    {
        std::lock_guard<std::mutex> lock(g_lazy_hooks_mutex);
        g_lazy_hooks.push_back(std::move(entry));
    }
    return ok ? 1 : 0;
}

int ApiHookSymbolLazy(const char* module_name,
                      const char* symbol_name,
                      void* replacement,
                      void** original_out) {
    return RegisterLazyHookInternal(easy::core::TargetKind::kSymbol,
                                    module_name, symbol_name, replacement, original_out);
}

int ApiHookPatternLazy(const char* module_name,
                       const char* ida_pattern,
                       void* replacement,
                       void** original_out) {
    return RegisterLazyHookInternal(easy::core::TargetKind::kPattern,
                                    module_name, ida_pattern, replacement, original_out);
}

// --- JNI Natives for WhiteHookBridge ---------------------------------------------------------

jobject JniNativeHookMethod(JNIEnv* env, jclass, jobject target, jobject hooker, jobject callback) {
    if (target == nullptr || hooker == nullptr || callback == nullptr) return nullptr;
    jobject hooker_global = env->NewGlobalRef(hooker);
    jobject backup = ArtHook::HookMethod(env, target, hooker_global, callback);
    if (ClearExceptionIfAny(env, "nativeHookMethod") || backup == nullptr) {
        env->DeleteGlobalRef(hooker_global);
        return nullptr;
    }
    g_pinned_globals.push_back(hooker_global);
    jobject local_ret = env->NewLocalRef(backup);
    if (env->GetObjectRefType(backup) == JNIGlobalRefType) {
        env->DeleteGlobalRef(backup);
    } else {
        env->DeleteLocalRef(backup);
    }
    return local_ret;
}

void JniNativeDeoptimize(JNIEnv* env, jclass, jobject target) {
    if (target == nullptr) return;
    static_cast<void>(ArtHook::Deoptimize(env, target));
    ClearExceptionIfAny(env, "nativeDeoptimize");
}

// --- JNI Helpers -----------------------------------------------------------------------------

jobject GetCurrentApplication(JNIEnv* env) noexcept {
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (ClearExceptionIfAny(env, "FindClass(ActivityThread)") || at_cls == nullptr) return nullptr;
    jmethodID mid = env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
    if (ClearExceptionIfAny(env, "GetStaticMethodID(currentApplication)") || mid == nullptr) {
        env->DeleteLocalRef(at_cls);
        return nullptr;
    }
    jobject app = env->CallStaticObjectMethod(at_cls, mid);
    env->DeleteLocalRef(at_cls);
    if (ClearExceptionIfAny(env, "CallStaticObjectMethod(currentApplication)")) return nullptr;
    return app;
}

jobject GetApplicationClassLoader(JNIEnv* env, jobject app) noexcept {
    jclass ctx_cls = env->FindClass("android/content/Context");
    if (ClearExceptionIfAny(env, "FindClass(Context)") || ctx_cls == nullptr) return nullptr;
    jmethodID mid = env->GetMethodID(ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    env->DeleteLocalRef(ctx_cls);
    if (ClearExceptionIfAny(env, "GetMethodID(getClassLoader)") || mid == nullptr) return nullptr;
    jobject loader = env->CallObjectMethod(app, mid);
    if (ClearExceptionIfAny(env, "CallObjectMethod(getClassLoader)")) return nullptr;
    return loader;
}

jclass LoadClassFromLoader(JNIEnv* env, jobject loader, const char* dot_name) noexcept {
    jclass cl_cls = env->FindClass("java/lang/ClassLoader");
    if (ClearExceptionIfAny(env, "FindClass(ClassLoader)") || cl_cls == nullptr) return nullptr;
    jmethodID mid = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    env->DeleteLocalRef(cl_cls);
    if (ClearExceptionIfAny(env, "GetMethodID(loadClass)") || mid == nullptr) return nullptr;
    jstring jname = env->NewStringUTF(dot_name);
    jobject loaded = env->CallObjectMethod(loader, mid, jname);
    env->DeleteLocalRef(jname);
    if (ClearExceptionIfAny(env, dot_name) || loaded == nullptr) return nullptr;
    return static_cast<jclass>(loaded);
}

jobject CreateRuntimeDexLoader(JNIEnv* env, jobject parent_loader) noexcept {
    jobject dex_buf = env->NewDirectByteBuffer(
        const_cast<unsigned char*>(kWhiteHookRuntimeDex),
        static_cast<jlong>(kWhiteHookRuntimeDexSize));
    if (ClearExceptionIfAny(env, "NewDirectByteBuffer") || dex_buf == nullptr) return nullptr;

    jclass loader_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (ClearExceptionIfAny(env, "FindClass(InMemoryDexClassLoader)") || loader_cls == nullptr) {
        env->DeleteLocalRef(dex_buf);
        return nullptr;
    }
    jmethodID ctor = env->GetMethodID(loader_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    if (ClearExceptionIfAny(env, "GetMethodID(InMemoryDexClassLoader)") || ctor == nullptr) {
        env->DeleteLocalRef(loader_cls);
        env->DeleteLocalRef(dex_buf);
        return nullptr;
    }
    jobject loader = env->NewObject(loader_cls, ctor, dex_buf, parent_loader);
    env->DeleteLocalRef(loader_cls);
    env->DeleteLocalRef(dex_buf);
    if (ClearExceptionIfAny(env, "NewObject(InMemoryDexClassLoader)") || loader == nullptr) {
        return nullptr;
    }
    return loader;
}

void InstallBuiltinSettingsEntry(JNIEnv* env, jobject app, jobject app_loader, jobject rt_loader) noexcept {
    jclass top_cls = LoadClassFromLoader(env, app_loader, kTopLevelClassDot);
    if (top_cls == nullptr) {
        Log::Print(LogLevel::kWarning, kLogTag, "OplusTopLevelSettings not found");
        return;
    }
    jclass hooker_cls = LoadClassFromLoader(env, rt_loader, kSettingsHookerClassName);
    if (hooker_cls == nullptr) {
        env->DeleteLocalRef(top_cls);
        return;
    }

    jmethodID ctor = env->GetMethodID(hooker_cls, "<init>", "()V");
    jmethodID cb_mid = env->GetMethodID(hooker_cls, "callback", "([Ljava/lang/Object;)Ljava/lang/Object;");
    jfieldID backup_fid = env->GetFieldID(hooker_cls, "backup", "Ljava/lang/reflect/Method;");
    jfieldID mode_fid = env->GetFieldID(hooker_cls, "mode", "I");
    if (ClearExceptionIfAny(env, "GetSettingsHookerMembers") || !ctor || !cb_mid || !backup_fid || !mode_fid) {
        env->DeleteLocalRef(hooker_cls);
        env->DeleteLocalRef(top_cls);
        return;
    }

    jobject cb_reflected = env->ToReflectedMethod(hooker_cls, cb_mid, JNI_FALSE);
    if (ClearExceptionIfAny(env, "ToReflectedMethod(cb)") || cb_reflected == nullptr) {
        env->DeleteLocalRef(hooker_cls);
        env->DeleteLocalRef(top_cls);
        return;
    }

    struct MethodSpec { const char* name; const char* sig; int mode; };
    constexpr MethodSpec kSpecs[] = {
        {"onCreate", "(Landroid/os/Bundle;)V", 0},
        {"onPreferenceTreeClick", "(Landroidx/preference/Preference;)Z", 1},
    };

    std::size_t hooked = 0;
    for (const auto& s : kSpecs) {
        jmethodID mid = env->GetMethodID(top_cls, s.name, s.sig);
        if (ClearExceptionIfAny(env, s.name) || mid == nullptr) continue;
        jobject target_ref = env->ToReflectedMethod(top_cls, mid, JNI_FALSE);
        if (ClearExceptionIfAny(env, "ToReflectedMethod(target)") || target_ref == nullptr) continue;

        jobject local_h = env->NewObject(hooker_cls, ctor);
        if (ClearExceptionIfAny(env, "NewObject(hooker)") || local_h == nullptr) {
            env->DeleteLocalRef(target_ref);
            continue;
        }
        env->SetIntField(local_h, mode_fid, s.mode);
        jobject global_h = env->NewGlobalRef(local_h);
        env->DeleteLocalRef(local_h);

        jobject backup = ArtHook::HookMethod(env, target_ref, global_h, cb_reflected);
        if (ClearExceptionIfAny(env, "HookMethod(settings)") || backup == nullptr) {
            env->DeleteGlobalRef(global_h);
            env->DeleteLocalRef(target_ref);
            continue;
        }
        env->SetObjectField(global_h, backup_fid, backup);
        g_pinned_globals.push_back(global_h);
        static_cast<void>(ArtHook::Deoptimize(env, target_ref));
        ClearExceptionIfAny(env, "Deoptimize(settings)");

        if (env->GetObjectRefType(backup) == JNIGlobalRefType) {
            env->DeleteGlobalRef(backup);
        } else {
            env->DeleteLocalRef(backup);
        }
        env->DeleteLocalRef(target_ref);
        ++hooked;
    }

    if (hooked > 0) {
        jmethodID hot_mid = env->GetStaticMethodID(
            hooker_cls, "tryInjectIntoRunningHomepage", "(Ljava/lang/Object;)V");
        if (!ClearExceptionIfAny(env, "tryInjectMid") && hot_mid != nullptr) {
            env->CallStaticVoidMethod(hooker_cls, hot_mid, app);
            ClearExceptionIfAny(env, "tryInjectIntoRunningHomepage");
        }
        Log::Print(LogLevel::kInfo, kLogTag, "builtin Settings entry installed (%zu/2)", hooked);
    }

    env->DeleteLocalRef(cb_reflected);
    env->DeleteLocalRef(hooker_cls);
    env->DeleteLocalRef(top_cls);
}

struct PatchTargetPlan {
    std::string id;
    std::string patch_dir;
    std::string dex_path;
    std::string dex_entry;
    std::string native_so;
    bool all_processes = false;
    std::vector<std::string> enabled_features;
};

struct ProcessPlan {
    bool builtin_settings_entry = false;
    std::vector<PatchTargetPlan> patches;
};

bool ParseProcessPlanFile(const std::string& target_key, bool subproc_fallback, ProcessPlan& plan) noexcept {
    std::string raw;
    const std::string staged_file = std::string(kStagedTargetsDir) + "/" + target_key + ".json";
    const std::string data_file = std::string(kRuntimeTargetsDir) + "/" + target_key + ".json";
    if (!(ReadFileToString(staged_file, raw) || ReadFileToString(data_file, raw))) {
        return false;
    }
    JsonValue root;
    if (!JsonParser::Parse(raw, root) || !root.IsObject()) {
        return false;
    }
    plan.builtin_settings_entry = subproc_fallback ? false : root.GetBool("builtin_settings_entry", false);
    if (const JsonValue* arr = root.Get("patches"); arr && arr->IsArray()) {
        for (const auto& item : arr->arr_val) {
            if (!item.IsObject()) continue;
            PatchTargetPlan p;
            p.id = item.GetString("id");
            p.patch_dir = item.GetString("patch_dir");
            p.dex_path = item.GetString("dex_path");
            p.dex_entry = item.GetString("dex_entry");
            p.native_so = item.GetString("native_so");
            p.all_processes = item.GetBool("all_processes", false);
            if (subproc_fallback && !p.all_processes) continue;
            if (const JsonValue* f = item.Get("enabled_features"); f && f->IsArray()) {
                for (const auto& fv : f->arr_val) {
                    if (fv.IsString()) p.enabled_features.push_back(fv.str_val);
                }
            }
            if (!p.id.empty()) plan.patches.push_back(std::move(p));
        }
    }
    return true;
}

ProcessPlan LoadProcessPlan(const std::string& process_name) noexcept {
    ProcessPlan plan;
    // 1. Exact process name match (e.g. com.foo.bar, com.foo.bar:remote, or native binary name)
    const std::string key = (process_name.find('/') != std::string::npos)
        ? BasenameOf(process_name)
        : process_name;
    if (ParseProcessPlanFile(key, false, plan)) {
        return plan;
    }

    // 2. Multi-process App fallback: com.foo.bar:subproc -> com.foo.bar (only all_processes=true patches)
    const std::size_t colon = key.find(':');
    if (colon != std::string::npos) {
        const std::string main_pkg = key.substr(0, colon);
        if (ParseProcessPlanFile(main_pkg, true, plan)) {
            return plan;
        }
    }

    // 3. Safe default for Settings when launched before daemon regenerated target file:
    if (process_name == "com.android.settings") {
        plan.builtin_settings_entry = true;
    }
    return plan;
}

// --- Safe Mode Crash Circuit Breaker (3 crashes within 30s -> skip hotpatches) ---------------

constexpr int64_t kCrashWindowSec = 30;
constexpr std::size_t kCrashThreshold = 3;

bool CheckAndArmCrashGuard(const std::string& process_name, std::string& guard_path_out) noexcept {
    guard_path_out.clear();
    const std::string main_pkg = MainPackageOf(process_name);
    if (main_pkg.empty() || main_pkg.find('.') == std::string::npos || main_pkg.find('/') != std::string::npos) {
        return false;
    }
    const std::string cache_dir = "/data/user/0/" + main_pkg + "/cache";
    struct stat st {};
    if (stat(cache_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }

    const std::string path = cache_dir + "/.wh_crash_guard";
    const int64_t now = BootTimeSeconds();
    std::vector<int64_t> recent;
    std::string raw;
    if (ReadFileToString(path, raw)) {
        std::size_t pos = 0;
        while (pos < raw.size()) {
            std::size_t nl = raw.find('\n', pos);
            if (nl == std::string::npos) nl = raw.size();
            const std::string line = raw.substr(pos, nl - pos);
            pos = nl + 1;
            if (line.empty()) continue;
            const int64_t ts = std::strtoll(line.c_str(), nullptr, 10);
            if (ts > 0 && ts <= now && (now - ts) <= kCrashWindowSec) {
                recent.push_back(ts);
            }
        }
    }

    if (recent.size() >= kCrashThreshold) {
        Log::Print(LogLevel::kWarning, kLogTag,
                   "SAFE MODE: process=%s recorded %zu crashes within %llds; skipping hotpatches",
                   process_name.c_str(), recent.size(), static_cast<long long>(kCrashWindowSec));
        return true;
    }

    recent.push_back(now);
    std::string out;
    for (int64_t ts : recent) {
        out.append(std::to_string(ts));
        out.push_back('\n');
    }
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        static_cast<void>(write(fd, out.data(), out.size()));
        close(fd);
        guard_path_out = path;
    }
    return false;
}

void LoadNativePatches(const std::string& process_name, const ProcessPlan& plan) noexcept {
    for (const auto& p : plan.patches) {
        if (p.native_so.empty()) continue;
        void* handle = dlopen(p.native_so.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            Log::Print(LogLevel::kError, kLogTag, "dlopen patch %s failed: %s",
                       p.native_so.c_str(), dlerror());
            continue;
        }
        auto init_fn = reinterpret_cast<WhitePatchInitFn>(dlsym(handle, "white_patch_init"));
        if (init_fn == nullptr) {
            Log::Print(LogLevel::kError, kLogTag, "patch %s missing white_patch_init", p.id.c_str());
            continue;
        }
        NativePatchContext ctx;
        ctx.process_name = process_name;
        ctx.patch_id = p.id;
        ctx.patch_dir = p.patch_dir;
        for (const auto& f : p.enabled_features) ctx.enabled_features.insert(f);
        g_current_native_ctx = &ctx;

        WhiteHookApi api{};
        api.abi_version = WHITE_HOOK_PATCH_API_VERSION;
        api.process_name = ctx.process_name.c_str();
        api.patch_id = ctx.patch_id.c_str();
        api.patch_dir = ctx.patch_dir.c_str();
        api.hook_symbol = &ApiHookSymbol;
        api.hook_address = &ApiHookAddress;
        api.is_feature_enabled = &ApiIsFeatureEnabled;
        api.log_info = &ApiLogInfo;
        api.find_symbol = &ApiFindSymbol;
        api.find_module_base = &ApiFindModuleBase;
        api.find_pattern = &ApiFindPattern;
        api.hook_symbol_lazy = &ApiHookSymbolLazy;
        api.hook_pattern_lazy = &ApiHookPatternLazy;

        const int rc = init_fn(&api);
        g_current_native_ctx = nullptr;
        Log::Print(LogLevel::kInfo, kLogTag, "native hotpatch id=%s rc=%d", p.id.c_str(), rc);
    }
}

void LoadArtAndDexPatches(JNIEnv* env, jobject app, const std::string& process_name, const ProcessPlan& plan) noexcept {
    bool needs_art = (plan.builtin_settings_entry && process_name == "com.android.settings");
    for (const auto& p : plan.patches) {
        if (!p.dex_path.empty() && !p.dex_entry.empty()) {
            needs_art = true;
            break;
        }
    }
    if (!needs_art) return;

    const ArtHookInitStatus st = ArtHook::Init(env);
    if (st != ArtHookInitStatus::kOk && st != ArtHookInitStatus::kAlreadyInitialized) {
        Log::Print(LogLevel::kError, kLogTag, "ArtHook::Init failed: %s", ArtHookInitStatusName(st));
        return;
    }

    jobject app_loader = GetApplicationClassLoader(env, app);
    if (app_loader == nullptr) return;

    jobject rt_loader = CreateRuntimeDexLoader(env, app_loader);
    if (rt_loader == nullptr) {
        env->DeleteLocalRef(app_loader);
        return;
    }
    g_runtime_dex_loader = env->NewGlobalRef(rt_loader);

    jclass bridge_cls = LoadClassFromLoader(env, rt_loader, kBridgeClassName);
    if (bridge_cls != nullptr) {
        static const JNINativeMethod kMethods[] = {
            {"nativeHookMethod",
             "(Ljava/lang/reflect/Method;Ljava/lang/Object;Ljava/lang/reflect/Method;)Ljava/lang/reflect/Method;",
             reinterpret_cast<void*>(&JniNativeHookMethod)},
            {"nativeDeoptimize", "(Ljava/lang/reflect/Method;)V",
             reinterpret_cast<void*>(&JniNativeDeoptimize)},
            {"nativeHookMember",
             "(Ljava/lang/reflect/Member;Ljava/lang/Object;Ljava/lang/reflect/Method;)Ljava/lang/reflect/Method;",
             reinterpret_cast<void*>(&JniNativeHookMethod)},
            {"nativeDeoptimizeMember", "(Ljava/lang/reflect/Member;)V",
             reinterpret_cast<void*>(&JniNativeDeoptimize)},
        };
        env->RegisterNatives(bridge_cls, kMethods, 4);
        ClearExceptionIfAny(env, "RegisterNatives(WhiteHookBridge)");
    }

    if (plan.builtin_settings_entry && process_name == "com.android.settings") {
        InstallBuiltinSettingsEntry(env, app, app_loader, rt_loader);
    }

    if (bridge_cls != nullptr) {
        jmethodID load_dex_mid = env->GetStaticMethodID(
            bridge_cls, "loadDexPatch",
            "([BLjava/lang/ClassLoader;Ljava/lang/Object;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Z");
        if (!ClearExceptionIfAny(env, "GetStaticMethodID(loadDexPatch)") && load_dex_mid != nullptr) {
            for (const auto& p : plan.patches) {
                if (p.dex_path.empty() || p.dex_entry.empty()) continue;
                std::vector<uint8_t> dex_bytes;
                if (!ReadFileToBytes(p.dex_path, dex_bytes)) {
                    Log::Print(LogLevel::kError, kLogTag, "cannot read dex patch %s", p.dex_path.c_str());
                    continue;
                }
                std::string csv;
                for (std::size_t i = 0; i < p.enabled_features.size(); ++i) {
                    if (i > 0) csv.push_back(',');
                    csv.append(p.enabled_features[i]);
                }
                jbyteArray jdex = env->NewByteArray(static_cast<jsize>(dex_bytes.size()));
                if (jdex == nullptr) continue;
                env->SetByteArrayRegion(jdex, 0, static_cast<jsize>(dex_bytes.size()),
                                        reinterpret_cast<const jbyte*>(dex_bytes.data()));
                jstring jid = env->NewStringUTF(p.id.c_str());
                jstring jentry = env->NewStringUTF(p.dex_entry.c_str());
                jstring jcsv = env->NewStringUTF(csv.c_str());
                jboolean ok = env->CallStaticBooleanMethod(
                    bridge_cls, load_dex_mid, jdex, app_loader, app, jid, jentry, jcsv);
                ClearExceptionIfAny(env, "loadDexPatch");
                env->DeleteLocalRef(jcsv);
                env->DeleteLocalRef(jentry);
                env->DeleteLocalRef(jid);
                env->DeleteLocalRef(jdex);
                Log::Print(LogLevel::kInfo, kLogTag, "dex hotpatch id=%s ok=%d", p.id.c_str(), ok ? 1 : 0);
            }
        }
        env->DeleteLocalRef(bridge_cls);
    }

    env->DeleteLocalRef(rt_loader);
    env->DeleteLocalRef(app_loader);
}

void* AttachWorker(void*) {
    pthread_setname_np(pthread_self(), "white-hook-init");

    // 0. Pure native binary fast path (no ART / JVM loaded, e.g. system/vendor daemon via LD_PRELOAD).
    std::string proc = ReadCmdlineFirstToken();
    if (!proc.empty() && !IsZygoteOrAppProcess(proc)) {
        for (int i = 0; i < 4 && !g_vm_ready.load(std::memory_order_acquire); ++i) {
            usleep(15 * 1000);
        }
        if (!g_vm_ready.load(std::memory_order_acquire) &&
            dlopen("libart.so", RTLD_NOLOAD | RTLD_NOW) == nullptr) {
            const AuthResult auth = VerifyDeviceAuthorization();
            if (!auth.authorized) {
                Log::Print(LogLevel::kWarning, kLogTag,
                           "ID verification denied in native process=%s (%s); all hooks disabled",
                           proc.c_str(), auth.detail.c_str());
                return nullptr;
            }
            const ProcessPlan plan = LoadProcessPlan(proc);
            if (!plan.patches.empty()) {
                Log::Print(LogLevel::kInfo, kLogTag, "native binary mode: proc=%s patches=%zu",
                           proc.c_str(), plan.patches.size());
                LoadNativePatches(proc, plan);
            }
            return nullptr;
        }
    }

    // 1. Wait deterministically until startVm returned AND cmdline switched from app_process64.
    for (int attempt = 0; attempt < 240; ++attempt) {
        proc = ReadCmdlineFirstToken();
        if (!proc.empty() && !IsZygoteOrAppProcess(proc) &&
            g_vm_ready.load(std::memory_order_acquire)) {
            break;
        }
        usleep(attempt < 40 ? 15 * 1000 : 50 * 1000);
    }
    if (proc.empty() || IsZygoteOrAppProcess(proc) ||
        !g_vm_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }

    // 2. PRIORITY #1: In-process WID2 Ed25519 ID verification gate!
    const AuthResult auth = VerifyDeviceAuthorization();
    if (!auth.authorized) {
        Log::Print(LogLevel::kWarning, kLogTag,
                   "ID verification denied in process=%s (%s); all hooks disabled",
                   proc.c_str(), auth.detail.c_str());
        return nullptr;
    }
    Log::Print(LogLevel::kInfo, kLogTag, "ID verified (%s) in process=%s",
               auth.source.c_str(), proc.c_str());

    // 3. Load target plan + Safe Mode crash circuit breaker for hotpatches.
    ProcessPlan plan = LoadProcessPlan(proc);
    std::string crash_guard_path;
    if (!plan.patches.empty()) {
        if (CheckAndArmCrashGuard(proc, crash_guard_path)) {
            // Safe Mode: drop hotpatches on this launch, keep built-in Settings entry usable.
            plan.patches.clear();
        }
    }

    LoadNativePatches(proc, plan);

    // 4. Attach to ART VM and load built-in + DEX hotpatches.
    JavaVM* vm = g_java_vm.load(std::memory_order_acquire);
    if (vm == nullptr) {
        using GetCreatedJavaVmsFn = jint (*)(JavaVM**, jsize, jsize*);
        auto get_vms = reinterpret_cast<GetCreatedJavaVmsFn>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
        if (get_vms == nullptr) {
            if (void* art = dlopen("libart.so", RTLD_NOLOAD | RTLD_NOW)) {
                get_vms = reinterpret_cast<GetCreatedJavaVmsFn>(dlsym(art, "JNI_GetCreatedJavaVMs"));
            }
        }
        if (get_vms != nullptr) {
            for (int attempt = 0; attempt < 50; ++attempt) {
                jsize count = 0;
                if (get_vms(&vm, 1, &count) == JNI_OK && count > 0 && vm != nullptr) break;
                usleep(50 * 1000);
            }
        }
    }
    if (vm == nullptr) {
        Log::Print(LogLevel::kError, kLogTag, "JavaVM unavailable in process=%s", proc.c_str());
        return nullptr;
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) return nullptr;
        attached = true;
    }

    jobject app = nullptr;
    for (int attempt = 0; attempt < 240; ++attempt) {
        app = GetCurrentApplication(env);
        if (app != nullptr) break;
        usleep(attempt < 40 ? 15 * 1000 : 50 * 1000);
    }
    if (app != nullptr) {
        LoadArtAndDexPatches(env, app, proc, plan);
        env->DeleteLocalRef(app);
    }

    if (attached) vm->DetachCurrentThread();

    // 5. If the process survives 5 seconds after hotpatch installation, disarm crash guard.
    if (!crash_guard_path.empty()) {
        sleep(5);
        unlink(crash_guard_path.c_str());
    }
    return nullptr;
}

void StartInstallOnce() noexcept {
    const pid_t self_pid = getpid();
    pid_t expected = -1;
    if (!g_installed_pid.compare_exchange_strong(expected, self_pid, std::memory_order_acq_rel)) {
        if (expected == self_pid) return;
        g_installed_pid.store(self_pid, std::memory_order_release);
    }
    pthread_t thread{};
    if (pthread_create(&thread, nullptr, &AttachWorker, nullptr) == 0) {
        pthread_detach(thread);
    }
}

__attribute__((constructor)) void OnLibraryLoaded() { StartInstallOnce(); }

}  // namespace
}  // namespace white_fw::runtime

EASY_HOOK_SYMBOL(WhiteHookStartVm, "libandroid_runtime.so",
                 "_ZN7android14AndroidRuntime7startVmEPP7_JavaVMPP7_JNIEnvbb", int, void* thiz,
                 JavaVM** vm, JNIEnv** env, bool zygote, bool primary_zygote) {
    const int result = EASY_ORIGINAL(thiz, vm, env, zygote, primary_zygote);
    if (result == 0) {
        if (vm != nullptr && *vm != nullptr) {
            white_fw::runtime::g_java_vm.store(*vm, std::memory_order_release);
        }
        white_fw::runtime::g_vm_ready.store(true, std::memory_order_release);
        white_fw::runtime::StartInstallOnce();
    }
    return result;
}

extern "C" __attribute__((visibility("default"))) jint JNI_OnLoad(JavaVM* vm, void*) {
    if (vm != nullptr) {
        white_fw::runtime::g_java_vm.store(vm, std::memory_order_release);
    }
    white_fw::runtime::g_vm_ready.store(true, std::memory_order_release);
    white_fw::runtime::StartInstallOnce();
    return JNI_VERSION_1_6;
}
