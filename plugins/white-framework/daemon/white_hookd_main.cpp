#include "../common/mini_json.hpp"
#include "../common/mini_zip.hpp"
#include "../common/wid2_verifier.hpp"

#include "white_load_charge/charger_bridge.hpp"
#include "white_load_charge/common.hpp"
#include "white_load_charge/horae_bridge.hpp"

#include <android/log.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace white_fw::daemon {
namespace {

constexpr const char* kTag = "white_hookd";
constexpr const char* kSystemLibSelinuxCtx = "u:object_r:system_lib_file:s0";
constexpr const char* kSystemFileSelinuxCtx = "u:object_r:system_file:s0";
constexpr const char* kDefaultFp8300Base = "/dev/fp8300";
constexpr const char* kChargeRefreshProp = "persist.sys.charge_refresh";
constexpr const char* kManagedTargetsStatePath = "/data/easyhook/runtime/managed_targets.txt";
constexpr const char* kAllowedIpcPackage = "com.white.tools";
constexpr uint16_t kIpcPort = 47921;

void LogI(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void LogE(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void LogI(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, kTag, fmt, ap);
    va_end(ap);
}

void LogE(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_ERROR, kTag, fmt, ap);
    va_end(ap);
}

int64_t BootTimeSeconds() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec);
}

bool EnsureDir(const std::string& path, mode_t mode) {
    if (path.empty() || path[0] != '/') return false;
    std::string cur;
    for (std::size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] != '/' && i + 1 != path.size()) continue;
        if (cur.size() == 1) continue;
        if (cur.back() == '/') cur.pop_back();
        const int rc = mkdir(cur.c_str(), mode);
        if (rc == 0) {
            // Only chmod directories we newly created; NEVER clobber existing
            // system root directories like /data (0771) or /dev!
            chmod(cur.c_str(), mode);
        } else if (errno != EEXIST) {
            return false;
        }
        if (i + 1 != path.size()) cur.push_back('/');
    }
    return true;
}

bool ReadBytes(const std::string& path, std::vector<uint8_t>& out, std::size_t max_bytes = 32U * 1024U * 1024U) {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uint8_t buf[8192];
    while (out.size() < max_bytes) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) out.insert(out.end(), buf, buf + n);
        else if (n == 0) break;
        else if (errno != EINTR) {
            close(fd);
            out.clear();
            return false;
        }
    }
    close(fd);
    return true;
}

bool ReadText(const std::string& path, std::string& out) {
    std::vector<uint8_t> b;
    if (!ReadBytes(path, b, 1024U * 1024U)) return false;
    out.assign(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
}

bool WriteBytesAtomic(const std::string& path, const uint8_t* data, std::size_t len, mode_t mode) {
    const std::string tmp = path + ".tmp." + std::to_string(getpid());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    std::size_t written = 0;
    while (written < len) {
        const ssize_t n = write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp.c_str());
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    fchmod(fd, mode);
    fsync(fd);
    close(fd);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool WriteTextAtomic(const std::string& path, std::string_view text, mode_t mode = 0644) {
    return WriteBytesAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size(), mode);
}

void RemoveRecursive(const std::string& path) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR* d = opendir(path.c_str())) {
            struct dirent* ent = nullptr;
            while ((ent = readdir(d)) != nullptr) {
                if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
                RemoveRecursive(path + "/" + ent->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

void ChownRecursive(const std::string& path, uid_t uid, gid_t gid) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) return;
    lchown(path.c_str(), uid, gid);
    if (S_ISDIR(st.st_mode)) {
        if (DIR* d = opendir(path.c_str())) {
            struct dirent* ent = nullptr;
            while ((ent = readdir(d)) != nullptr) {
                if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
                ChownRecursive(path + "/" + ent->d_name, uid, gid);
            }
            closedir(d);
        }
    }
}

void SetSelinuxContext(const std::string& path, const char* ctx) {
    setxattr(path.c_str(), "security.selinux", ctx, std::strlen(ctx) + 1, 0);
}

void EnsureStageTmpfs() {
    EnsureDir(kStageLibRoot, 0755);
    // Check /proc/mounts for /mnt/eh_lib
    std::string mounts;
    if (ReadText("/proc/mounts", mounts) && mounts.find(kStageLibRoot) == std::string::npos) {
        if (mount("tmpfs", kStageLibRoot, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") == 0) {
            SetSelinuxContext(kStageLibRoot, kSystemLibSelinuxCtx);
        }
    }
    EnsureDir(std::string(kStageLibRoot) + "/patches", 0755);
    SetSelinuxContext(std::string(kStageLibRoot) + "/patches", kSystemLibSelinuxCtx);
    EnsureDir(std::string(kStageLibRoot) + "/helpers", 0755);
    SetSelinuxContext(std::string(kStageLibRoot) + "/helpers", kSystemFileSelinuxCtx);
    EnsureDir(kStagedTargetsDir, 0755);
    SetSelinuxContext(kStagedTargetsDir, kSystemLibSelinuxCtx);
    EnsureDir(std::string(kStageLibRoot) + "/id", 0755);
    SetSelinuxContext(std::string(kStageLibRoot) + "/id", kSystemLibSelinuxCtx);
}

void EnsureDataLayout() {
    EnsureDir(kDataRoot, 0755);
    EnsureDir(std::string(kDataRoot) + "/id", 0755);
    EnsureDir(kPatchesDir, 0755);
    EnsureDir(kRuntimeDir, 0755);
    EnsureDir(kRuntimeTargetsDir, 0755);
}

bool IsSafeId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return id.find("..") == std::string::npos;
}

bool IsSafePkg(const std::string& pkg) {
    if (pkg.empty() || pkg.size() > 128) return false;
    for (char c : pkg) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == ':' || c == '-')) {
            return false;
        }
    }
    return pkg.find("..") == std::string::npos;
}

// --- Native Helper Process Manager (daemon-managed signed helper binaries) -------------------

struct DesiredHelper {
    std::string key;
    std::string patch_id;
    std::string patch_dir;
    std::string staged_bin;
    std::string signature_key;  // binary_sha256 + "|" + features_csv + "|" + joined_args
    std::string features_csv;
    std::vector<std::string> args;
    bool restart_on_exit = false;
};

struct RunningHelper {
    pid_t pid = -1;
    std::string signature_key;
    int64_t last_launch_sec = 0;
    bool exited = false;
};

class HelperManager {
public:
    void ReapExited() {
        int st = 0;
        pid_t pid = -1;
        while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
            for (auto& [k, rh] : running_) {
                if (rh.pid == pid) {
                    rh.pid = -1;
                    rh.exited = true;
                    LogI("native_helper %s exited (status=%d)", k.c_str(), st);
                    break;
                }
            }
        }
    }

    void ReapAndRespawn() {
        ReapExited();
        const int64_t now = BootTimeSeconds();
        for (const auto& [k, dh] : last_desired_) {
            if (!dh.restart_on_exit) continue;
            auto rit = running_.find(k);
            if (rit != running_.end() && rit->second.pid > 0) continue;
            if (rit != running_.end() && (now - rit->second.last_launch_sec) < 5) continue;
            const pid_t child = SpawnHelper(dh);
            if (child > 0) {
                RunningHelper rh;
                rh.pid = child;
                rh.signature_key = dh.signature_key;
                rh.last_launch_sec = now;
                rh.exited = false;
                running_[k] = rh;
                LogI("restarted native_helper %s pid=%d", k.c_str(), static_cast<int>(child));
            }
        }
    }

    void Reconcile(const std::map<std::string, DesiredHelper>& desired) {
        last_desired_ = desired;
        ReapExited();

        // 1. Stop helpers removed from desired or whose binary/config changed.
        for (auto it = running_.begin(); it != running_.end(); ) {
            auto dit = desired.find(it->first);
            const bool keep = (dit != desired.end() && dit->second.signature_key == it->second.signature_key);
            if (!keep) {
                if (it->second.pid > 0) {
                    LogI("stopping native_helper %s pid=%d", it->first.c_str(), static_cast<int>(it->second.pid));
                    kill(it->second.pid, SIGTERM);
                }
                it = running_.erase(it);
            } else {
                ++it;
            }
        }

        // 2. Spawn missing or restartable helpers.
        const int64_t now = BootTimeSeconds();
        for (const auto& [k, dh] : desired) {
            auto rit = running_.find(k);
            if (rit != running_.end()) {
                if (rit->second.pid > 0) continue;  // Still running
                if (!dh.restart_on_exit) continue;  // One-shot already ran for this signature_key
                if (now - rit->second.last_launch_sec < 5) continue;  // Backoff
            }
            const pid_t child = SpawnHelper(dh);
            if (child > 0) {
                RunningHelper rh;
                rh.pid = child;
                rh.signature_key = dh.signature_key;
                rh.last_launch_sec = now;
                rh.exited = false;
                running_[k] = rh;
                LogI("started native_helper %s pid=%d bin=%s", k.c_str(), static_cast<int>(child), dh.staged_bin.c_str());
            }
        }
    }

    void StopAll() {
        for (auto& [k, rh] : running_) {
            if (rh.pid > 0) {
                kill(rh.pid, SIGTERM);
            }
        }
        usleep(100 * 1000);
        ReapExited();
        running_.clear();
    }

