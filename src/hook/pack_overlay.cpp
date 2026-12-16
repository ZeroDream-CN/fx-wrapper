#include "pack_overlay.h"

#include "fx_log.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

struct StreamSource {
    std::string alias;
    std::string dir;      // normalized forward-slash
    std::string aliasKey; // lowercase on Windows
};

struct OverlayPack {
    std::string name;
    std::string nameKey;
    std::string cacheDir;
    std::int64_t mtime = 0;
    std::vector<StreamSource> streamSources;
};

struct OverlayConfig {
    bool active = false;
    std::string overlayDir;       // directory containing overlay.json
    std::string serverDataDir;    // normalized
    std::string resourcesDir;     // normalized
    std::string resourcesDirKey;  // lowercase on Windows
    std::string virtualCategory;  // e.g. "[zd_merged]"
    std::string virtualCatKey;
    std::unordered_set<std::string> hiddenResources;
    std::vector<OverlayPack> packs;
};

OverlayConfig g_cfg;
std::atomic<bool> g_overlayReady{false};
std::atomic<int> g_activeFilterSessions{0};
#if defined(_WIN32)
DWORD g_tlsOverlayGuard = TLS_OUT_OF_INDEXES;

struct ScopedHookGuard {
    bool active = false;
    ScopedHookGuard() {
        if (g_tlsOverlayGuard != TLS_OUT_OF_INDEXES && TlsGetValue(g_tlsOverlayGuard) == nullptr) {
            TlsSetValue(g_tlsOverlayGuard, reinterpret_cast<LPVOID>(1));
            active = true;
        }
    }
    ~ScopedHookGuard() {
        if (active && g_tlsOverlayGuard != TLS_OUT_OF_INDEXES) {
            TlsSetValue(g_tlsOverlayGuard, nullptr);
        }
    }
};

static bool IsInOverlayHook() {
    return g_tlsOverlayGuard != TLS_OUT_OF_INDEXES && TlsGetValue(g_tlsOverlayGuard) != nullptr;
}
#else
thread_local bool g_inOverlayHook = false;
struct ScopedHookGuard {
    bool active = false;
    ScopedHookGuard() {
        if (!g_inOverlayHook) {
            g_inOverlayHook = true;
            active = true;
        }
    }
    ~ScopedHookGuard() {
        if (active) {
            g_inOverlayHook = false;
        }
    }
};
static bool IsInOverlayHook() { return g_inOverlayHook; }
#endif

static bool ContainsCaseInsensitiveW(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !*needle) return false;
    std::size_t nlen = wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        std::size_t i = 0;
        while (i < nlen && p[i] && towlower(p[i]) == needle[i]) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool IsCandidateWidePath(const wchar_t* p) {
    if (!p || !*p) return false;
    if (wcsncmp(p, L"\\\\.\\", 4) == 0) return false;
    return ContainsCaseInsensitiveW(p, L"resources") || ContainsCaseInsensitiveW(p, L".cfg");
}

// (ScopedHookGuard moved above)

std::string ToKey(std::string s) {
#if defined(_WIN32)
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
#endif
    return s;
}

std::string NormalizePath(std::string p) {
    if (p.rfind("\\\\?\\", 0) == 0 || p.rfind("//?/", 0) == 0) {
        p = p.substr(4);
    }
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    // collapse double slashes (except leading UNC //)
    std::string out;
    out.reserve(p.size());
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '/' && i > 0 && p[i - 1] == '/') {
            continue;
        }
        out.push_back(p[i]);
    }
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

#if defined(_WIN32)
std::string WideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<std::size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<std::size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
    return out;
}

std::string MakeAbsNormalized(const std::string& raw) {
    if (raw.empty()) return {};
    // 快速路径：已是绝对盘符路径且不含相对段时直接规范化，避免 8KB 栈缓冲
    if (raw.size() >= 3 && std::isalpha(static_cast<unsigned char>(raw[0])) && raw[1] == ':' &&
        (raw[2] == '/' || raw[2] == '\\') && raw.find("..") == std::string::npos && raw.find("/./") == std::string::npos && raw.find("\\.\\") == std::string::npos) {
        return NormalizePath(raw);
    }
    std::wstring w = Utf8ToWide(raw);
    std::wstring buf(4096, L'\0');
    DWORD n = GetFullPathNameW(w.c_str(), static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    if (n > 0 && n < buf.size()) {
        buf.resize(n);
        return NormalizePath(WideToUtf8(buf.c_str()));
    }
    return NormalizePath(raw);
}
#else
std::string MakeAbsNormalized(const std::string& raw) {
    if (raw.empty()) return {};
    if (raw[0] == '/') return NormalizePath(raw);
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd)) != nullptr) {
        return NormalizePath(std::string(cwd) + "/" + raw);
    }
    return NormalizePath(raw);
}
#endif

// ---------------------------------------------------------------------------
// 轻量级 JSON 解析（专用于读取 Go 生成的 overlay.json）
// ---------------------------------------------------------------------------
class MiniJson {
public:
    explicit MiniJson(const std::string& s) : src_(s), pos_(0) {}

    bool ParseOverlay(OverlayConfig& cfg) {
        SkipWs();
        if (!Consume('{')) return false;
        while (pos_ < src_.size()) {
            SkipWs();
            if (Consume('}')) return true;
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (!Consume(':')) return false;
            SkipWs();
            if (key == "server_data_dir") {
                std::string v;
                if (!ParseString(v)) return false;
                cfg.serverDataDir = NormalizePath(v);
            } else if (key == "resources_dir") {
                std::string v;
                if (!ParseString(v)) return false;
                cfg.resourcesDir = NormalizePath(v);
                cfg.resourcesDirKey = ToKey(cfg.resourcesDir);
            } else if (key == "virtual_category") {
                std::string v;
                if (!ParseString(v)) return false;
                cfg.virtualCategory = v;
                cfg.virtualCatKey = ToKey(v);
            } else if (key == "hidden_resources") {
                if (!Consume('[')) return false;
                while (pos_ < src_.size()) {
                    SkipWs();
                    if (Consume(']')) break;
                    std::string item;
                    if (!ParseString(item)) return false;
                    cfg.hiddenResources.insert(ToKey(item));
                    SkipWs();
                    Consume(',');
                }
            } else if (key == "packs") {
                if (!Consume('[')) return false;
                while (pos_ < src_.size()) {
                    SkipWs();
                    if (Consume(']')) break;
                    OverlayPack pk;
                    if (!ParsePack(pk)) return false;
                    cfg.packs.push_back(std::move(pk));
                    SkipWs();
                    Consume(',');
                }
            } else {
                if (!SkipValue()) return false;
            }
            SkipWs();
            Consume(',');
        }
        return false;
    }

private:
    const std::string& src_;
    std::size_t pos_;

