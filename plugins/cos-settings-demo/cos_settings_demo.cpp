#include "cos-settings-demo/advanced_settings_hooker_dex.h"

#include "easy_hook/art/art_hook.hpp"
#include "easy_hook/core/log.hpp"
#include "easy_hook/easy_hook.hpp"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <string_view>
#include <unistd.h>

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <jni.h>
#endif

/**
 * ColorOS 系统设置 ART Hook Demo 插件（0 修改 APK + 免 Zygote DT_NEEDED 方案）。
 *
 * 两种加载路径均自动兼容：
 *  1) 主路径（推荐，0 修改 APK）：由独立守护服务 easyhook_inject 在运行时对目标进程
 *     com.android.settings 执行远程 dlopen，本库构造函数立即起短后台线程通过
 *     JNI_GetCreatedJavaVMs + ActivityThread.currentApplication().getClassLoader()
 *     完成 LSPlant 挂钩，并对已打开的设置首页热插「高级设置」卡片；
 *  2) 兼容路径：若经由 System.load 加载，JNI_OnLoad 同样直接生效。
 */

#if defined(__ANDROID__)

namespace easy_user_hooks::cos_settings_demo {
namespace {

using easy::art::ArtHook;
using easy::art::ArtHookInitStatus;
using easy::art::ArtHookInitStatusName;
using easy::core::Log;
using easy::core::LogLevel;

constexpr std::string_view kLogTag = "cos-settings-demo";
constexpr std::string_view kTargetProcess = "com.android.settings";
constexpr const char* kHookerClassName = "org.easyhook.cossettings.AdvancedSettingsHooker";
constexpr const char* kTopLevelClassDot = "com.oplus.settings.feature.homepage.OplusTopLevelSettings";

struct TargetSpec final {
    const char* method_name;
    const char* signature;
    int mode;
};

constexpr TargetSpec kTargets[] = {
    {"onCreate", "(Landroid/os/Bundle;)V", 0},
    {"onPreferenceTreeClick", "(Landroidx/preference/Preference;)Z", 1},
};

constexpr std::size_t kTargetCount = sizeof(kTargets) / sizeof(kTargets[0]);

std::atomic<pid_t> g_installed_pid{-1};
std::atomic<bool> g_vm_ready{false};
jobject g_dex_loader = nullptr;
jobject g_hooker_objects[kTargetCount] = {};

bool ClearExceptionIfAny(JNIEnv* env, const char* stage) noexcept {
    if (!env->ExceptionCheck()) {
        return false;
    }
    Log::Print(LogLevel::kError, kLogTag, "java exception during %s", stage);
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

std::string ReadCmdlineFirstToken() noexcept {
    const int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    char buf[256] = {};
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return {};
    }
    return std::string(buf);
}

jobject GetCurrentApplication(JNIEnv* env) noexcept {
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (ClearExceptionIfAny(env, "FindClass(ActivityThread)") || at_cls == nullptr) {
        return nullptr;
    }
    jmethodID cur_app_mid =
        env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
    if (ClearExceptionIfAny(env, "GetStaticMethodID(currentApplication)") ||
        cur_app_mid == nullptr) {
        env->DeleteLocalRef(at_cls);
        return nullptr;
    }
    jobject app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
    env->DeleteLocalRef(at_cls);
    if (ClearExceptionIfAny(env, "CallStaticObjectMethod(currentApplication)")) {
        return nullptr;
    }
    return app;
}

jobject GetApplicationClassLoader(JNIEnv* env, jobject app) noexcept {
    jclass ctx_cls = env->FindClass("android/content/Context");
    if (ClearExceptionIfAny(env, "FindClass(Context)") || ctx_cls == nullptr) {
        return nullptr;
    }
    jmethodID get_cl = env->GetMethodID(ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    env->DeleteLocalRef(ctx_cls);
    if (ClearExceptionIfAny(env, "GetMethodID(getClassLoader)") || get_cl == nullptr) {
        return nullptr;
    }
    jobject loader = env->CallObjectMethod(app, get_cl);
    if (ClearExceptionIfAny(env, "CallObjectMethod(getClassLoader)")) {
        return nullptr;
    }
    return loader;
}

jclass LoadClassFromLoader(JNIEnv* env, jobject loader, const char* dot_name) noexcept {
    jclass cl_cls = env->FindClass("java/lang/ClassLoader");
    if (ClearExceptionIfAny(env, "FindClass(ClassLoader)") || cl_cls == nullptr) {
        return nullptr;
    }
    jmethodID load_mid =
        env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    env->DeleteLocalRef(cl_cls);
    if (ClearExceptionIfAny(env, "GetMethodID(loadClass)") || load_mid == nullptr) {
        return nullptr;
    }
    jstring jname = env->NewStringUTF(dot_name);
    jobject loaded = env->CallObjectMethod(loader, load_mid, jname);
    env->DeleteLocalRef(jname);
    if (ClearExceptionIfAny(env, dot_name) || loaded == nullptr) {
        return nullptr;
    }
    return static_cast<jclass>(loaded);
}

jclass LoadHookerClass(JNIEnv* env, jobject parent_loader) noexcept {
    jobject dex_buf = env->NewDirectByteBuffer(
        const_cast<unsigned char*>(kAdvancedSettingsHookerDex),
        static_cast<jlong>(kAdvancedSettingsHookerDexSize));
    if (ClearExceptionIfAny(env, "NewDirectByteBuffer") || dex_buf == nullptr) {
        return nullptr;
    }

    jclass loader_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (ClearExceptionIfAny(env, "FindClass(InMemoryDexClassLoader)") || loader_cls == nullptr) {
        env->DeleteLocalRef(dex_buf);
        return nullptr;
    }

    jmethodID ctor = env->GetMethodID(loader_cls, "<init>",
                                      "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    jmethodID load_class =
        env->GetMethodID(loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (ClearExceptionIfAny(env, "GetMethodID(InMemoryDexClassLoader)") || ctor == nullptr ||
        load_class == nullptr) {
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

    jobject dex_loader_global = env->NewGlobalRef(loader);

    jstring class_name = env->NewStringUTF(kHookerClassName);
    jobject loaded = env->CallObjectMethod(loader, load_class, class_name);
    env->DeleteLocalRef(class_name);
    env->DeleteLocalRef(loader);
    if (ClearExceptionIfAny(env, "loadClass(AdvancedSettingsHooker)") || loaded == nullptr) {
        if (dex_loader_global != nullptr) {
            env->DeleteGlobalRef(dex_loader_global);
        }
        return nullptr;
    }
    g_dex_loader = dex_loader_global;
    return static_cast<jclass>(loaded);
}

bool InstallHooks(JNIEnv* env, jobject app) noexcept {
    const ArtHookInitStatus init_status = ArtHook::Init(env);
    if (init_status != ArtHookInitStatus::kOk &&
        init_status != ArtHookInitStatus::kAlreadyInitialized) {
        Log::Print(LogLevel::kError, kLogTag, "ArtHook::Init failed status=%s",
                   ArtHookInitStatusName(init_status));
        return false;
    }

    jobject app_loader = GetApplicationClassLoader(env, app);
    if (app_loader == nullptr) {
        Log::Print(LogLevel::kError, kLogTag, "failed to get Settings ClassLoader");
        return false;
    }

    jclass top_level_cls = LoadClassFromLoader(env, app_loader, kTopLevelClassDot);
    if (top_level_cls == nullptr) {
        Log::Print(LogLevel::kError, kLogTag, "OplusTopLevelSettings not found via app loader");
        env->DeleteLocalRef(app_loader);
        return false;
    }

    jclass hooker_cls = LoadHookerClass(env, app_loader);
    env->DeleteLocalRef(app_loader);
    if (hooker_cls == nullptr) {
        env->DeleteLocalRef(top_level_cls);
        return false;
    }

    jmethodID hooker_ctor = env->GetMethodID(hooker_cls, "<init>", "()V");
    jmethodID callback_mid =
        env->GetMethodID(hooker_cls, "callback", "([Ljava/lang/Object;)Ljava/lang/Object;");
    jfieldID backup_fid = env->GetFieldID(hooker_cls, "backup", "Ljava/lang/reflect/Method;");
    jfieldID mode_fid = env->GetFieldID(hooker_cls, "mode", "I");
    if (ClearExceptionIfAny(env, "GetHookerMembers") || hooker_ctor == nullptr ||
        callback_mid == nullptr || backup_fid == nullptr || mode_fid == nullptr) {
        env->DeleteLocalRef(hooker_cls);
        env->DeleteLocalRef(top_level_cls);
        return false;
    }

    jobject callback_reflected = env->ToReflectedMethod(hooker_cls, callback_mid, JNI_FALSE);
    if (ClearExceptionIfAny(env, "ToReflectedMethod(callback)") || callback_reflected == nullptr) {
        env->DeleteLocalRef(hooker_cls);
        env->DeleteLocalRef(top_level_cls);
        return false;
    }

    std::size_t hooked = 0;
    for (std::size_t i = 0; i < kTargetCount; ++i) {
        const TargetSpec& spec = kTargets[i];
        jmethodID target_mid = env->GetMethodID(top_level_cls, spec.method_name, spec.signature);
        if (ClearExceptionIfAny(env, spec.method_name) || target_mid == nullptr) {
            Log::Print(LogLevel::kError, kLogTag, "target method missing: %s%s", spec.method_name,
                       spec.signature);
            continue;
        }

        jobject target_reflected = env->ToReflectedMethod(top_level_cls, target_mid, JNI_FALSE);
        if (ClearExceptionIfAny(env, "ToReflectedMethod(target)") || target_reflected == nullptr) {
            continue;
        }

        jobject hooker_local = env->NewObject(hooker_cls, hooker_ctor);
        if (ClearExceptionIfAny(env, "NewObject(hooker)") || hooker_local == nullptr) {
            env->DeleteLocalRef(target_reflected);
            continue;
        }
        env->SetIntField(hooker_local, mode_fid, spec.mode);

        jobject hooker_global = env->NewGlobalRef(hooker_local);
        env->DeleteLocalRef(hooker_local);

        jobject backup = ArtHook::HookMethod(env, target_reflected, hooker_global, callback_reflected);
        if (ClearExceptionIfAny(env, "HookMethod") || backup == nullptr) {
            Log::Print(LogLevel::kError, kLogTag, "HookMethod failed: %s%s", spec.method_name,
                       spec.signature);
            env->DeleteGlobalRef(hooker_global);
            env->DeleteLocalRef(target_reflected);
            continue;
        }

        env->SetObjectField(hooker_global, backup_fid, backup);
        g_hooker_objects[i] = hooker_global;

        const bool deopt = ArtHook::Deoptimize(env, target_reflected);
        ClearExceptionIfAny(env, "Deoptimize");
        // LSPlant::Hook 返回的 backup 是 GlobalRef，必须按实际引用类型释放。
        if (env->GetObjectRefType(backup) == JNIGlobalRefType) {
            env->DeleteGlobalRef(backup);
        } else {
            env->DeleteLocalRef(backup);
        }
        env->DeleteLocalRef(target_reflected);

        ++hooked;
        Log::Print(LogLevel::kInfo, kLogTag, "hooked OplusTopLevelSettings.%s%s (deopt=%d)",
                   spec.method_name, spec.signature, deopt ? 1 : 0);
    }

    if (hooked > 0) {
        jmethodID hot_inject_mid = env->GetStaticMethodID(
            hooker_cls, "tryInjectIntoRunningHomepage", "(Ljava/lang/Object;)V");
        if (!ClearExceptionIfAny(env, "GetStaticMethodID(tryInjectIntoRunningHomepage)") &&
            hot_inject_mid != nullptr) {
            env->CallStaticVoidMethod(hooker_cls, hot_inject_mid, app);
            ClearExceptionIfAny(env, "tryInjectIntoRunningHomepage");
        }
    }

    env->DeleteLocalRef(callback_reflected);
    env->DeleteLocalRef(hooker_cls);
    env->DeleteLocalRef(top_level_cls);

    Log::Print(LogLevel::kInfo, kLogTag, "install finished: hooked=%zu/%zu", hooked, kTargetCount);
    return hooked == kTargetCount;
}

void* AttachWorker(void*) {
    pthread_setname_np(pthread_self(), "white-hook-init");

    // 确定性时序：必须等待 AndroidRuntime::startVm() 返回（由下方 EasyHook 原生钩子置位
    // g_vm_ready）且 /proc/self/cmdline 为目标包名，彻底杜绝 ART main_thread_group_ 未就绪竞态。
    bool matched_target = false;
    for (int attempt = 0; attempt < 240; ++attempt) {
        const std::string proc = ReadCmdlineFirstToken();
        if (proc == kTargetProcess) {
            if (g_vm_ready.load(std::memory_order_acquire)) {
                matched_target = true;
                break;
            }
        } else if (proc != "/system/bin/app_process64" && proc != "app_process64" && !proc.empty()) {
            Log::Print(LogLevel::kInfo, kLogTag, "abort worker for non-target process=%s",
                       proc.c_str());
            return nullptr;
        }
        usleep(attempt < 40 ? 15 * 1000 : 50 * 1000);
    }
    if (!matched_target) {
        Log::Print(LogLevel::kWarning, kLogTag, "timed out waiting for vm_ready & cmdline=%s",
                   kTargetProcess.data());
        return nullptr;
    }

    using GetCreatedJavaVmsFn = jint (*)(JavaVM**, jsize, jsize*);
    auto get_vms = reinterpret_cast<GetCreatedJavaVmsFn>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
    if (get_vms == nullptr) {
        void* art = dlopen("libart.so", RTLD_NOLOAD | RTLD_NOW);
        if (art != nullptr) {
            get_vms = reinterpret_cast<GetCreatedJavaVmsFn>(dlsym(art, "JNI_GetCreatedJavaVMs"));
        }
    }
    if (get_vms == nullptr) {
        Log::Print(LogLevel::kError, kLogTag, "JNI_GetCreatedJavaVMs unavailable");
        return nullptr;
    }

    JavaVM* vm = nullptr;
    for (int attempt = 0; attempt < 50; ++attempt) {
        jsize count = 0;
        if (get_vms(&vm, 1, &count) == JNI_OK && count > 0 && vm != nullptr) {
            break;
        }
        usleep(50 * 1000);
    }
    if (vm == nullptr) {
        Log::Print(LogLevel::kError, kLogTag, "timed out waiting for JavaVM");
        return nullptr;
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            Log::Print(LogLevel::kError, kLogTag, "AttachCurrentThread failed");
            return nullptr;
        }
        attached = true;
    }

    jobject app = nullptr;
    for (int attempt = 0; attempt < 240; ++attempt) {
        app = GetCurrentApplication(env);
        if (app != nullptr) {
            break;
        }
        usleep(attempt < 40 ? 10 * 1000 : 50 * 1000);
    }

    if (app != nullptr) {
        InstallHooks(env, app);
        env->DeleteLocalRef(app);
    } else {
        Log::Print(LogLevel::kError, kLogTag, "timed out waiting for currentApplication");
    }

    if (attached) {
        vm->DetachCurrentThread();
    }
    return nullptr;
}

void StartInstallOnce() noexcept {
    const std::string proc = ReadCmdlineFirstToken();
    // wrap.<pkg> + LD_PRELOAD 触发 constructor 时，WrapperInit 尚未调用 setArgV0，
    // 此时 /proc/self/cmdline 仍为 /system/bin/app_process64；真正的包名在 AttachWorker
    // 等到 ActivityThread.currentApplication() 就绪后再校验。
    if (proc != kTargetProcess && proc != "/system/bin/app_process64" && proc != "app_process64") {
        Log::Print(LogLevel::kInfo, kLogTag, "skip non-target process=%s", proc.c_str());
        return;
    }

    const pid_t self_pid = getpid();
    pid_t expected = -1;
    if (!g_installed_pid.compare_exchange_strong(expected, self_pid, std::memory_order_acq_rel)) {
        if (expected == self_pid) {
            return;
        }
        g_installed_pid.store(self_pid, std::memory_order_release);
    }

    pthread_t thread{};
    if (pthread_create(&thread, nullptr, &AttachWorker, nullptr) == 0) {
        pthread_detach(thread);
        Log::Print(LogLevel::kInfo, kLogTag, "spawned runtime ART hook worker in pid=%d",
                   static_cast<int>(self_pid));
    } else {
        Log::Print(LogLevel::kError, kLogTag, "pthread_create failed");
    }
}

__attribute__((constructor)) void OnLibraryLoaded() { StartInstallOnce(); }

}  // namespace
}  // namespace easy_user_hooks::cos_settings_demo

/**
 * 原生钩子：拦截 AndroidRuntime::startVm 返回点。
 * startVm 返回 0 标志着 art::Runtime::Start() 与 main_thread_group_ 已 100% 初始化完成，
 * 此时唤醒 ART Hook 线程绝对安全，无任何竞态与轮询猜测。
 */
EASY_HOOK_SYMBOL(CosSettingsStartVm, "libandroid_runtime.so",
                 "_ZN7android14AndroidRuntime7startVmEPP7_JavaVMPP7_JNIEnvbb", int, void* thiz,
                 JavaVM** vm, JNIEnv** env, bool zygote, bool primary_zygote) {
    const int result = EASY_ORIGINAL(thiz, vm, env, zygote, primary_zygote);
    if (result == 0) {
        easy_user_hooks::cos_settings_demo::g_vm_ready.store(true, std::memory_order_release);
        easy_user_hooks::cos_settings_demo::StartInstallOnce();
    }
    return result;
}

extern "C" __attribute__((visibility("default"))) jint JNI_OnLoad(JavaVM*, void*) {
    easy_user_hooks::cos_settings_demo::g_vm_ready.store(true, std::memory_order_release);
    easy_user_hooks::cos_settings_demo::StartInstallOnce();
    return JNI_VERSION_1_6;
}

#endif  // defined(__ANDROID__)