private:
    static pid_t SpawnHelper(const DesiredHelper& dh) {
        const pid_t pid = fork();
        if (pid != 0) return pid;

        // Child process: reset signal mask so helper receives SIGTERM/SIGINT normally.
        sigset_t empty;
        sigemptyset(&empty);
        pthread_sigmask(SIG_SETMASK, &empty, nullptr);

        const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }

        setenv("WHITE_PATCH_ID", dh.patch_id.c_str(), 1);
        setenv("WHITE_PATCH_DIR", dh.patch_dir.c_str(), 1);
        setenv("WHITE_ENABLED_FEATURES", dh.features_csv.c_str(), 1);

        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(dh.staged_bin.c_str()));
        for (const auto& a : dh.args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);
        execv(dh.staged_bin.c_str(), argv.data());
        _exit(127);
    }

    std::map<std::string, DesiredHelper> last_desired_;
    std::map<std::string, RunningHelper> running_;
};

// --- Config Model ----------------------------------------------------------------------------

JsonValue DefaultConfig() {
    JsonValue cfg = JsonValue::Object();
    JsonValue feats = JsonValue::Object();
    feats.obj_val["settings_advanced_entry"] = JsonValue::Bool(true);
    feats.obj_val["kernel_charger_direct"] = JsonValue::Bool(true);
    cfg.obj_val["features"] = std::move(feats);
    cfg.obj_val["patches"] = JsonValue::Object();
    return cfg;
}

JsonValue LoadConfig() {
    std::string raw;
    JsonValue cfg;
    if (ReadText(kConfigPath, raw) && JsonParser::Parse(raw, cfg) && cfg.IsObject()) {
        if (!cfg.Get("features") || !cfg.Get("features")->IsObject()) {
            cfg.obj_val["features"] = DefaultConfig().obj_val["features"];
        }
        if (!cfg.Get("patches") || !cfg.Get("patches")->IsObject()) {
            cfg.obj_val["patches"] = JsonValue::Object();
        }
        return cfg;
    }
    cfg = DefaultConfig();
    WriteTextAtomic(kConfigPath, cfg.Dump() + "\n", 0644);
    return cfg;
}

bool SaveConfig(const JsonValue& cfg) {
    EnsureDataLayout();
    return WriteTextAtomic(kConfigPath, cfg.Dump() + "\n", 0644);
}

bool IsBuiltinFeatureEnabled(const JsonValue& cfg, const std::string& key, bool def) {
    const JsonValue* feats = cfg.Get("features");
    return feats ? feats->GetBool(key, def) : def;
}

// --- Installed Patch Inspection & Ed25519 Verification ---------------------------------------

struct VerifiedPatch {
    std::string id;
    std::string dir;
    JsonValue manifest;
    bool signature_ok = false;
    std::string verify_error;
};

bool VerifyPatchDirectory(const std::string& patch_dir, VerifiedPatch& out) {
    out.dir = patch_dir;
    std::vector<uint8_t> manifest_bytes;
    std::vector<uint8_t> sig_bytes;
    if (!ReadBytes(patch_dir + "/manifest.json", manifest_bytes, 512 * 1024)) {
        out.verify_error = "manifest_missing";
        return false;
    }
    if (!ReadBytes(patch_dir + "/manifest.sig", sig_bytes, 1024) || sig_bytes.size() != 64) {
        out.verify_error = "signature_missing_or_invalid_len";
        return false;
    }
    if (!VerifyEd25519Detached(manifest_bytes.data(), manifest_bytes.size(), sig_bytes.data())) {
        out.verify_error = "ed25519_signature_invalid";
        return false;
    }

    std::string manifest_str(reinterpret_cast<const char*>(manifest_bytes.data()), manifest_bytes.size());
    if (!JsonParser::Parse(manifest_str, out.manifest) || !out.manifest.IsObject()) {
        out.verify_error = "manifest_json_invalid";
        return false;
    }
    out.id = out.manifest.GetString("id");
    if (!IsSafeId(out.id)) {
        out.verify_error = "invalid_patch_id";
        return false;
    }

    // Verify SHA-256 of every listed file in files_sha256.
    if (const JsonValue* hashes = out.manifest.Get("files_sha256"); hashes && hashes->IsObject()) {
        for (const auto& [rel, expected] : hashes->obj_val) {
            if (!expected.IsString() || rel.find("..") != std::string::npos || rel.empty() || rel[0] == '/') {
                out.verify_error = "unsafe_hash_entry";
                return false;
            }
            std::vector<uint8_t> fbytes;
            if (!ReadBytes(patch_dir + "/" + rel, fbytes)) {
                out.verify_error = "missing_file:" + rel;
                return false;
            }
            const std::string actual = ComputeSha256Hex(fbytes.data(), fbytes.size());
            if (actual != expected.str_val) {
                out.verify_error = "sha256_mismatch:" + rel;
                return false;
            }
        }
    }

    out.signature_ok = true;
    out.verify_error.clear();
    return true;
}

std::vector<VerifiedPatch> ScanInstalledPatches() {
    std::vector<VerifiedPatch> list;
    DIR* dir = opendir(kPatchesDir);
    if (!dir) return list;
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        const std::string pdir = std::string(kPatchesDir) + "/" + ent->d_name;
        struct stat st {};
        if (stat(pdir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        VerifiedPatch vp;
        vp.id = ent->d_name;
        VerifyPatchDirectory(pdir, vp);
        list.push_back(std::move(vp));
    }
    closedir(dir);
    std::sort(list.begin(), list.end(), [](const VerifiedPatch& a, const VerifiedPatch& b) {
        return a.id < b.id;
    });
    return list;
}

// --- Target Reconciliation (wrap.<pkg>, /mnt/eh_lib, /data/easyhook/runtime) -----------------

std::set<std::string> ReadPreviouslyManagedTargets() {
    std::set<std::string> s;
    std::string raw;
    if (!ReadText(kManagedTargetsStatePath, raw)) return s;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        std::string line = raw.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (IsSafePkg(line)) s.insert(line);
        pos = nl + 1;
    }
    return s;
}

void WriteManagedTargets(const std::set<std::string>& targets) {
    std::string out;
    for (const auto& t : targets) {
        out.append(t);
        out.push_back('\n');
    }
    WriteTextAtomic(kManagedTargetsStatePath, out, 0644);
}