    void SkipWs() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' || src_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool Consume(char c) {
        if (pos_ < src_.size() && src_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        SkipWs();
        if (!Consume('"')) return false;
        out.clear();
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < src_.size()) {
                char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseInt(std::int64_t& out) {
        SkipWs();
        std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        if (pos_ == start) return false;
        out = std::strtoll(src_.substr(start, pos_ - start).c_str(), nullptr, 10);
        return true;
    }

    bool SkipValue() {
        SkipWs();
        if (pos_ >= src_.size()) return false;
        char c = src_[pos_];
        if (c == '"') {
            std::string tmp;
            return ParseString(tmp);
        }
        if (c == '{') {
            ++pos_;
            while (pos_ < src_.size()) {
                SkipWs();
                if (Consume('}')) return true;
                std::string k;
                if (!ParseString(k)) return false;
                SkipWs();
                if (!Consume(':')) return false;
                if (!SkipValue()) return false;
                SkipWs();
                Consume(',');
            }
            return false;
        }
        if (c == '[') {
            ++pos_;
            while (pos_ < src_.size()) {
                SkipWs();
                if (Consume(']')) return true;
                if (!SkipValue()) return false;
                SkipWs();
                Consume(',');
            }
            return false;
        }
        while (pos_ < src_.size() && src_[pos_] != ',' && src_[pos_] != '}' && src_[pos_] != ']') {
            ++pos_;
        }
        return true;
    }

    bool ParsePack(OverlayPack& pk) {
        SkipWs();
        if (!Consume('{')) return false;
        while (pos_ < src_.size()) {
            SkipWs();
            if (Consume('}')) return true;
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (!Consume(':')) return false;
            SkipWs();
            if (key == "name") {
                if (!ParseString(pk.name)) return false;
                pk.nameKey = ToKey(pk.name);
            } else if (key == "cache_dir") {
                std::string v;
                if (!ParseString(v)) return false;
                pk.cacheDir = NormalizePath(v);
            } else if (key == "mtime") {
                if (!ParseInt(pk.mtime)) return false;
            } else if (key == "stream_sources") {
                if (!Consume('[')) return false;
                while (pos_ < src_.size()) {
                    SkipWs();
                    if (Consume(']')) break;
                    StreamSource ss;
                    if (!ParseStreamSource(ss)) return false;
                    pk.streamSources.push_back(std::move(ss));
                    SkipWs();
                    Consume(',');
                }
            } else {
                if (!SkipValue()) return false;
            }
            SkipWs();
            Consume(',');
        }
        return false;
    }

    bool ParseStreamSource(StreamSource& ss) {
        SkipWs();
        if (!Consume('{')) return false;
        while (pos_ < src_.size()) {
            SkipWs();
            if (Consume('}')) return true;
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (!Consume(':')) return false;
            SkipWs();
            if (key == "alias") {
                if (!ParseString(ss.alias)) return false;
                ss.aliasKey = ToKey(ss.alias);
            } else if (key == "dir") {
                std::string v;
                if (!ParseString(v)) return false;
                ss.dir = NormalizePath(v);
            } else {
                if (!SkipValue()) return false;
            }
            SkipWs();
            Consume(',');
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// 虚拟路径解析结果
// ---------------------------------------------------------------------------
enum class ResolveKind {
    None,           // 不属于虚拟层，走原生
    Hidden,         // 被隐藏的源车包，返回 ENOENT
    Redirect,       // 重定向到真实路径（cache_dir 或 stream_source/dir）
    VirtualDirCat,  // resources/[zd_merged]
    VirtualDirPack, // resources/[zd_merged]/<pack>
    VirtualDirStream, // resources/[zd_merged]/<pack>/stream
};

struct ResolveResult {
    ResolveKind kind = ResolveKind::None;
    std::string targetPath;
    const OverlayPack* pack = nullptr;
};

ResolveResult ResolveOverlayPath(const std::string& absNormPath) {
    ResolveResult res;
    if (!g_cfg.active || absNormPath.empty() || g_cfg.resourcesDir.empty()) {
        return res;
    }

    std::string key = ToKey(absNormPath);
    const std::string& resPrefix = g_cfg.resourcesDirKey;
    if (key.size() <= resPrefix.size() + 1) {
        return res;
    }
    if (key.compare(0, resPrefix.size(), resPrefix) != 0 || key[resPrefix.size()] != '/') {
        return res;
    }

    // rel 是 resources/ 后面的部分
    std::string rel = absNormPath.substr(g_cfg.resourcesDir.size() + 1);
    std::string relKey = key.substr(resPrefix.size() + 1);

    // 1. 检查是否命中虚拟分类 [zd_merged]
    const std::string& vcat = g_cfg.virtualCatKey;
    if (relKey == vcat) {
        res.kind = ResolveKind::VirtualDirCat;
        return res;
    }
    if (relKey.size() > vcat.size() + 1 && relKey.compare(0, vcat.size(), vcat) == 0 && relKey[vcat.size()] == '/') {
        std::string sub = rel.substr(vcat.size() + 1);
        std::string subKey = relKey.substr(vcat.size() + 1);
        std::size_t slash = sub.find('/');
        std::string packSegKey = (slash == std::string::npos) ? subKey : subKey.substr(0, slash);

        for (const auto& pk : g_cfg.packs) {
            if (pk.nameKey != packSegKey) continue;
            res.pack = &pk;
            if (slash == std::string::npos) {
                res.kind = ResolveKind::VirtualDirPack;
                return res;
            }
            std::string rest = sub.substr(slash + 1);
            std::string restKey = subKey.substr(slash + 1);
            if (restKey == "stream") {
                res.kind = ResolveKind::VirtualDirStream;
                return res;
            }
            if (restKey.rfind("stream/", 0) == 0) {
                std::string srest = rest.substr(7);
                std::string srestKey = restKey.substr(7);
                std::size_t s2 = srest.find('/');
                std::string aliasKey = (s2 == std::string::npos) ? srestKey : srestKey.substr(0, s2);
                for (const auto& ss : pk.streamSources) {
                    if (ss.aliasKey == aliasKey) {
                        res.kind = ResolveKind::Redirect;
                        res.targetPath = (s2 == std::string::npos) ? ss.dir : (ss.dir + "/" + srest.substr(s2 + 1));
                        return res;
                    }
                }
                res.kind = ResolveKind::Hidden;
                return res;
            }
            // fxmanifest.lua / *.meta -> cacheDir
            res.kind = ResolveKind::Redirect;
            res.targetPath = pk.cacheDir + "/" + rest;
            return res;
        }
        res.kind = ResolveKind::Hidden;
        return res;
    }

    // 2. 检查是否命中被隐藏的源车包目录 (如 [cars]/car_a 或 car_a)
    std::size_t lastSlash = relKey.rfind('/');
    std::string leaf = (lastSlash == std::string::npos) ? relKey : relKey.substr(lastSlash + 1);
    if (g_cfg.hiddenResources.count(leaf) > 0) {
        res.kind = ResolveKind::Hidden;
        return res;
    }
    // 也检查路径中是否包含被隐藏的源资源名（防止直接打开源车包内的 fxmanifest.lua）
    std::size_t pos = 0;
    while (pos < relKey.size()) {
        std::size_t next = relKey.find('/', pos);
        std::string seg = (next == std::string::npos) ? relKey.substr(pos) : relKey.substr(pos, next - pos);
        if (!seg.empty() && seg[0] != '[' && g_cfg.hiddenResources.count(seg) > 0) {
            res.kind = ResolveKind::Hidden;
            return res;
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }

    return res;
}

// ---------------------------------------------------------------------------
// .cfg 内存流过滤（注释已合并资源的 ensure/start，并在 server.cfg 追加整合包）
// ---------------------------------------------------------------------------
bool EndsWithCfg(const std::string& p) {
    std::string k = ToKey(p);
    return k.size() >= 4 && k.compare(k.size() - 4, 4, ".cfg") == 0;
}

bool IsServerMainCfg(const std::string& p) {
    std::string k = ToKey(p);
    std::size_t s = k.rfind('/');
    std::string base = (s == std::string::npos) ? k : k.substr(s + 1);
    return base == "server.cfg";
}

std::string FilterCfgContent(const std::string& raw, bool isMainServerCfg) {
    std::istringstream iss(raw);
    std::ostringstream oss;
    std::string line;
    bool modified = false;

    while (std::getline(iss, line)) {
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t')) trimmed.erase(trimmed.begin());
        std::string lower = ToKey(trimmed);

        bool shouldComment = false;
        for (const char* cmd : {"ensure ", "start "}) {
            std::size_t clen = std::strlen(cmd);
            if (lower.compare(0, clen, cmd) == 0) {
                std::string arg = lower.substr(clen);
                while (!arg.empty() && (arg[0] == ' ' || arg[0] == '\t')) arg.erase(arg.begin());
                std::size_t end = arg.find_first_of(" \t\r\n#");
                if (end != std::string::npos) arg = arg.substr(0, end);
                if (g_cfg.hiddenResources.count(arg) > 0) {
                    shouldComment = true;
                }
                break;
            }
        }
        if (shouldComment) {
            oss << "# [zd_merged] skipped: " << line << "\n";
            modified = true;
        } else {
            oss << line << "\n";
        }
    }

    if (isMainServerCfg && !g_cfg.packs.empty()) {
        oss << "\n# [zd_merged] dynamic vehicle packs\n";
        for (const auto& pk : g_cfg.packs) {
            oss << "ensure " << pk.name << "\n";
        }
        modified = true;
    }

    return modified ? oss.str() : std::string();
}

#if defined(_WIN32)
struct OverlayLock {
    SRWLOCK srw = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&srw); }
    void unlock() { ReleaseSRWLockExclusive(&srw); }
};
struct OverlayLockGuard {
    OverlayLock& m;
    explicit OverlayLockGuard(OverlayLock& mu) : m(mu) { m.lock(); }
    ~OverlayLockGuard() { m.unlock(); }
};
#else
using OverlayLock = std::mutex;
using OverlayLockGuard = std::lock_guard<std::mutex>;
#endif

OverlayLock g_cfgCacheMu;
std::unordered_map<std::string, std::string> g_filteredCfgFiles;

std::string MaybeGetFilteredCfgPath(const std::string& absNormPath) {
    if (!g_cfg.active || !EndsWithCfg(absNormPath) || g_cfg.overlayDir.empty()) {
        return {};
    }
    // 不拦截我们自己生成的临时 cfg
    if (ToKey(absNormPath).rfind(ToKey(g_cfg.overlayDir), 0) == 0) {
        return {};
    }
    OverlayLockGuard lk(g_cfgCacheMu);
    auto it = g_filteredCfgFiles.find(absNormPath);
    if (it != g_filteredCfgFiles.end()) {
        return it->second;
    }

    std::ifstream in(absNormPath, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string filtered = FilterCfgContent(ss.str(), IsServerMainCfg(absNormPath));
    if (filtered.empty()) {
        g_filteredCfgFiles[absNormPath] = "";
        return {};
    }

    std::string outPath = g_cfg.overlayDir + "/runtime_" + std::to_string(g_filteredCfgFiles.size() + 1) + ".cfg";
    std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
    if (!out) return {};
    out.write(filtered.data(), static_cast<std::streamsize>(filtered.size()));
    out.close();
    g_filteredCfgFiles[absNormPath] = outPath;
    return outPath;
}

// ===========================================================================
// Windows Hooks (FindFirstFileExW / FindNextFileW / FindClose / CreateFileW / GetFileAttributes*)
// ===========================================================================
#if defined(_WIN32)

using FindFirstFileExWFn = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FindFirstFileWFn = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FindNextFileWFn = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FindCloseFn = BOOL(WINAPI*)(HANDLE);
using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using GetFileAttributesWFn = DWORD(WINAPI*)(LPCWSTR);
using GetFileAttributesExWFn = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using LoadLibraryAFn = HMODULE(WINAPI*)(LPCSTR);

FindFirstFileExWFn g_origFindFirstFileExW = nullptr;
FindFirstFileWFn g_origFindFirstFileW = nullptr;
FindNextFileWFn g_origFindNextFileW = nullptr;
FindCloseFn g_origFindClose = nullptr;
CreateFileWFn g_origCreateFileW = nullptr;
GetFileAttributesWFn g_origGetFileAttributesW = nullptr;
GetFileAttributesExWFn g_origGetFileAttributesExW = nullptr;
LoadLibraryWFn g_origLoadLibraryW = nullptr;
LoadLibraryExWFn g_origLoadLibraryExW = nullptr;
LoadLibraryAFn g_origLoadLibraryA = nullptr;

struct VirtualEntry {
    std::wstring name;
    bool isDir = true;
    std::int64_t size = 0;
    std::int64_t mtime = 0;
};

struct VirtualFindSession {
    bool isVirtual = false;
    bool filterHidden = false;
    bool injectVirtualCat = false;
    bool injectedVirtualCat = false;
    HANDLE realHandle = INVALID_HANDLE_VALUE;
    std::vector<VirtualEntry> entries;
    std::size_t cursor = 0;
};

OverlayLock g_findMu;
std::unordered_map<HANDLE, VirtualFindSession> g_findSessions;
std::uintptr_t g_nextVirtualFindHandle = 0x7E000001ULL;

void FillWin32FindData(LPWIN32_FIND_DATAW fd, const VirtualEntry& ent) {
    std::memset(fd, 0, sizeof(*fd));
    fd->dwFileAttributes = ent.isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    std::uint64_t ftVal = static_cast<std::uint64_t>(ent.mtime > 0 ? ent.mtime : 1700000000LL) * 10000000ULL + 116444736000000000ULL;
    fd->ftCreationTime.dwLowDateTime = static_cast<DWORD>(ftVal & 0xFFFFFFFFULL);
    fd->ftCreationTime.dwHighDateTime = static_cast<DWORD>(ftVal >> 32);
    fd->ftLastWriteTime = fd->ftCreationTime;
    fd->ftLastAccessTime = fd->ftCreationTime;
    fd->nFileSizeLow = static_cast<DWORD>(ent.size & 0xFFFFFFFFULL);
    fd->nFileSizeHigh = static_cast<DWORD>(static_cast<std::uint64_t>(ent.size) >> 32);
    wcsncpy_s(fd->cFileName, MAX_PATH, ent.name.c_str(), _TRUNCATE);
}

std::vector<VirtualEntry> CollectDirEntries(const std::string& realDir, bool skipFingerprint) {
    std::vector<VirtualEntry> out;
    std::wstring pattern = Utf8ToWide(realDir + "/*");
    WIN32_FIND_DATAW fd;
    HANDLE h = g_origFindFirstFileExW(pattern.c_str(), FindExInfoStandard, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        std::string name = WideToUtf8(fd.cFileName);
        if (name == "." || name == "..") continue;
        if (skipFingerprint && name == ".fingerprint") continue;
        VirtualEntry ve;
        ve.name = fd.cFileName;
        ve.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        ve.size = (static_cast<std::int64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        out.push_back(std::move(ve));
    } while (g_origFindNextFileW(h, &fd));
    g_origFindClose(h);
    return out;
}

HANDLE WINAPI HookFindFirstFileExW(LPCWSTR lpFileName, FINDEX_INFO_LEVELS fInfoLevelId, LPVOID lpFindFileData,
                                    FINDEX_SEARCH_OPS fSearchOp, LPVOID lpSearchFilter, DWORD dwAdditionalFlags) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || !IsCandidateWidePath(lpFileName) || lpFindFileData == nullptr) {
        return g_origFindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    }
    ScopedHookGuard guard;

    std::string raw = WideToUtf8(lpFileName);
    std::string norm = MakeAbsNormalized(raw);

    // 剥离末尾通配符 /* 或 /*.* 以判定目标目录
    bool isWildcard = false;
    std::string dirPath = norm;
    if (dirPath.size() >= 2 && dirPath.compare(dirPath.size() - 2, 2, "/*") == 0) {
        isWildcard = true;
        dirPath = dirPath.substr(0, dirPath.size() - 2);
    } else if (dirPath.size() >= 4 && dirPath.compare(dirPath.size() - 4, 4, "/*.*") == 0) {
        isWildcard = true;
        dirPath = dirPath.substr(0, dirPath.size() - 4);
    }

    ResolveResult rr = ResolveOverlayPath(dirPath);
    if (rr.kind == ResolveKind::Hidden) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }

    if (isWildcard && (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream)) {
        VirtualFindSession sess;
        sess.isVirtual = true;
        if (rr.kind == ResolveKind::VirtualDirCat) {
            for (const auto& pk : g_cfg.packs) {
                sess.entries.push_back({Utf8ToWide(pk.name), true, 0, pk.mtime});
            }
        } else if (rr.kind == ResolveKind::VirtualDirPack && rr.pack != nullptr) {
            sess.entries = CollectDirEntries(rr.pack->cacheDir, true);
            if (!rr.pack->streamSources.empty()) {
                sess.entries.push_back({L"stream", true, 0, rr.pack->mtime});
            }
        } else if (rr.kind == ResolveKind::VirtualDirStream && rr.pack != nullptr) {
            for (const auto& ss : rr.pack->streamSources) {
                sess.entries.push_back({Utf8ToWide(ss.alias), true, 0, rr.pack->mtime});
            }
        }
        if (sess.entries.empty()) {
            SetLastError(ERROR_FILE_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
        FillWin32FindData(reinterpret_cast<LPWIN32_FIND_DATAW>(lpFindFileData), sess.entries[0]);
        sess.cursor = 1;
        OverlayLockGuard lk(g_findMu);
        HANDLE vh = reinterpret_cast<HANDLE>(g_nextVirtualFindHandle++);
        g_findSessions[vh] = std::move(sess);
        return vh;
    }

    if (rr.kind == ResolveKind::Redirect) {
        std::string targetPattern = isWildcard ? (rr.targetPath + "/*") : rr.targetPath;
        std::wstring wTarget = Utf8ToWide(targetPattern);
        return g_origFindFirstFileExW(wTarget.c_str(), fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    }

    HANDLE h = g_origFindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    if (h == INVALID_HANDLE_VALUE) return h;

    // 若是在枚举 resources/ 或 [category]/，过滤掉被隐藏的源资源并注入 [zd_merged]
    std::string dirKey = ToKey(dirPath);
    if (isWildcard && (dirKey == g_cfg.resourcesDirKey || dirKey.rfind(g_cfg.resourcesDirKey + "/", 0) == 0)) {
        LPWIN32_FIND_DATAW fd = reinterpret_cast<LPWIN32_FIND_DATAW>(lpFindFileData);
        bool injectCat = (dirKey == g_cfg.resourcesDirKey);
        while (g_cfg.hiddenResources.count(ToKey(WideToUtf8(fd->cFileName))) > 0) {
            if (!g_origFindNextFileW(h, fd)) {
                if (injectCat) {
                    g_origFindClose(h);
                    VirtualFindSession sess;
                    sess.isVirtual = true;
                    sess.entries.push_back({Utf8ToWide(g_cfg.virtualCategory), true, 0, 1700000000});
                    FillWin32FindData(fd, sess.entries[0]);
                    sess.cursor = 1;
                    OverlayLockGuard lk(g_findMu);
                    HANDLE vh = reinterpret_cast<HANDLE>(g_nextVirtualFindHandle++);
                    g_findSessions[vh] = std::move(sess);
                    return vh;
                }
                g_origFindClose(h);
                SetLastError(ERROR_FILE_NOT_FOUND);
                return INVALID_HANDLE_VALUE;
            }
        }
        VirtualFindSession sess;
        sess.isVirtual = false;
        sess.filterHidden = true;
        sess.injectVirtualCat = injectCat;
        sess.realHandle = h;
        OverlayLockGuard lk(g_findMu);
        g_findSessions[h] = std::move(sess);
        g_activeFilterSessions.fetch_add(1, std::memory_order_relaxed);
    }
    return h;
}

HANDLE WINAPI HookFindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || !IsCandidateWidePath(lpFileName)) {
        return g_origFindFirstFileW(lpFileName, lpFindFileData);
    }
    return HookFindFirstFileExW(lpFileName, FindExInfoStandard, lpFindFileData, FindExSearchNameMatch, nullptr, 0);
}

BOOL WINAPI HookFindNextFileW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || lpFindFileData == nullptr) {
        return g_origFindNextFileW(hFindFile, lpFindFileData);
    }
    const std::uintptr_t hv = reinterpret_cast<std::uintptr_t>(hFindFile);
    if (hv < 0x7E000000ULL && g_activeFilterSessions.load(std::memory_order_relaxed) <= 0) {
        return g_origFindNextFileW(hFindFile, lpFindFileData);
    }
    ScopedHookGuard guard;
    bool isVirt = false;
    bool filterHidden = false;
    bool injectCat = false;
    {
        OverlayLockGuard lk(g_findMu);
        auto it = g_findSessions.find(hFindFile);
        if (it != g_findSessions.end()) {
            if (it->second.isVirtual) {
                if (it->second.cursor >= it->second.entries.size()) {
                    SetLastError(ERROR_NO_MORE_FILES);
                    return FALSE;
                }
                FillWin32FindData(lpFindFileData, it->second.entries[it->second.cursor++]);
                return TRUE;
            }
            isVirt = true;
            filterHidden = it->second.filterHidden;
            injectCat = it->second.injectVirtualCat && !it->second.injectedVirtualCat;
        }
    }
    if (!isVirt || !filterHidden) {
        return g_origFindNextFileW(hFindFile, lpFindFileData);
    }
    while (g_origFindNextFileW(hFindFile, lpFindFileData)) {
        if (g_cfg.hiddenResources.count(ToKey(WideToUtf8(lpFindFileData->cFileName))) == 0) {
            return TRUE;
        }
    }
    if (injectCat) {
        OverlayLockGuard lk(g_findMu);
        auto it = g_findSessions.find(hFindFile);
        if (it != g_findSessions.end() && !it->second.injectedVirtualCat) {
            it->second.injectedVirtualCat = true;
            FillWin32FindData(lpFindFileData, {Utf8ToWide(g_cfg.virtualCategory), true, 0, 1700000000});
            return TRUE;
        }
    }
    return FALSE;
}

BOOL WINAPI HookFindClose(HANDLE hFindFile) {
    const std::uintptr_t hv = reinterpret_cast<std::uintptr_t>(hFindFile);
    if (hv < 0x7E000000ULL && g_activeFilterSessions.load(std::memory_order_relaxed) <= 0) {
        return g_origFindClose(hFindFile);
    }
    bool wasVirtual = false;
    {
        OverlayLockGuard lk(g_findMu);
        auto it = g_findSessions.find(hFindFile);
        if (it != g_findSessions.end()) {
            wasVirtual = it->second.isVirtual;
            if (!wasVirtual && it->second.filterHidden) {
                g_activeFilterSessions.fetch_sub(1, std::memory_order_relaxed);
            }
            g_findSessions.erase(it);
        }
    }
    if (wasVirtual) return TRUE;
    return g_origFindClose(hFindFile);
}

HANDLE WINAPI HookCreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                              LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
                              DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || !IsCandidateWidePath(lpFileName)) {
        return g_origCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                 dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    ScopedHookGuard guard;
    std::string norm = MakeAbsNormalized(WideToUtf8(lpFileName));
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (rr.kind == ResolveKind::Redirect) {
        std::wstring wTarget = Utf8ToWide(rr.targetPath);
        return g_origCreateFileW(wTarget.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                 dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    if ((dwDesiredAccess & GENERIC_WRITE) == 0 && EndsWithCfg(norm)) {
        std::string filteredPath = MaybeGetFilteredCfgPath(norm);
        if (!filteredPath.empty()) {
            std::wstring wCfg = Utf8ToWide(filteredPath);
            return g_origCreateFileW(wCfg.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                     dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }
    }
    return g_origCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

DWORD WINAPI HookGetFileAttributesW(LPCWSTR lpFileName) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || !IsCandidateWidePath(lpFileName)) {
        return g_origGetFileAttributesW(lpFileName);
    }
    ScopedHookGuard guard;
    std::string norm = MakeAbsNormalized(WideToUtf8(lpFileName));
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_FILE_ATTRIBUTES;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        return FILE_ATTRIBUTE_DIRECTORY;
    }
    if (rr.kind == ResolveKind::Redirect) {
        std::wstring wTarget = Utf8ToWide(rr.targetPath);
        return g_origGetFileAttributesW(wTarget.c_str());
    }
    return g_origGetFileAttributesW(lpFileName);
}

BOOL WINAPI HookGetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation) {
    if (!g_overlayReady.load(std::memory_order_acquire) || IsInOverlayHook() || !IsCandidateWidePath(lpFileName)) {
        return g_origGetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
    }
    ScopedHookGuard guard;
    std::string norm = MakeAbsNormalized(WideToUtf8(lpFileName));
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        if (fInfoLevelId == GetFileExInfoStandard && lpFileInformation != nullptr) {
            auto* info = reinterpret_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInformation);
            std::memset(info, 0, sizeof(*info));
            info->dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            std::int64_t mt = rr.pack ? rr.pack->mtime : 1700000000LL;
            std::uint64_t ftVal = static_cast<std::uint64_t>(mt) * 10000000ULL + 116444736000000000ULL;
            info->ftCreationTime.dwLowDateTime = static_cast<DWORD>(ftVal & 0xFFFFFFFFULL);
            info->ftCreationTime.dwHighDateTime = static_cast<DWORD>(ftVal >> 32);
            info->ftLastWriteTime = info->ftCreationTime;
            info->ftLastAccessTime = info->ftCreationTime;
            return TRUE;
        }
    }
    if (rr.kind == ResolveKind::Redirect) {
        std::wstring wTarget = Utf8ToWide(rr.targetPath);
        return g_origGetFileAttributesExW(wTarget.c_str(), fInfoLevelId, lpFileInformation);
    }
    if (EndsWithCfg(norm)) {
        std::string filteredPath = MaybeGetFilteredCfgPath(norm);
        if (!filteredPath.empty()) {
            std::wstring wCfg = Utf8ToWide(filteredPath);
            return g_origGetFileAttributesExW(wCfg.c_str(), fInfoLevelId, lpFileInformation);
        }
    }
    return g_origGetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
}

