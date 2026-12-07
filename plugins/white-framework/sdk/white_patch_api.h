#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WHITE_HOOK_PATCH_API_VERSION 2U

/**
 * Native patch API v2 passed into hot-update patch shared libraries (`libpatch.so`).
 * Backward-compatible with v1 patches (all v1 fields preserved at identical offsets).
 *
 * A hot-update native patch only needs to export:
 *   extern "C" __attribute__((visibility("default")))
 *   int white_patch_init(const WhiteHookApi* api);
 *
 * Return 0 on success. Patches do NOT need to link Dobby or LSPlant.
 */
typedef struct WhiteHookApi {
    uint32_t abi_version;
    const char* process_name;
    const char* patch_id;
    const char* patch_dir;

    /** Inline-hooks an exported or internal symbol in [module_name] immediately. Returns 1 on success. */
    int (*hook_symbol)(const char* module_name,
                       const char* symbol_name,
                       void* replacement,
                       void** original_out);

    /** Inline-hooks a raw address via EasyHook/Dobby. Returns 1 on success. */
    int (*hook_address)(void* target_address, void* replacement, void** original_out);

    /** Returns 1 if the patch sub-feature [feature_key] is enabled in Advanced Settings, else 0. */
    int (*is_feature_enabled)(const char* feature_key);

    /** Logs an info line under the unified EASY-HOOK log tag. */
    void (*log_info)(const char* tag, const char* fmt, ...);

    /* --- ABI v2 extensions (update-proof & delayed-dlopen native patching) --- */

    /** Resolves an exported or internal symbol in [module_name] without hooking. */
    void* (*find_symbol)(const char* module_name, const char* symbol_name);

    /** Returns the runtime load_bias / base address of [module_name], or 0 if not mapped. */
    uintptr_t (*find_module_base)(const char* module_name);

    /** Scans [module_name] executable segments for a unique IDA byte pattern (e.g. "1F 20 ?? D5"). */
    void* (*find_pattern)(const char* module_name, const char* ida_pattern);

    /**
     * Registers a symbol hook via EasyHook's ModuleWatcher: hooks immediately if [module_name]
     * is loaded, or automatically retries the instant dlopen/android_dlopen_ext loads it.
     */
    int (*hook_symbol_lazy)(const char* module_name,
                            const char* symbol_name,
                            void* replacement,
                            void** original_out);

    /**
     * Registers an IDA pattern hook via EasyHook's ModuleWatcher: survives binary offset shifts
     * across updates and automatically attaches when [module_name] is lazily dlopen'd.
     */
    int (*hook_pattern_lazy)(const char* module_name,
                             const char* ida_pattern,
                             void* replacement,
                             void** original_out);
} WhiteHookApi;

typedef int (*WhitePatchInitFn)(const WhiteHookApi* api);

#ifdef __cplusplus
}
#endif