void ClearAllTargetFiles() {
    auto clear_dir = [](const char* dir_path) {
        DIR* d = opendir(dir_path);
        if (!d) return;
        struct dirent* ent = nullptr;
        while ((ent = readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            unlink((std::string(dir_path) + "/" + ent->d_name).c_str());
        }
        closedir(d);
    };
    clear_dir(kRuntimeTargetsDir);
    clear_dir(kStagedTargetsDir);
}

std::string ResolveRuntimeSoPath() {
    if (access(kFrameworkSoPath, R_OK) == 0) {
        return kFrameworkSoPath;
    }
    // Hot-reload testing path in tmpfs (/mnt/eh_lib/libwhite_hook.so)
    if (access(kStagedFrameworkSoPath, R_OK) == 0) {
        return kStagedFrameworkSoPath;
    }
    // Compatibility fallback if system_ext still carries libeasyhook_settings.so
    if (access("/system_ext/lib64/libeasyhook_settings.so", R_OK) == 0) {
        return "/system_ext/lib64/libeasyhook_settings.so";
    }
    return kFrameworkSoPath;
}

void ApplyKernelRulesFile(const std::string& rules_path) {
    std::string raw;
    JsonValue root;
    if (!ReadText(rules_path, raw) || !JsonParser::Parse(raw, root) || !root.IsObject()) return;
    if (const JsonValue* props = root.Get("setprop"); props && props->IsObject()) {
        for (const auto& [k, v] : props->obj_val) {
            if (v.IsString()) {
                white_load_charge::SetProperty(k, v.str_val);
            }
        }
    }
    if (const JsonValue* writes = root.Get("sysfs_write"); writes && writes->IsObject()) {
        for (const auto& [k, v] : writes->obj_val) {
            if (v.IsString() && k.rfind("/sys/", 0) == 0) {
                white_load_charge::WriteExistingTextFile(k, v.str_val);
            }
        }
    }
}

void ReconcileAndWriteStatus(const AuthResult& auth,
                             const JsonValue& cfg,
                             int64_t grace_remaining_sec,
                             HelperManager* helper_mgr = nullptr) {
    EnsureDataLayout();
    const std::set<std::string> prev_targets = ReadPreviouslyManagedTargets();
    std::set<std::string> active_targets;
    std::map<std::string, DesiredHelper> desired_helpers;
    ClearAllTargetFiles();

    const std::vector<VerifiedPatch> installed_patches = ScanInstalledPatches();

    if (!auth.authorized) {
        // PRIORITY #1: ID NOT AUTHORIZED -> Disable ALL hooks, helpers & hotpatches immediately!
        for (const auto& pkg : prev_targets) {
            white_load_charge::SetProperty("wrap." + pkg, "");
        }
        white_load_charge::SetProperty("wrap.com.android.settings", "");
        unlink(kStagedIdPath);
        unlink(kStagedSerialPath);
        RemoveRecursive(std::string(kStageLibRoot) + "/patches");
        RemoveRecursive(std::string(kStageLibRoot) + "/helpers");
        if (helper_mgr != nullptr) {
            helper_mgr->Reconcile(desired_helpers);
        }
        WriteManagedTargets({});
    } else {
        EnsureStageTmpfs();
        // Mirror verified serial & imported dont_crack into SELinux-readable tmpfs
        if (!auth.serial.empty()) {
            if (WriteTextAtomic(kStagedSerialPath, auth.serial + "\n", 0644)) {
                SetSelinuxContext(kStagedSerialPath, kSystemLibSelinuxCtx);
            }
        }
        std::vector<uint8_t> id_bytes;
        if (ReadBytes(kImportedIdPath, id_bytes, 128 * 1024)) {
            if (WriteBytesAtomic(kStagedIdPath, id_bytes.data(), id_bytes.size(), 0644)) {
                SetSelinuxContext(kStagedIdPath, kSystemLibSelinuxCtx);
            }
        } else {
            unlink(kStagedIdPath);
        }

        const std::string rt_so = ResolveRuntimeSoPath();
        const std::string wrap_val = "LD_PRELOAD=" + rt_so;

        // Per-package/process target JSON builder
        std::map<std::string, JsonValue> target_plans;
        std::set<std::string> wrap_targets;

        auto ensure_plan = [&](const std::string& pkg) -> JsonValue& {
            auto it = target_plans.find(pkg);
            if (it == target_plans.end()) {
                JsonValue p = JsonValue::Object();
                p.obj_val["process"] = JsonValue::String(pkg);
                p.obj_val["builtin_settings_entry"] = JsonValue::Bool(false);
                p.obj_val["patches"] = JsonValue::Array();
                it = target_plans.emplace(pkg, std::move(p)).first;
            }
            return it->second;
        };

        // 1) Built-in Settings Advanced Entry
        if (IsBuiltinFeatureEnabled(cfg, "settings_advanced_entry", true)) {
            ensure_plan("com.android.settings").obj_val["builtin_settings_entry"] = JsonValue::Bool(true);
            active_targets.insert("com.android.settings");
            wrap_targets.insert("com.android.settings");
        }

        // 2) Enabled & Ed25519-verified Hot-Update Patches
        const JsonValue* patches_cfg = cfg.Get("patches");
        for (const auto& vp : installed_patches) {
            if (!vp.signature_ok) continue;
            const JsonValue* pcfg = patches_cfg ? patches_cfg->Get(vp.id) : nullptr;
            const bool patch_enabled = pcfg ? pcfg->GetBool("enabled", true) : true;
            if (!patch_enabled) continue;

            // Collect enabled sub-features for this patch
            const JsonValue* fcfg = pcfg ? pcfg->Get("features") : nullptr;
            JsonValue enabled_feats_arr = JsonValue::Array();
            std::string enabled_feats_csv;
            if (const JsonValue* mfeats = vp.manifest.Get("features"); mfeats && mfeats->IsArray()) {
                for (const auto& mf : mfeats->arr_val) {
                    const std::string fkey = mf.GetString("key");
                    if (fkey.empty()) continue;
                    const bool def_en = mf.GetBool("default_enabled", true);
                    const bool en = fcfg ? fcfg->GetBool(fkey, def_en) : def_en;
                    if (en) {
                        enabled_feats_arr.arr_val.push_back(JsonValue::String(fkey));
                        if (!enabled_feats_csv.empty()) enabled_feats_csv.push_back(',');
                        enabled_feats_csv.append(fkey);
                    }
                }
            }

            // Optional kernel/property rules
            const std::string rules_rel = vp.manifest.GetString("rules");
            if (!rules_rel.empty() && rules_rel.find("..") == std::string::npos) {
                ApplyKernelRulesFile(vp.dir + "/" + rules_rel);
            }

            // Per-target App / Native Binary / Native Helper hooks
            if (const JsonValue* targets = vp.manifest.Get("targets"); targets && targets->IsArray()) {
                for (const auto& t : targets->arr_val) {
                    if (!t.IsObject()) continue;
                    const std::string kind = t.GetString("kind", "app");

                    // 2a) Daemon-managed signed native helper binary
                    if (kind == "native_helper") {
                        const std::string bin_rel = t.GetString("binary");
                        if (bin_rel.empty() || bin_rel[0] == '/' || bin_rel.find("..") != std::string::npos) {
                            continue;
                        }
                        std::vector<uint8_t> bin_bytes;
                        if (!ReadBytes(vp.dir + "/" + bin_rel, bin_bytes) || bin_bytes.empty()) {
                            continue;
                        }
                        const std::size_t slash = bin_rel.rfind('/');
                        const std::string base = (slash == std::string::npos) ? bin_rel : bin_rel.substr(slash + 1);
                        const std::string hname = t.GetString("name", base);
                        if (!IsSafeId(hname)) continue;

                        const std::string hdir = std::string(kStageLibRoot) + "/helpers/" + vp.id;
                        EnsureDir(hdir, 0755);
                        SetSelinuxContext(hdir, kSystemFileSelinuxCtx);
                        const std::string staged_bin = hdir + "/" + base;
                        if (!WriteBytesAtomic(staged_bin, bin_bytes.data(), bin_bytes.size(), 0755)) {
                            continue;
                        }
                        SetSelinuxContext(staged_bin, kSystemFileSelinuxCtx);

                        DesiredHelper dh;
                        dh.key = vp.id + "/" + hname;
                        dh.patch_id = vp.id;
                        dh.patch_dir = vp.dir;
                        dh.staged_bin = staged_bin;
                        dh.features_csv = enabled_feats_csv;
                        dh.restart_on_exit = t.GetBool("restart_on_exit", false);
                        std::string joined_args;
                        if (const JsonValue* a = t.Get("args"); a && a->IsArray()) {
                            for (const auto& av : a->arr_val) {
                                if (av.IsString()) {
                                    dh.args.push_back(av.str_val);
                                    joined_args.push_back('\x1f');
                                    joined_args.append(av.str_val);
                                }
                            }
                        }
                        dh.signature_key = ComputeSha256Hex(bin_bytes.data(), bin_bytes.size()) +
                                           "|" + dh.features_csv + "|" + joined_args;
                        desired_helpers[dh.key] = std::move(dh);
                        continue;
                    }

                    // 2b) App or Native Binary target
                    const bool is_native_bin = (kind == "native_binary");
                    std::string pkg = t.GetString("package");
                    if (pkg.empty() && is_native_bin) {
                        pkg = t.GetString("binary_name");
                    }
                    if (!IsSafePkg(pkg)) continue;

                    JsonValue pentry = JsonValue::Object();
                    pentry.obj_val["id"] = JsonValue::String(vp.id);
                    pentry.obj_val["patch_dir"] = JsonValue::String(vp.dir);
                    pentry.obj_val["all_processes"] = JsonValue::Bool(t.GetBool("all_processes", false));
                    pentry.obj_val["enabled_features"] = enabled_feats_arr;

                    const std::string dex_rel = t.GetString("dex");
                    const std::string dex_entry = t.GetString("dex_entry");
                    if (!is_native_bin && !dex_rel.empty() && !dex_entry.empty()) {
                        std::string dex_final = vp.dir + "/" + dex_rel;
                        std::vector<uint8_t> dex_bytes;
                        if (ReadBytes(dex_final, dex_bytes)) {
                            const std::size_t slash = dex_rel.rfind('/');
                            const std::string base = (slash == std::string::npos) ? dex_rel : dex_rel.substr(slash + 1);
                            const std::string stage_dir = std::string(kStageLibRoot) + "/patches/" + vp.id;
                            EnsureDir(stage_dir, 0755);
                            SetSelinuxContext(stage_dir, kSystemLibSelinuxCtx);
                            const std::string stage_dex = stage_dir + "/" + base;
                            if (WriteBytesAtomic(stage_dex, dex_bytes.data(), dex_bytes.size(), 0644)) {
                                SetSelinuxContext(stage_dex, kSystemLibSelinuxCtx);
                                dex_final = stage_dex;
                            }
                        }
                        pentry.obj_val["dex_path"] = JsonValue::String(dex_final);
                        pentry.obj_val["dex_entry"] = JsonValue::String(dex_entry);
                    }

                    const std::string lib_rel = t.GetString("native_lib");
                    if (!lib_rel.empty()) {
                        std::vector<uint8_t> so_bytes;
                        if (ReadBytes(vp.dir + "/" + lib_rel, so_bytes)) {
                            const std::size_t slash = lib_rel.rfind('/');
                            const std::string base = (slash == std::string::npos) ? lib_rel : lib_rel.substr(slash + 1);
                            const std::string stage_dir = std::string(kStageLibRoot) + "/patches/" + vp.id;
                            EnsureDir(stage_dir, 0755);
                            SetSelinuxContext(stage_dir, kSystemLibSelinuxCtx);
                            const std::string stage_so = stage_dir + "/" + base;
                            if (WriteBytesAtomic(stage_so, so_bytes.data(), so_bytes.size(), 0644)) {
                                SetSelinuxContext(stage_so, kSystemLibSelinuxCtx);
                                pentry.obj_val["native_so"] = JsonValue::String(stage_so);
                            }
                        }
                    }

                    ensure_plan(pkg).obj_val["patches"].arr_val.push_back(std::move(pentry));
                    active_targets.insert(pkg);
                    if (!is_native_bin) {
                        wrap_targets.insert(pkg);
                    }
                }
            }
        }

        // Write per-target JSON files (both persistent & SELinux-readable tmpfs mirror) & set wrap.<pkg>
        for (const auto& [pkg, plan_json] : target_plans) {
            const std::string payload = plan_json.Dump() + "\n";
            const std::string tpath = std::string(kRuntimeTargetsDir) + "/" + pkg + ".json";
            WriteTextAtomic(tpath, payload, 0644);
            const std::string spath = std::string(kStagedTargetsDir) + "/" + pkg + ".json";
            if (WriteTextAtomic(spath, payload, 0644)) {
                SetSelinuxContext(spath, kSystemLibSelinuxCtx);
            }
            if (wrap_targets.count(pkg) > 0) {
                white_load_charge::SetProperty("wrap." + pkg, wrap_val);
            }
        }

        // Clear wrap.<pkg> for any previously managed target that is no longer active
        for (const auto& old_pkg : prev_targets) {
            if (wrap_targets.count(old_pkg) == 0) {
                white_load_charge::SetProperty("wrap." + old_pkg, "");
            }
        }
        WriteManagedTargets(wrap_targets);

        // Reconcile native helper processes when running as daemon
        if (helper_mgr != nullptr) {
            helper_mgr->Reconcile(desired_helpers);
        }
    }

    // Build unified status.json for White Tools Advanced Settings UI
    JsonValue status = JsonValue::Object();
    status.obj_val["platform"] = JsonValue::String("white-hook-framework");
    status.obj_val["api_version"] = JsonValue::Int(2);
    status.obj_val["authorized"] = JsonValue::Bool(auth.authorized);
    status.obj_val["auth_source"] = JsonValue::String(auth.source);
    status.obj_val["auth_detail"] = JsonValue::String(auth.detail);
    status.obj_val["device_serial"] = JsonValue::String(auth.serial);
    status.obj_val["grace_total_sec"] = JsonValue::Int(kBootGraceSeconds);
    status.obj_val["grace_remaining_sec"] = JsonValue::Int(auth.authorized ? 0 : grace_remaining_sec);
    status.obj_val["boottime_sec"] = JsonValue::Int(BootTimeSeconds());
    status.obj_val["features"] = cfg.Get("features") ? *cfg.Get("features") : DefaultConfig().obj_val["features"];

    JsonValue active_arr = JsonValue::Array();
    for (const auto& pkg : active_targets) active_arr.arr_val.push_back(JsonValue::String(pkg));
    status.obj_val["active_targets"] = std::move(active_arr);

    JsonValue helpers_arr = JsonValue::Array();
    for (const auto& [k, dh] : desired_helpers) helpers_arr.arr_val.push_back(JsonValue::String(k));
    status.obj_val["active_helpers"] = std::move(helpers_arr);

    JsonValue patches_arr = JsonValue::Array();
    const JsonValue* patches_cfg = cfg.Get("patches");
    for (const auto& vp : installed_patches) {
        JsonValue item = JsonValue::Object();
        item.obj_val["id"] = JsonValue::String(vp.id);
        item.obj_val["name"] = JsonValue::String(vp.manifest.GetString("name", vp.id));
        item.obj_val["version"] = JsonValue::String(vp.manifest.GetString("version", "1.0"));
        item.obj_val["description"] = JsonValue::String(vp.manifest.GetString("description", ""));
        item.obj_val["signature_ok"] = JsonValue::Bool(vp.signature_ok);
        item.obj_val["verify_error"] = JsonValue::String(vp.verify_error);
        const JsonValue* pcfg = patches_cfg ? patches_cfg->Get(vp.id) : nullptr;
        item.obj_val["enabled"] = JsonValue::Bool(pcfg ? pcfg->GetBool("enabled", true) : true);

        JsonValue tpkgs = JsonValue::Array();
        if (const JsonValue* ts = vp.manifest.Get("targets"); ts && ts->IsArray()) {
            for (const auto& t : ts->arr_val) {
                const std::string kind = t.GetString("kind", "app");
                if (kind == "native_helper") {
                    const std::string hname = t.GetString("name", t.GetString("binary"));
                    if (!hname.empty()) tpkgs.arr_val.push_back(JsonValue::String("helper:" + hname));
                } else {
                    std::string pkg = t.GetString("package");
                    if (pkg.empty()) pkg = t.GetString("binary_name");
                    if (!pkg.empty()) tpkgs.arr_val.push_back(JsonValue::String(pkg));
                }
            }
        }
        item.obj_val["targets"] = std::move(tpkgs);

        JsonValue farr = JsonValue::Array();
        const JsonValue* fcfg = pcfg ? pcfg->Get("features") : nullptr;
        if (const JsonValue* mfeats = vp.manifest.Get("features"); mfeats && mfeats->IsArray()) {
            for (const auto& mf : mfeats->arr_val) {
                const std::string fkey = mf.GetString("key");
                if (fkey.empty()) continue;
                const bool def_en = mf.GetBool("default_enabled", true);
                JsonValue fobj = JsonValue::Object();
                fobj.obj_val["key"] = JsonValue::String(fkey);
                fobj.obj_val["title"] = JsonValue::String(mf.GetString("title", fkey));
                fobj.obj_val["summary"] = JsonValue::String(mf.GetString("summary", ""));
                fobj.obj_val["enabled"] = JsonValue::Bool(fcfg ? fcfg->GetBool(fkey, def_en) : def_en);
                farr.arr_val.push_back(std::move(fobj));
            }
        }
        item.obj_val["features"] = std::move(farr);
        patches_arr.arr_val.push_back(std::move(item));
    }
    status.obj_val["patches"] = std::move(patches_arr);

    WriteTextAtomic(kRuntimeStatusPath, status.Dump() + "\n", 0644);
}

// --- Action Core (shared by CLI & Rootless Authenticated Loopback IPC) -----------------------

JsonValue MakeResultJson(bool ok, const std::string& message, const JsonValue* extra = nullptr) {
    JsonValue out = JsonValue::Object();
    out.obj_val["ok"] = JsonValue::Bool(ok);
    out.obj_val["message"] = JsonValue::String(message);
    if (extra != nullptr && extra->IsObject()) {
        for (const auto& [k, v] : extra->obj_val) out.obj_val[k] = v;
    }
    return out;
}

int PrintResultJson(bool ok, const std::string& message, const JsonValue* extra = nullptr) {
    const JsonValue out = MakeResultJson(ok, message, extra);
    std::printf("%s\n", out.Dump().c_str());
    std::fflush(stdout);
    return ok ? 0 : 1;
}

JsonValue DoImportIdBytes(const std::vector<uint8_t>& raw_file, HelperManager* helper_mgr = nullptr) {
    EnsureDataLayout();
    if (raw_file.empty() || raw_file.size() > 4U * 1024U * 1024U) {
        return MakeResultJson(false, "ID 包文件为空或体积超出限制");
    }

    std::vector<uint8_t> wid2_bytes;
    if (raw_file.size() >= 4 && std::memcmp(raw_file.data(), "WID2", 4) == 0) {
        wid2_bytes = raw_file;
    } else if (raw_file.size() >= 4 && std::memcmp(raw_file.data(), "PK\x03\x04", 4) == 0) {
        MiniZipReader zip;
        std::map<std::string, std::vector<uint8_t>> entries;
        std::string err;
        if (!zip.Parse(raw_file, entries, err)) {
            return MakeResultJson(false, "ID 包解压失败: " + err);
        }
        for (const auto& [name, content] : entries) {
            if (name == "dont_crack" || name.ends_with("/dont_crack") ||
                (content.size() >= 4 && std::memcmp(content.data(), "WID2", 4) == 0)) {
                wid2_bytes = content;
                break;
            }
        }
        if (wid2_bytes.empty()) {
            return MakeResultJson(false, "压缩包内未找到有效的授权文件");
        }
    } else {
        return MakeResultJson(false, "文件格式不支持，请选择正确的 ID 授权包");
    }

    std::string serial;
    if (!ReadDeviceSerial(serial)) {
        return MakeResultJson(false, "无法读取本机设备识别码");
    }

    const AuthResult check = VerifyWid2Buffer(wid2_bytes.data(), wid2_bytes.size(), serial, "imported");
    if (!check.authorized) {
        return MakeResultJson(false, "ID 校验未通过或与本机不匹配 (" + check.detail + ")");
    }

    if (!WriteBytesAtomic(kImportedIdPath, wid2_bytes.data(), wid2_bytes.size(), 0644)) {
        return MakeResultJson(false, "保存授权文件失败");
    }

    const JsonValue cfg = LoadConfig();
    ReconcileAndWriteStatus(check, cfg, 0, helper_mgr);
    LogI("imported verified WID2 ID package for serial=%s", serial.c_str());

    JsonValue extra = JsonValue::Object();
    extra.obj_val["serial"] = JsonValue::String(serial);
    extra.obj_val["source"] = JsonValue::String("imported");
    return MakeResultJson(true, "ID 包校验通过并已激活（倒计时已解除）", &extra);
}

JsonValue DoImportPatchBytes(const std::vector<uint8_t>& zip_bytes, HelperManager* helper_mgr = nullptr) {
    EnsureDataLayout();
    if (zip_bytes.empty() || zip_bytes.size() > 32U * 1024U * 1024U) {
        return MakeResultJson(false, "补丁包为空或体积超出限制");
    }

    MiniZipReader zip;
    std::map<std::string, std::vector<uint8_t>> entries;
    std::string err;
    if (!zip.Parse(zip_bytes, entries, err)) {
        return MakeResultJson(false, "补丁包解析失败: " + err);
    }

    auto mit = entries.find("manifest.json");
    auto sit = entries.find("manifest.sig");
    if (mit == entries.end() || sit == entries.end()) {
        return MakeResultJson(false, "补丁包结构不完整");
    }
    if (sit->second.size() != 64 ||
        !VerifyEd25519Detached(mit->second.data(), mit->second.size(), sit->second.data())) {
        return MakeResultJson(false, "补丁包签名校验失败（非官方签发）");
    }

    JsonValue manifest;
    std::string mstr(reinterpret_cast<const char*>(mit->second.data()), mit->second.size());
    if (!JsonParser::Parse(mstr, manifest) || !manifest.IsObject()) {
        return MakeResultJson(false, "补丁包配置格式无效");
    }
    if (manifest.GetString("type") != "hotpatch") {
        return MakeResultJson(false, "补丁包类型不正确");
    }

    const std::string patch_id = manifest.GetString("id");
    if (!IsSafeId(patch_id)) {
        return MakeResultJson(false, "补丁标识非法: " + patch_id);
    }

    if (const JsonValue* hashes = manifest.Get("files_sha256"); hashes && hashes->IsObject()) {
        for (const auto& [rel, exp] : hashes->obj_val) {
            if (!exp.IsString()) return MakeResultJson(false, "补丁校验表格式错误");
            auto fit = entries.find(rel);
            if (fit == entries.end()) {
                return MakeResultJson(false, "补丁包缺少文件: " + rel);
            }
            const std::string actual = ComputeSha256Hex(fit->second.data(), fit->second.size());
            if (actual != exp.str_val) {
                return MakeResultJson(false, "补丁文件完整性校验失败: " + rel);
            }
        }
    }

    const std::string dest_dir = std::string(kPatchesDir) + "/" + patch_id;
    RemoveRecursive(dest_dir);
    EnsureDir(dest_dir, 0755);
    for (const auto& [rel, content] : entries) {
        const std::string full = dest_dir + "/" + rel;
        const std::size_t slash = full.rfind('/');
        if (slash != std::string::npos) {
            EnsureDir(full.substr(0, slash), 0755);
        }
        if (!WriteBytesAtomic(full, content.data(), content.size(), 0644)) {
            RemoveRecursive(dest_dir);
            return MakeResultJson(false, "解压写入失败: " + rel);
        }
    }

    JsonValue cfg = LoadConfig();
    JsonValue& patches_obj = cfg.obj_val["patches"];
    JsonValue pcfg = patches_obj.Get(patch_id) ? *patches_obj.Get(patch_id) : JsonValue::Object();
    if (!pcfg.Get("enabled")) pcfg.obj_val["enabled"] = JsonValue::Bool(true);
    if (!pcfg.Get("features") || !pcfg.Get("features")->IsObject()) {
        pcfg.obj_val["features"] = JsonValue::Object();
    }
    if (const JsonValue* mfeats = manifest.Get("features"); mfeats && mfeats->IsArray()) {
        for (const auto& mf : mfeats->arr_val) {
            const std::string fkey = mf.GetString("key");
            if (!fkey.empty() && !pcfg.obj_val["features"].Get(fkey)) {
                pcfg.obj_val["features"].obj_val[fkey] = JsonValue::Bool(mf.GetBool("default_enabled", true));
            }
        }
    }
    patches_obj.obj_val[patch_id] = std::move(pcfg);
    SaveConfig(cfg);

    const AuthResult auth = VerifyDeviceAuthorization();
    const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem, helper_mgr);

    JsonValue extra = JsonValue::Object();
    extra.obj_val["patch_id"] = JsonValue::String(patch_id);
    extra.obj_val["name"] = JsonValue::String(manifest.GetString("name", patch_id));
    extra.obj_val["authorized"] = JsonValue::Bool(auth.authorized);
    return MakeResultJson(
        true,
        auth.authorized ? "补丁包校验通过并已部署（重启对应应用生效）"
                        : "补丁包已保存（导入有效 ID 包后自动生效）",
        &extra);
}