static bool IsSystemOrSelfModule(HMODULE mod);
static bool PatchModuleIAT(HMODULE mod, const char* fnName, void* detour);

static SRWLOCK g_iatLock = SRWLOCK_INIT;
static std::unordered_set<HMODULE> g_patchedMods;

HMODULE WINAPI HookLoadLibraryW(LPCWSTR lpLibFileName);
HMODULE WINAPI HookLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags);
HMODULE WINAPI HookLoadLibraryA(LPCSTR lpLibFileName);

static void PatchSingleModuleAll(HMODULE mod) {
    if (!mod || (reinterpret_cast<std::uintptr_t>(mod) & 3) != 0 || IsSystemOrSelfModule(mod)) return;
    AcquireSRWLockExclusive(&g_iatLock);
    bool inserted = g_patchedMods.insert(mod).second;
    ReleaseSRWLockExclusive(&g_iatLock);
    if (!inserted) return;
    wchar_t mp[MAX_PATH] = {0};
    GetModuleFileNameW(mod, mp, MAX_PATH);
    std::string modKey = ToKey(WideToUtf8(mp));
    bool isVfsOrResourceMod =
        (modKey.find("vfs-impl-server") != std::string::npos) ||
        (modKey.find("citizen-resources-core") != std::string::npos) ||
        (modKey.find("citizen-server-impl") != std::string::npos) ||
        (modKey.find("citizen-resources-metadata-lua") != std::string::npos);
    if (isVfsOrResourceMod) {
        PatchModuleIAT(mod, "FindFirstFileExW", reinterpret_cast<void*>(&HookFindFirstFileExW));
        PatchModuleIAT(mod, "FindFirstFileW", reinterpret_cast<void*>(&HookFindFirstFileW));
        PatchModuleIAT(mod, "FindNextFileW", reinterpret_cast<void*>(&HookFindNextFileW));
        PatchModuleIAT(mod, "FindClose", reinterpret_cast<void*>(&HookFindClose));
        PatchModuleIAT(mod, "CreateFileW", reinterpret_cast<void*>(&HookCreateFileW));
        PatchModuleIAT(mod, "GetFileAttributesW", reinterpret_cast<void*>(&HookGetFileAttributesW));
        PatchModuleIAT(mod, "GetFileAttributesExW", reinterpret_cast<void*>(&HookGetFileAttributesExW));
    }
    PatchModuleIAT(mod, "LoadLibraryW", reinterpret_cast<void*>(&HookLoadLibraryW));
    PatchModuleIAT(mod, "LoadLibraryExW", reinterpret_cast<void*>(&HookLoadLibraryExW));
    PatchModuleIAT(mod, "LoadLibraryA", reinterpret_cast<void*>(&HookLoadLibraryA));
}