JsonValue DoSetFeature(const std::string& key, bool enabled, HelperManager* helper_mgr = nullptr) {
    JsonValue cfg = LoadConfig();
    const std::size_t colon = key.find(':');
    if (colon == std::string::npos) {
        cfg.obj_val["features"].obj_val[key] = JsonValue::Bool(enabled);
    } else {
        const std::string pid = key.substr(0, colon);
        const std::string fkey = key.substr(colon + 1);
        if (!IsSafeId(pid) || fkey.empty()) {
            return MakeResultJson(false, "无效的功能键: " + key);
        }
        JsonValue& patches_obj = cfg.obj_val["patches"];
        if (!patches_obj.Get(pid)) patches_obj.obj_val[pid] = JsonValue::Object();
        JsonValue& pcfg = patches_obj.obj_val[pid];
        if (!pcfg.Get("features") || !pcfg.Get("features")->IsObject()) {
            pcfg.obj_val["features"] = JsonValue::Object();
        }
        pcfg.obj_val["features"].obj_val[fkey] = JsonValue::Bool(enabled);
    }
    SaveConfig(cfg);

    const AuthResult auth = VerifyDeviceAuthorization();
    const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem, helper_mgr);
    return MakeResultJson(true, "配置已更新");
}

JsonValue DoSetPatch(const std::string& patch_id, bool enabled, HelperManager* helper_mgr = nullptr) {
    if (!IsSafeId(patch_id)) return MakeResultJson(false, "非法补丁标识");
    JsonValue cfg = LoadConfig();
    JsonValue& patches_obj = cfg.obj_val["patches"];
    if (!patches_obj.Get(patch_id)) patches_obj.obj_val[patch_id] = JsonValue::Object();
    patches_obj.obj_val[patch_id].obj_val["enabled"] = JsonValue::Bool(enabled);
    SaveConfig(cfg);

    const AuthResult auth = VerifyDeviceAuthorization();
    const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem, helper_mgr);
    return MakeResultJson(true, enabled ? "补丁已启用" : "补丁已停用");
}

JsonValue DoRemovePatch(const std::string& patch_id, HelperManager* helper_mgr = nullptr) {
    if (!IsSafeId(patch_id)) return MakeResultJson(false, "非法补丁标识");
    RemoveRecursive(std::string(kPatchesDir) + "/" + patch_id);
    RemoveRecursive(std::string(kStageLibRoot) + "/patches/" + patch_id);
    RemoveRecursive(std::string(kStageLibRoot) + "/helpers/" + patch_id);
    JsonValue cfg = LoadConfig();
    cfg.obj_val["patches"].obj_val.erase(patch_id);
    SaveConfig(cfg);

    const AuthResult auth = VerifyDeviceAuthorization();
    const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem, helper_mgr);
    return MakeResultJson(true, "补丁已移除");
}

JsonValue DoRestartPackages(const std::vector<std::string>& packages) {
    int count = 0;
    for (const auto& pkg : packages) {
        // Only force-stop real Android packages (must contain '.', no ':', no spaces).
        if (!IsSafePkg(pkg) || pkg.find('.') == std::string::npos || pkg.find(':') != std::string::npos) {
            continue;
        }
        const pid_t pid = fork();
        if (pid == 0) {
            sigset_t empty;
            sigemptyset(&empty);
            pthread_sigmask(SIG_SETMASK, &empty, nullptr);
            const int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            char* const argv[] = {
                const_cast<char*>("/system/bin/am"),
                const_cast<char*>("force-stop"),
                const_cast<char*>(pkg.c_str()),
                nullptr,
            };
            execv("/system/bin/am", argv);
            _exit(127);
        } else if (pid > 0) {
            int st = 0;
            waitpid(pid, &st, 0);
            ++count;
        }
    }
    if (count == 0) return MakeResultJson(false, "没有可重启的目标应用");
    return MakeResultJson(true, "已重启 " + std::to_string(count) + " 个目标应用，下次打开即生效");
}