HMODULE WINAPI HookLoadLibraryW(LPCWSTR lpLibFileName) {
    HMODULE m = g_origLoadLibraryW(lpLibFileName);
    if (m && g_overlayReady.load(std::memory_order_acquire)) PatchSingleModuleAll(m);
    return m;
}

HMODULE WINAPI HookLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE m = g_origLoadLibraryExW(lpLibFileName, hFile, dwFlags);
    if (m && !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) && g_overlayReady.load(std::memory_order_acquire)) {
        PatchSingleModuleAll(m);
    }
    return m;
}

HMODULE WINAPI HookLoadLibraryA(LPCSTR lpLibFileName) {
    HMODULE m = g_origLoadLibraryA(lpLibFileName);
    if (m && g_overlayReady.load(std::memory_order_acquire)) PatchSingleModuleAll(m);
    return m;
}

static bool PatchModuleIAT(HMODULE mod, const char* fnName, void* detour) {
    if (!mod || !fnName || !detour) return false;
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    DWORD imgSize = nt->OptionalHeader.SizeOfImage;
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0 || dir.VirtualAddress >= imgSize) return false;

    auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    bool patched = false;
    for (; imp->Name != 0; ++imp) {
        if (imp->Name >= imgSize || imp->OriginalFirstThunk == 0 || imp->OriginalFirstThunk >= imgSize || imp->FirstThunk == 0 || imp->FirstThunk >= imgSize) {
            continue;
        }
        const char* dllName = reinterpret_cast<const char*>(base + imp->Name);
        if (!dllName) continue;
        // 只替换从 KERNEL32 / api-ms-win-core-file / api-ms-win-core-libraryloader 导入的 API
        std::string dl = ToKey(dllName);
        if (dl.find("kernel32") == std::string::npos &&
            dl.find("core-file") == std::string::npos &&
            dl.find("core-libraryloader") == std::string::npos &&
            dl.find("kernelbase") == std::string::npos) {
            continue;
        }
        auto* oft = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* ft = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData != 0; ++oft, ++ft) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            if (oft->u1.AddressOfData >= imgSize) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + oft->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), fnName) == 0) {
                DWORD oldProt = 0;
                if (VirtualProtect(&ft->u1.Function, sizeof(ft->u1.Function), PAGE_READWRITE, &oldProt)) {
                    ft->u1.Function = reinterpret_cast<ULONG_PTR>(detour);
                    VirtualProtect(&ft->u1.Function, sizeof(ft->u1.Function), oldProt, &oldProt);
                    patched = true;
                }
            }
        }
    }
    return patched;
}