// --- CLI Subcommands -------------------------------------------------------------------------

int CmdStatus() {
    EnsureDataLayout();
    const AuthResult auth = VerifyDeviceAuthorization();
    const JsonValue cfg = LoadConfig();
    const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem);
    std::string raw;
    if (ReadText(kRuntimeStatusPath, raw)) {
        std::fwrite(raw.data(), 1, raw.size(), stdout);
        std::fflush(stdout);
        return 0;
    }
    return PrintResultJson(false, "failed_to_read_status");
}

int CmdImportId(const std::string& input_path) {
    std::vector<uint8_t> raw_file;
    if (!ReadBytes(input_path, raw_file, 4U * 1024U * 1024U) || raw_file.empty()) {
        return PrintResultJson(false, "无法读取 ID 文件: " + input_path);
    }
    const JsonValue res = DoImportIdBytes(raw_file);
    std::printf("%s\n", res.Dump().c_str());
    std::fflush(stdout);
    return res.GetBool("ok", false) ? 0 : 1;
}

int CmdImportPatch(const std::string& zip_path) {
    std::vector<uint8_t> zip_bytes;
    if (!ReadBytes(zip_path, zip_bytes, 32U * 1024U * 1024U) || zip_bytes.empty()) {
        return PrintResultJson(false, "无法读取补丁包: " + zip_path);
    }
    const JsonValue res = DoImportPatchBytes(zip_bytes);
    std::printf("%s\n", res.Dump().c_str());
    std::fflush(stdout);
    return res.GetBool("ok", false) ? 0 : 1;
}

int CmdSetFeature(const std::string& key, bool enabled) {
    const JsonValue res = DoSetFeature(key, enabled);
    std::printf("%s\n", res.Dump().c_str());
    std::fflush(stdout);
    return res.GetBool("ok", false) ? 0 : 1;
}

int CmdSetPatch(const std::string& patch_id, bool enabled) {
    const JsonValue res = DoSetPatch(patch_id, enabled);
    std::printf("%s\n", res.Dump().c_str());
    std::fflush(stdout);
    return res.GetBool("ok", false) ? 0 : 1;
}

int CmdRemovePatch(const std::string& patch_id) {
    const JsonValue res = DoRemovePatch(patch_id);
    std::printf("%s\n", res.Dump().c_str());
    std::fflush(stdout);
    return res.GetBool("ok", false) ? 0 : 1;
}

// --- Rootless Authenticated Loopback TCP IPC (127.0.0.1:47921) -------------------------------

int LookupPackageAppId(const char* package_name) {
    std::string raw;
    if (!ReadText("/data/system/packages.list", raw)) return -1;
    const std::size_t plen = std::strlen(package_name);
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        const std::string_view line(raw.data() + pos, nl - pos);
        pos = nl + 1;
        if (line.size() > plen + 1 && line.substr(0, plen) == package_name && line[plen] == ' ') {
            return std::atoi(std::string(line.substr(plen + 1, 16)).c_str());
        }
    }
    return -1;
}