static bool IsSystemOrSelfModule(HMODULE mod) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    if (n == 0) return true;
    std::string k = ToKey(WideToUtf8(path));
    if (k.find("fx-hook") != std::string::npos) return true;
    if (k.find(":/windows/") != std::string::npos || k.find(":\\windows\\") != std::string::npos) return true;
    if (k.find("mono-2.0") != std::string::npos) return true;
    if (k.find("svadhesive") != std::string::npos) return true;
    if (k.find("vcruntime") != std::string::npos || k.find("msvcp140") != std::string::npos) return true;
    return false;
}

void InstallPlatformOverlayHooks() {
    if (g_tlsOverlayGuard == TLS_OUT_OF_INDEXES) {
        g_tlsOverlayGuard = TlsAlloc();
    }
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;

    if (!g_origFindFirstFileExW) g_origFindFirstFileExW = reinterpret_cast<FindFirstFileExWFn>(GetProcAddress(k32, "FindFirstFileExW"));
    if (!g_origFindFirstFileW) g_origFindFirstFileW = reinterpret_cast<FindFirstFileWFn>(GetProcAddress(k32, "FindFirstFileW"));
    if (!g_origFindNextFileW) g_origFindNextFileW = reinterpret_cast<FindNextFileWFn>(GetProcAddress(k32, "FindNextFileW"));
    if (!g_origFindClose) g_origFindClose = reinterpret_cast<FindCloseFn>(GetProcAddress(k32, "FindClose"));
    if (!g_origCreateFileW) g_origCreateFileW = reinterpret_cast<CreateFileWFn>(GetProcAddress(k32, "CreateFileW"));
    if (!g_origGetFileAttributesW) g_origGetFileAttributesW = reinterpret_cast<GetFileAttributesWFn>(GetProcAddress(k32, "GetFileAttributesW"));
    if (!g_origGetFileAttributesExW) g_origGetFileAttributesExW = reinterpret_cast<GetFileAttributesExWFn>(GetProcAddress(k32, "GetFileAttributesExW"));
    if (!g_origLoadLibraryW) g_origLoadLibraryW = reinterpret_cast<LoadLibraryWFn>(GetProcAddress(k32, "LoadLibraryW"));
    if (!g_origLoadLibraryExW) g_origLoadLibraryExW = reinterpret_cast<LoadLibraryExWFn>(GetProcAddress(k32, "LoadLibraryExW"));
    if (!g_origLoadLibraryA) g_origLoadLibraryA = reinterpret_cast<LoadLibraryAFn>(GetProcAddress(k32, "LoadLibraryA"));

    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        return;
    }
    DWORD count = needed / sizeof(HMODULE);
    if (count > 1024) count = 1024;
    for (DWORD i = 0; i < count; ++i) {
        if (IsSystemOrSelfModule(mods[i])) continue;
        PatchSingleModuleAll(mods[i]);
    }
}