int LookupLoopbackUidFromProcNet(const char* proc_path,
                                 const std::string& expected_local,
                                 const std::string& expected_rem) {
    std::string raw;
    if (!ReadText(proc_path, raw)) return -1;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        const std::string line = raw.substr(pos, nl - pos);
        pos = nl + 1;

        char sl[32] = {};
        char local_addr[96] = {};
        char rem_addr[96] = {};
        char st[16] = {};
        char txrx[32] = {};
        char trtm[32] = {};
        char retr[32] = {};
        int uid = -1;
        if (std::sscanf(line.c_str(), "%31s %95s %95s %15s %31s %31s %31s %d",
                        sl, local_addr, rem_addr, st, txrx, trtm, retr, &uid) == 8) {
            if (expected_local == local_addr && expected_rem == rem_addr) {
                return uid;
            }
        }
    }
    return -1;
}

int LookupLoopbackClientUid(uint16_t client_port, uint16_t server_port) {
    char loc4[32], rem4[32];
    std::snprintf(loc4, sizeof(loc4), "0100007F:%04X", client_port);
    std::snprintf(rem4, sizeof(rem4), "0100007F:%04X", server_port);
    int uid = LookupLoopbackUidFromProcNet("/proc/net/tcp", loc4, rem4);
    if (uid >= 0) return uid;

    char loc6[64], rem6[64];
    std::snprintf(loc6, sizeof(loc6), "0000000000000000FFFF00000100007F:%04X", client_port);
    std::snprintf(rem6, sizeof(rem6), "0000000000000000FFFF00000100007F:%04X", server_port);
    return LookupLoopbackUidFromProcNet("/proc/net/tcp6", loc6, rem6);
}

bool IsAuthorizedIpcClient(uint16_t client_port, int& out_uid) {
    out_uid = LookupLoopbackClientUid(client_port, kIpcPort);
    if (out_uid < 0) return false;
    if (out_uid == 0 || out_uid == 2000) return true;
    const int app_id = LookupPackageAppId(kAllowedIpcPackage);
    return app_id > 0 && (out_uid % 100000) == app_id;
}

int CreateIpcServerSocket() {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(kIpcPort);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        LogE("IPC bind/listen on 127.0.0.1:%u failed: %s", kIpcPort, std::strerror(errno));
        close(fd);
        return -1;
    }
    LogI("rootless IPC listening on 127.0.0.1:%u", kIpcPort);
    return fd;
}