#else
// ===========================================================================
// Linux Hooks (open / openat / stat / lstat / fstatat / opendir / readdir / closedir)
// ===========================================================================

using OpenFn = int (*)(const char*, int, ...);
using OpenAtFn = int (*)(int, const char*, int, ...);
using StatFn = int (*)(const char*, struct stat*);
using FStatAtFn = int (*)(int, const char*, struct stat*, int);
using OpenDirFn = DIR* (*)(const char*);
using ReadDirFn = struct dirent* (*)(DIR*);
using CloseDirFn = int (*)(DIR*);

OpenFn g_origOpen = nullptr;
OpenAtFn g_origOpenAt = nullptr;
StatFn g_origStat = nullptr;
StatFn g_origLStat = nullptr;
FStatAtFn g_origFStatAt = nullptr;
OpenDirFn g_origOpenDir = nullptr;
ReadDirFn g_origReadDir = nullptr;
CloseDirFn g_origCloseDir = nullptr;

struct LinuxDirEntry {
    std::string name;
    unsigned char type = DT_REG;
};

struct LinuxDirSession {
    bool isVirtual = false;
    bool filterHidden = false;
    bool injectVirtualCat = false;
    bool injectedVirtualCat = false;
    std::vector<LinuxDirEntry> entries;
    std::size_t cursor = 0;
    struct dirent scratch{};
};

std::mutex g_dirMu;
std::unordered_map<DIR*, LinuxDirSession> g_dirSessions;

std::vector<LinuxDirEntry> CollectLinuxDir(const std::string& realDir, bool skipFingerprint) {
    std::vector<LinuxDirEntry> out;
    DIR* d = g_origOpenDir(realDir.c_str());
    if (!d) return out;
    while (struct dirent* ent = g_origReadDir(d)) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        if (skipFingerprint && name == ".fingerprint") continue;
        out.push_back({name, ent->d_type});
    }
    g_origCloseDir(d);
    return out;
}

void FillVirtualStat(struct stat* st, const ResolveResult& rr) {
    std::memset(st, 0, sizeof(*st));
    st->st_mode = S_IFDIR | 0755;
    st->st_nlink = 2;
    std::int64_t mt = rr.pack ? rr.pack->mtime : 1700000000LL;
    st->st_mtime = static_cast<time_t>(mt);
    st->st_ctime = static_cast<time_t>(mt);
    st->st_atime = static_cast<time_t>(mt);
}

int HookOpen(const char* pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!g_overlayReady.load(std::memory_order_acquire) || !pathname) {
        return (flags & O_CREAT) ? g_origOpen(pathname, flags, mode) : g_origOpen(pathname, flags);
    }
    std::string norm = MakeAbsNormalized(pathname);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return -1;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return (flags & O_CREAT) ? g_origOpen(rr.targetPath.c_str(), flags, mode) : g_origOpen(rr.targetPath.c_str(), flags);
    }
    if ((flags & O_ACCMODE) == O_RDONLY && EndsWithCfg(norm)) {
        std::string filteredPath = MaybeGetFilteredCfgPath(norm);
        if (!filteredPath.empty()) {
            return g_origOpen(filteredPath.c_str(), flags);
        }
    }
    return (flags & O_CREAT) ? g_origOpen(pathname, flags, mode) : g_origOpen(pathname, flags);
}

int HookOpenAt(int dirfd, const char* pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!g_overlayReady.load(std::memory_order_acquire) || !pathname || (dirfd != AT_FDCWD && pathname[0] != '/')) {
        return (flags & O_CREAT) ? g_origOpenAt(dirfd, pathname, flags, mode) : g_origOpenAt(dirfd, pathname, flags);
    }
    std::string norm = MakeAbsNormalized(pathname);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return -1;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return (flags & O_CREAT) ? g_origOpenAt(AT_FDCWD, rr.targetPath.c_str(), flags, mode)
                                 : g_origOpenAt(AT_FDCWD, rr.targetPath.c_str(), flags);
    }
    if ((flags & O_ACCMODE) == O_RDONLY && EndsWithCfg(norm)) {
        std::string filteredPath = MaybeGetFilteredCfgPath(norm);
        if (!filteredPath.empty()) {
            return g_origOpenAt(AT_FDCWD, filteredPath.c_str(), flags);
        }
    }
    return (flags & O_CREAT) ? g_origOpenAt(dirfd, pathname, flags, mode) : g_origOpenAt(dirfd, pathname, flags);
}

int HookStat(const char* pathname, struct stat* statbuf) {
    if (!g_overlayReady.load(std::memory_order_acquire) || !pathname) {
        return g_origStat(pathname, statbuf);
    }
    std::string norm = MakeAbsNormalized(pathname);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return -1;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        FillVirtualStat(statbuf, rr);
        return 0;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return g_origStat(rr.targetPath.c_str(), statbuf);
    }
    if (EndsWithCfg(norm)) {
        std::string filteredPath = MaybeGetFilteredCfgPath(norm);
        if (!filteredPath.empty()) {
            return g_origStat(filteredPath.c_str(), statbuf);
        }
    }
    return g_origStat(pathname, statbuf);
}

int HookLStat(const char* pathname, struct stat* statbuf) {
    if (!g_overlayReady.load(std::memory_order_acquire) || !pathname) {
        return g_origLStat(pathname, statbuf);
    }
    std::string norm = MakeAbsNormalized(pathname);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return -1;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        FillVirtualStat(statbuf, rr);
        return 0;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return g_origLStat(rr.targetPath.c_str(), statbuf);
    }
    return g_origLStat(pathname, statbuf);
}

int HookFStatAt(int dirfd, const char* pathname, struct stat* statbuf, int flags) {
    if (!g_overlayReady.load(std::memory_order_acquire) || !pathname || (dirfd != AT_FDCWD && pathname[0] != '/')) {
        return g_origFStatAt(dirfd, pathname, statbuf, flags);
    }
    std::string norm = MakeAbsNormalized(pathname);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return -1;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        FillVirtualStat(statbuf, rr);
        return 0;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return g_origFStatAt(AT_FDCWD, rr.targetPath.c_str(), statbuf, flags);
    }
    return g_origFStatAt(dirfd, pathname, statbuf, flags);
}