bool WriteAllFd(int fd, const char* data, std::size_t len) {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool ReadLineFd(int fd, std::string& line, std::size_t max_len = 64 * 1024) {
    line.clear();
    char ch = 0;
    while (line.size() < max_len) {
        const ssize_t n = recv(fd, &ch, 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return !line.empty();
        if (ch == '\n') return true;
        if (ch != '\r') line.push_back(ch);
    }
    return false;
}

bool ReadExactFd(int fd, std::vector<uint8_t>& out, std::size_t len) {
    out.resize(len);
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = recv(fd, out.data() + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            out.clear();
            return false;
        }
        if (n == 0) {
            out.clear();
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

void HandleIpcAccept(int server_fd,
                     AuthResult& auth,
                     JsonValue& cfg,
                     HelperManager& helper_mgr,
                     const std::function<void(int)>& set_timer) {
    while (true) {
        sockaddr_in peer {};
        socklen_t peer_len = sizeof(peer);
        const int cfd = accept4(server_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            break;
        }

        timeval tv {};
        tv.tv_sec = 5;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        auto send_json = [&](const std::string& payload) {
            std::string msg = payload;
            if (msg.empty() || msg.back() != '\n') msg.push_back('\n');
            WriteAllFd(cfd, msg.data(), msg.size());
        };

        int client_uid = -1;
        const uint16_t client_port = ntohs(peer.sin_port);
        if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
            !IsAuthorizedIpcClient(client_port, client_uid)) {
            LogE("IPC rejected unauthorized client port=%u uid=%d", client_port, client_uid);
            send_json(MakeResultJson(false, "unauthorized_client").Dump());
            close(cfd);
            continue;
        }

        std::string header_line;
        JsonValue req;
        if (!ReadLineFd(cfd, header_line) || !JsonParser::Parse(header_line, req) || !req.IsObject()) {
            send_json(MakeResultJson(false, "invalid_request").Dump());
            close(cfd);
            continue;
        }

        const std::string cmd = req.GetString("cmd");
        if (cmd == "status") {
            auth = VerifyDeviceAuthorization();
            cfg = LoadConfig();
            const int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
            ReconcileAndWriteStatus(auth, cfg, rem, &helper_mgr);
            std::string raw;
            if (ReadText(kRuntimeStatusPath, raw)) {
                send_json(raw);
            } else {
                send_json(MakeResultJson(false, "failed_to_read_status").Dump());
            }
        } else if (cmd == "import_id") {
            const int64_t sz = req.GetInt("size", 0);
            std::vector<uint8_t> data;
            if (sz <= 0 || sz > 4LL * 1024LL * 1024LL || !ReadExactFd(cfd, data, static_cast<std::size_t>(sz))) {
                send_json(MakeResultJson(false, "读取 ID 包传输数据失败").Dump());
            } else {
                const bool was_auth = auth.authorized;
                const JsonValue res = DoImportIdBytes(data, &helper_mgr);
                auth = VerifyDeviceAuthorization();
                cfg = LoadConfig();
                if (!was_auth && auth.authorized) {
                    LogI("ID imported via rootless IPC; cancelling 300s timer");
                    set_timer(5);
                }
                send_json(res.Dump());
            }
        } else if (cmd == "import_patch") {
            const int64_t sz = req.GetInt("size", 0);
            std::vector<uint8_t> data;
            if (sz <= 0 || sz > 32LL * 1024LL * 1024LL || !ReadExactFd(cfd, data, static_cast<std::size_t>(sz))) {
                send_json(MakeResultJson(false, "读取补丁包传输数据失败").Dump());
            } else {
                const JsonValue res = DoImportPatchBytes(data, &helper_mgr);
                auth = VerifyDeviceAuthorization();
                cfg = LoadConfig();
                send_json(res.Dump());
            }
        } else if (cmd == "set_feature") {
            const JsonValue res = DoSetFeature(req.GetString("key"), req.GetBool("enabled", true), &helper_mgr);
            cfg = LoadConfig();
            send_json(res.Dump());
        } else if (cmd == "set_patch") {
            const JsonValue res = DoSetPatch(req.GetString("id"), req.GetBool("enabled", true), &helper_mgr);
            cfg = LoadConfig();
            send_json(res.Dump());
        } else if (cmd == "remove_patch") {
            const JsonValue res = DoRemovePatch(req.GetString("id"), &helper_mgr);
            cfg = LoadConfig();
            send_json(res.Dump());
        } else if (cmd == "restart_packages") {
            std::vector<std::string> pkgs;
            if (const JsonValue* arr = req.Get("packages"); arr && arr->IsArray()) {
                for (const auto& v : arr->arr_val) {
                    if (v.IsString()) pkgs.push_back(v.str_val);
                }
            }
            send_json(DoRestartPackages(pkgs).Dump());
        } else {
            send_json(MakeResultJson(false, "unknown_cmd").Dump());
        }
        close(cfd);
    }
}

// --- Unified Daemon Main Loop ----------------------------------------------------------------

void StartPropWatcher(int efd) {
    std::thread([efd]() {
        const prop_info* pi = nullptr;
        uint32_t gserial = 0;
        while (pi == nullptr) {
            pi = __system_property_find(kChargeRefreshProp);
            if (!pi) gserial = __system_property_wait_any(gserial);
        }
        uint32_t serial = __system_property_serial(pi);
        while (true) {
            uint32_t next = serial;
            if (!__system_property_wait(pi, serial, &next, nullptr)) continue;
            serial = next;
            const uint64_t one = 1;
            static_cast<void>(write(efd, &one, sizeof(one)));
        }
    }).detach();
}

int RunUnifiedDaemon(bool enforce_reboot) {
    umask(0022);
    EnsureDataLayout();
    EnsureStageTmpfs();

    // 1. Initialize FP8300 direct kernel charger & horae thermal bridges so ColorOS boots cleanly.
    const std::string base(kDefaultFp8300Base);
    EnsureDir(base, 0775);
    const std::string ready_path = base + "/ready";
    unlink(ready_path.c_str());

    white_load_charge::ChargerBridge charger(base + "/opluschg", true);
    white_load_charge::HoraeBridge horae(base + "/temp", true);
    const bool charger_ok = charger.Initialize();
    const bool horae_ok = horae.Initialize();
    // Ensure system (uid=1000) services like oplus_charger_hal_service & horae can read/write /dev/fp8300.
    ChownRecursive(base, 1000, 1000);
    if (charger_ok && horae_ok) {
        white_load_charge::TouchReadyFile(ready_path);
        lchown(ready_path.c_str(), 1000, 1000);
    }

    // 2. Initial ID gate, patch reconciliation & native helper manager.
    HelperManager helper_mgr;
    AuthResult auth = VerifyDeviceAuthorization();
    JsonValue cfg = LoadConfig();
    int64_t rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
    ReconcileAndWriteStatus(auth, cfg, rem, &helper_mgr);
    LogI("white_hookd started: authorized=%d source=%s grace_rem=%lld charger=%d",
         auth.authorized ? 1 : 0, auth.source.c_str(), static_cast<long long>(rem),
         charger_ok ? 1 : 0);

    // 3. Setup epoll loop (signal + timer + uevent + prop + inotify + rootless loopback IPC)
    signal(SIGPIPE, SIG_IGN);
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    const int sig_fd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
    const int tmr_fd = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    const int uev_fd = white_load_charge::CreateUeventSocket();
    const int prp_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    const int ino_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    const int ipc_fd = CreateIpcServerSocket();
    const int ep_fd = epoll_create1(EPOLL_CLOEXEC);

    auto set_timer = [&](int sec) {
        itimerspec its {};
        its.it_value.tv_sec = sec;
        its.it_interval.tv_sec = sec;
        timerfd_settime(tmr_fd, 0, &its, nullptr);
    };
    set_timer(auth.authorized ? 5 : 1);

    if (ino_fd >= 0) {
        inotify_add_watch(ino_fd, (std::string(kDataRoot) + "/id").c_str(),
                          IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
        inotify_add_watch(ino_fd, kDataRoot, IN_CLOSE_WRITE | IN_MOVED_TO);
        inotify_add_watch(ino_fd, kPatchesDir, IN_CREATE | IN_DELETE | IN_MOVED_TO);
        if (charger_ok) {
            inotify_add_watch(ino_fd, charger.ControlPath().c_str(),
                              IN_CLOSE_WRITE | IN_MODIFY);
        }
    }

    auto add_ep = [&](int fd, uint32_t tag) {
        if (fd < 0) return;
        epoll_event ev {};
        ev.events = EPOLLIN;
        ev.data.u32 = tag;
        epoll_ctl(ep_fd, EPOLL_CTL_ADD, fd, &ev);
    };
    add_ep(sig_fd, 1);
    add_ep(tmr_fd, 2);
    add_ep(uev_fd, 3);
    add_ep(prp_fd, 4);
    add_ep(ino_fd, 5);
    add_ep(ipc_fd, 6);

    StartPropWatcher(prp_fd);

    bool running = true;
    bool reboot_triggered = false;
    std::array<epoll_event, 8> evs {};
    while (running) {
        const int n = epoll_wait(ep_fd, evs.data(), static_cast<int>(evs.size()), -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; ++i) {
            const uint32_t tag = evs[static_cast<std::size_t>(i)].data.u32;
            if (tag == 1) {
                running = false;
                break;
            }
            if (tag == 2) {
                uint64_t ticks = 0;
                static_cast<void>(read(tmr_fd, &ticks, sizeof(ticks)));
                helper_mgr.ReapAndRespawn();
                if (!auth.authorized) {
                    auth = VerifyDeviceAuthorization();
                    cfg = LoadConfig();
                    const int64_t bt = BootTimeSeconds();
                    rem = std::max<int64_t>(0, kBootGraceSeconds - bt);
                    ReconcileAndWriteStatus(auth, cfg, rem, &helper_mgr);
                    if (auth.authorized) {
                        LogI("ID authorized within grace period; reboot timer cancelled");
                        set_timer(5);
                    } else if (enforce_reboot && rem <= 0 && !reboot_triggered) {
                        reboot_triggered = true;
                        LogE("300s ID grace period expired without valid WID2 license; rebooting");
                        white_load_charge::SetProperty("sys.powerctl", "reboot,white-id-timeout");
                    }
                }
                if (charger_ok && IsBuiltinFeatureEnabled(cfg, "kernel_charger_direct", true)) {
                    charger.Refresh(false);
                }
                if (horae_ok) {
                    horae.Refresh(false);
                }
            } else if (tag == 3) {
                char buf[8192];
                bool chg = false;
                while (true) {
                    const ssize_t r = recv(uev_fd, buf, sizeof(buf), 0);
                    if (r > 0) chg = white_load_charge::IsPowerSupplyUevent(buf, static_cast<std::size_t>(r)) || chg;
                    else break;
                }
                if (chg && charger_ok && IsBuiltinFeatureEnabled(cfg, "kernel_charger_direct", true)) {
                    charger.Refresh(false);
                }
            } else if (tag == 4) {
                uint64_t v = 0;
                static_cast<void>(read(prp_fd, &v, sizeof(v)));
                if (charger_ok && IsBuiltinFeatureEnabled(cfg, "kernel_charger_direct", true)) {
                    charger.Refresh(false);
                }
            } else if (tag == 5) {
                char ibuf[4096];
                while (read(ino_fd, ibuf, sizeof(ibuf)) > 0) {}
                const bool was_auth = auth.authorized;
                auth = VerifyDeviceAuthorization();
                cfg = LoadConfig();
                rem = std::max<int64_t>(0, kBootGraceSeconds - BootTimeSeconds());
                ReconcileAndWriteStatus(auth, cfg, rem, &helper_mgr);
                if (!was_auth && auth.authorized) {
                    LogI("ID hot-imported; activating hooks & cancelling 300s timer");
                    set_timer(5);
                }
                if (charger_ok && IsBuiltinFeatureEnabled(cfg, "kernel_charger_direct", true)) {
                    charger.HandleControlWrite();
                }
            } else if (tag == 6) {
                HandleIpcAccept(ipc_fd, auth, cfg, helper_mgr, set_timer);
            }
        }
    }
    if (ipc_fd >= 0) close(ipc_fd);
    helper_mgr.StopAll();
    return 0;
}

}  // namespace
}  // namespace white_fw::daemon

int main(int argc, char* argv[]) {
    if (argc >= 2) {
        const std::string_view cmd(argv[1]);
        if (cmd == "--status") {
            return white_fw::daemon::CmdStatus();
        }
        if (cmd == "--apply") {
            return white_fw::daemon::CmdStatus();
        }
        if (cmd == "--import-id" && argc >= 3) {
            return white_fw::daemon::CmdImportId(argv[2]);
        }
        if (cmd == "--import-patch" && argc >= 3) {
            return white_fw::daemon::CmdImportPatch(argv[2]);
        }
        if (cmd == "--set-feature" && argc >= 4) {
            return white_fw::daemon::CmdSetFeature(argv[2], std::string_view(argv[3]) == "1");
        }
        if (cmd == "--set-patch" && argc >= 4) {
            return white_fw::daemon::CmdSetPatch(argv[2], std::string_view(argv[3]) == "1");
        }
        if (cmd == "--remove-patch" && argc >= 3) {
            return white_fw::daemon::CmdRemovePatch(argv[2]);
        }
        if (cmd == "--daemon-no-reboot") {
            return white_fw::daemon::RunUnifiedDaemon(false);
        }
        std::fprintf(stderr,
                     "Usage: white_hookd [--status | --apply | --import-id <file> | "
                     "--import-patch <zip> | --set-feature <key> <0|1> | "
                     "--set-patch <id> <0|1> | --remove-patch <id>]\n");
        return 2;
    }
    return white_fw::daemon::RunUnifiedDaemon(true);
}