DIR* HookOpenDir(const char* name) {
    if (!g_overlayReady.load(std::memory_order_acquire) || !name) {
        return g_origOpenDir(name);
    }
    std::string norm = MakeAbsNormalized(name);
    ResolveResult rr = ResolveOverlayPath(norm);
    if (rr.kind == ResolveKind::Hidden) {
        errno = ENOENT;
        return nullptr;
    }
    if (rr.kind == ResolveKind::VirtualDirCat || rr.kind == ResolveKind::VirtualDirPack || rr.kind == ResolveKind::VirtualDirStream) {
        LinuxDirSession sess;
        sess.isVirtual = true;
        if (rr.kind == ResolveKind::VirtualDirCat) {
            for (const auto& pk : g_cfg.packs) {
                sess.entries.push_back({pk.name, DT_DIR});
            }
        } else if (rr.kind == ResolveKind::VirtualDirPack && rr.pack != nullptr) {
            sess.entries = CollectLinuxDir(rr.pack->cacheDir, true);
            if (!rr.pack->streamSources.empty()) {
                sess.entries.push_back({"stream", DT_DIR});
            }
        } else if (rr.kind == ResolveKind::VirtualDirStream && rr.pack != nullptr) {
            for (const auto& ss : rr.pack->streamSources) {
                sess.entries.push_back({ss.alias, DT_DIR});
            }
        }
        DIR* fake = reinterpret_cast<DIR*>(new LinuxDirSession(std::move(sess)));
        std::lock_guard<std::mutex> lk(g_dirMu);
        g_dirSessions[fake] = *reinterpret_cast<LinuxDirSession*>(fake);
        return fake;
    }
    if (rr.kind == ResolveKind::Redirect) {
        return g_origOpenDir(rr.targetPath.c_str());
    }
    DIR* d = g_origOpenDir(name);
    if (!d) return d;
    if (norm == g_cfg.resourcesDir || norm.rfind(g_cfg.resourcesDir + "/", 0) == 0) {
        LinuxDirSession sess;
        sess.isVirtual = false;
        sess.filterHidden = true;
        sess.injectVirtualCat = (norm == g_cfg.resourcesDir);
        std::lock_guard<std::mutex> lk(g_dirMu);
        g_dirSessions[d] = std::move(sess);
    }
    return d;
}

struct dirent* HookReadDir(DIR* dirp) {
    if (!g_overlayReady.load(std::memory_order_acquire) || !dirp) {
        return g_origReadDir(dirp);
    }
    bool isVirt = false;
    bool filterHidden = false;
    {
        std::lock_guard<std::mutex> lk(g_dirMu);
        auto it = g_dirSessions.find(dirp);
        if (it != g_dirSessions.end()) {
            if (it->second.isVirtual) {
                if (it->second.cursor >= it->second.entries.size()) return nullptr;
                const auto& e = it->second.entries[it->second.cursor++];
                std::memset(&it->second.scratch, 0, sizeof(it->second.scratch));
                it->second.scratch.d_type = e.type;
                std::strncpy(it->second.scratch.d_name, e.name.c_str(), sizeof(it->second.scratch.d_name) - 1);
                return &it->second.scratch;
            }
            isVirt = true;
            filterHidden = it->second.filterHidden;
        }
    }
    if (!isVirt || !filterHidden) {
        return g_origReadDir(dirp);
    }
    while (struct dirent* ent = g_origReadDir(dirp)) {
        if (g_cfg.hiddenResources.count(ent->d_name) == 0) {
            return ent;
        }
    }
    std::lock_guard<std::mutex> lk(g_dirMu);
    auto it = g_dirSessions.find(dirp);
    if (it != g_dirSessions.end() && it->second.injectVirtualCat && !it->second.injectedVirtualCat) {
        it->second.injectedVirtualCat = true;
        std::memset(&it->second.scratch, 0, sizeof(it->second.scratch));
        it->second.scratch.d_type = DT_DIR;
        std::strncpy(it->second.scratch.d_name, g_cfg.virtualCategory.c_str(), sizeof(it->second.scratch.d_name) - 1);
        return &it->second.scratch;
    }
    return nullptr;
}

int HookCloseDir(DIR* dirp) {
    bool isVirt = false;
    {
        std::lock_guard<std::mutex> lk(g_dirMu);
        auto it = g_dirSessions.find(dirp);
        if (it != g_dirSessions.end()) {
            isVirt = it->second.isVirtual;
            g_dirSessions.erase(it);
        }
    }
    if (isVirt) {
        delete reinterpret_cast<LinuxDirSession*>(dirp);
        return 0;
    }
    return g_origCloseDir(dirp);
}

void InstallPlatformOverlayHooks() {
    if (g_tlsOverlayGuard == TLS_OUT_OF_INDEXES) {
        g_tlsOverlayGuard = TlsAlloc();
    }
    if (!EnsureHookEngineInitialized()) return;
    CreateAndEnableHook(dlsym(RTLD_NEXT, "open"), reinterpret_cast<void*>(&HookOpen), reinterpret_cast<void**>(&g_origOpen), "libc!open");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "openat"), reinterpret_cast<void*>(&HookOpenAt), reinterpret_cast<void**>(&g_origOpenAt), "libc!openat");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "stat"), reinterpret_cast<void*>(&HookStat), reinterpret_cast<void**>(&g_origStat), "libc!stat");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "lstat"), reinterpret_cast<void*>(&HookLStat), reinterpret_cast<void**>(&g_origLStat), "libc!lstat");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "fstatat"), reinterpret_cast<void*>(&HookFStatAt), reinterpret_cast<void**>(&g_origFStatAt), "libc!fstatat");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "opendir"), reinterpret_cast<void*>(&HookOpenDir), reinterpret_cast<void**>(&g_origOpenDir), "libc!opendir");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "readdir"), reinterpret_cast<void*>(&HookReadDir), reinterpret_cast<void**>(&g_origReadDir), "libc!readdir");
    CreateAndEnableHook(dlsym(RTLD_NEXT, "closedir"), reinterpret_cast<void*>(&HookCloseDir), reinterpret_cast<void**>(&g_origCloseDir), "libc!closedir");
}
#endif

}  // namespace

std::string ReadEnvVar(const char* name) {
#if defined(_WIN32)
    char buf[4096];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return {};
    return std::string(buf, n);
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

bool ShouldApplySandboxBypass() {
    return ReadEnvVar("ZD_DISABLE_SANDBOX") != "0";
}

void InitPackOverlayHooks() {
    std::string overlayPath = ReadEnvVar("ZD_PACK_OVERLAY");
    if (overlayPath.empty()) {
        return;
    }
#if defined(_WIN32)
    // 防止同一进程被多次注入不同副本的 fx-hook.dll 时重复 Hook kernelbase
    std::string mtxName = "Local\\ZD_PACK_OVERLAY_" + std::to_string(GetCurrentProcessId());
    HANDLE hMtx = CreateMutexA(nullptr, FALSE, mtxName.c_str());
    if (hMtx != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        return;
    }
#endif
    std::string normOverlay = MakeAbsNormalized(overlayPath);
    std::size_t slash = normOverlay.rfind('/');
    std::string diagDir = (slash == std::string::npos) ? "." : normOverlay.substr(0, slash);
    std::ifstream in(overlayPath, std::ios::binary);
    if (!in) {
        DebugLogLine("[fx-hook] ZD_PACK_OVERLAY open failed");
        return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string jsonBody = ss.str();
    OverlayConfig parsed;
    MiniJson parser(jsonBody);
    if (!parser.ParseOverlay(parsed) || parsed.packs.empty() || parsed.resourcesDir.empty()) {
        DebugLogLine("[fx-hook] ZD_PACK_OVERLAY parse failed or empty");
        return;
    }
    parsed.overlayDir = diagDir;
    parsed.active = true;
    g_cfg = std::move(parsed);
    InstallPlatformOverlayHooks();
    g_overlayReady.store(true, std::memory_order_release);
    DebugLogLine("[fx-hook] Pack overlay hooks initialized");
}
