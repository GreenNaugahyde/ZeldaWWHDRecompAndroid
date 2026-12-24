// coreinit FS and nn_save: map Wii U volume paths onto host directories.
//   /vol/content/...  -> <game>/content/...
//   /vol/code/...     -> <game>/code/...
//   /vol/meta/...     -> <game>/meta/...
//   /vol/save/...     -> <save dir>/...
// Mod packs (packs.h) replace and add files below /vol/content: their files come first, and folder
// listings include what the packs add.
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <strings.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

#include "../mem_writes.h"
#include "../packs.h"
#include "../runtime.h"
#include "../savestate.h"
#include "os_time.h"
#include "picto_quest.h"
#include "save_write.h"
#include "mods/mods.h"
#include "mods/link_masks.h"  // (online co-op)
#include "online/compat/inc/link_poses.h"
#ifdef __ANDROID__
namespace jni { void save_failed(); }  // android/jni_main.cpp: tells the player
#endif
namespace hlefs { std::atomic<bool> g_block_saves{false}; }  // online co-op's guest (mods/coop_sync.cpp)

namespace {

enum FSStatus : int32_t {
    FS_OK = 0,
    FS_END = -2,
    FS_EXISTS = -5,
    FS_NOT_FOUND = -6,
    FS_NOT_FILE = -7,
    FS_NOT_DIR = -8,
    FS_ACCESS_ERROR = -10,
    FS_STORAGE_FULL = -12,
};

struct OpenFile {
    FILE* f;
    std::string path;  // guest path
    std::string mode;
    bool save = false;  // a save file being written: in place when it is closed (save_write.h)
    save_write::Target target{};
};
struct OpenDir {
    DIR* d;  // null: a folder only mod packs have
    std::string path;  // host path
    std::string gpath;
    uint32_t read = 0;  // entries returned so far
    std::vector<packs::DirEntry> extra;  // the mod packs' entries, after the folder's own
    size_t extraPos = 0;
    std::vector<std::string> seen;  // lower-case names returned (pack files replacing game files)
};

std::mutex g_fs_mutex;
std::unordered_map<uint32_t, OpenFile> g_files;
std::unordered_map<uint32_t, OpenDir> g_dirs;
uint32_t g_next_handle = 1;

std::string host_path_exact(const std::string& guest);

// The Wii U's file system ignores case and the game relies on it (it opens
// "Common/Audiores/c_king.bfsar"; the disc has "AudioRes"). Android's shared storage ignores case
// on most devices but not on all (seen on an older device with Android 16), so a game data path
// that doesn't exist as spelled is looked up folder by folder ignoring case; results are kept.
std::string case_insensitive(const std::string& root, const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 || path.size() <= root.size()) return path;
    static std::mutex m;
    static std::unordered_map<std::string, std::string> cache;
    std::lock_guard<std::mutex> lk(m);
    auto it = cache.find(path);
    if (it != cache.end()) return it->second;
    std::string out = root;
    size_t i = root.size();
    while (i < path.size()) {
        size_t j = path.find('/', i + 1);
        if (j == std::string::npos) j = path.size();
        std::string part = path.substr(i + 1, j - i - 1);  // path[i] is '/'
        std::string next = out + "/" + part;
        if (!part.empty() && stat(next.c_str(), &st) != 0)
            if (DIR* d = opendir(out.c_str())) {
                while (dirent* e = readdir(d))
                    if (!strcasecmp(e->d_name, part.c_str())) {
                        next = out + "/" + e->d_name;
                        break;
                    }
                closedir(d);
            }
        out = next;
        i = j;
    }
    cache[path] = out;
    return out;
}

// the path below /vol/content ("" for other volumes)
std::string content_rel(const std::string& guest) {
    if (guest.compare(0, 13, "/vol/content/") == 0) return guest.substr(13);
    if (!guest.empty() && guest[0] != '/') return guest;  // relative to the cwd (/vol/content)
    return "";
}

std::string host_path(const std::string& guest) {
    std::string rel = content_rel(guest);
    if (!rel.empty()) {
        std::string f = packs::content_file(rel);
        if (!f.empty()) return f;
    }
    std::string r = host_path_exact(guest);
    const std::string& g = config::game_dir;
    if (r.compare(0, g.size(), g) == 0 && guest.compare(0, 9, "/vol/save") != 0) r = case_insensitive(g, r);
    struct stat st;
    if (!rel.empty() && stat(r.c_str(), &st) != 0) {  // a folder only mod packs have
        std::string d = packs::content_dir(rel);
        if (!d.empty()) return d;
    }
    return r;
}

std::string host_path_exact(const std::string& guest) {
    std::string p = guest;
    auto map = [&](const char* prefix, const std::string& root) -> bool {
        size_t n = strlen(prefix);
        if (p.compare(0, n, prefix) == 0) {
            p = root + p.substr(n);
            return true;
        }
        return false;
    };
    if (map("/vol/content", config::game_dir + "/content")) return p;
    if (map("/vol/code", config::game_dir + "/code")) return p;
    if (map("/vol/meta", config::game_dir + "/meta")) return p;
    if (map("/vol/save", config::save_dir)) return p;
    if (!p.empty() && p[0] != '/') return config::game_dir + "/content/" + p;  // relative to cwd (/vol/content)
    return config::game_dir + p;
}

// 0777 under the umask (Android: 0770 + the folder's setgid group), like the app's Java side: another app holding
// the storage group (a sync tool, issue #70) can write into the save folders
void make_parent_dirs(const std::string& path) {
    for (size_t i = 1; i < path.size(); i++)
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0777);
}

// a file another app put there (a sync tool's copy of cking.sav, issue #70) may not be writable for this app; the
// folder is ours, so the file is swapped for an own copy of it before the game writes into it
void own_file_for_writing(const std::string& hp) {
    if (access(hp.c_str(), F_OK) != 0 || access(hp.c_str(), W_OK) == 0) return;
    std::string bytes;
    FILE* in = fopen(hp.c_str(), "rb");
    if (!in) {  // not even readable: never swap it for an empty file
        LOG("[fs] %s is another app's file this app can neither read nor write", hp.c_str());
        return;
    }
    char buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof buf, in)) > 0;) bytes.append(buf, n);
    bool read_ok = !ferror(in);
    fclose(in);
    if (!read_ok) return;
    std::string tmp = hp + ".own";
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out) return;
    bool ok = fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
    ok = fclose(out) == 0 && ok && rename(tmp.c_str(), hp.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    LOG("[fs] %s was not writable (another app's file): %s", hp.c_str(), ok ? "replaced by an own copy" : "could not replace it");
}

void fill_stat(uint32_t out, const struct stat& st) {
    memset(mem::ptr(out), 0, 0x64);
    bool dir = S_ISDIR(st.st_mode);
    st32(out + 0x00, dir ? 0x80000000u : 0x01000000u);
    st32(out + 0x04, 0x666);
    st32(out + 0x10, dir ? 0 : (uint32_t)st.st_size);
    st32(out + 0x14, dir ? 0 : (uint32_t)st.st_size);
}

// a save that could not be written (storage full): the game goes on and even says it has saved, so the player is told
void save_failed(const std::string& gpath, int err) {
    LOG("[save] %s could not be written (%s): the save before it stays", gpath.c_str(), strerror(err));
#ifdef __ANDROID__
    jni::save_failed();
#endif
}

FILE* open_save(const std::string& gpath, const std::string& hp, const std::string& mode, save_write::Target& t) {
    const bool main = gpath.size() >= 10 && !strcasecmp(gpath.c_str() + gpath.size() - 10, "/cking.sav");
    return save_write::open(hp, mode, main ? config::save_dir + "/earlier" : std::string(), t);
}

int32_t open_file(const std::string& gpath, const std::string& mode, uint32_t out_handle) {
    std::string hp = host_path(gpath);
    if (mode == "r" || mode == "rb") {  // online co-op: Link's files and colour masks from the 3D pack the game reads
        link_poses::note_open(gpath, hp);
        link_masks::note_open(gpath, hp);
    }
    // online co-op: a guest playing in the host's world writes no save of its own (upstream's; the fork has no
    // such join yet: never set)
    if (hlefs::g_block_saves && gpath.rfind("/vol/save", 0) == 0 && mode.find_first_of("wa+") != std::string::npos) {
        FILE* f = tmpfile();
        if (!f) return FS_NOT_FOUND;
        std::lock_guard<std::mutex> lk(g_fs_mutex);
        const uint32_t h = g_next_handle++;
        g_files[h] = {f, gpath, mode};
        st32(out_handle, h);
        return FS_OK;
    }
    if (mode.find_first_of("wa+") != std::string::npos) {
        make_parent_dirs(hp);
        own_file_for_writing(hp);
    }
    std::string m = mode;
    if (m.find('b') == std::string::npos) m += "b";
    if (mode == "r" || mode == "rb")  // seamless houses: the house in sea room 50's slot (mods/seamless_houses.cpp)
        if (std::string alt = mods::seamless_file(gpath); !alt.empty()) hp = alt;
    const bool save = gpath.rfind("/vol/save", 0) == 0 && mode.find_first_of("wa+") != std::string::npos;
    save_write::Target target;
    FILE* f = save ? open_save(gpath, hp, m, target) : fopen(hp.c_str(), m.c_str());
    if (!f && save && errno != ENOENT) {
        save_failed(gpath, errno);
        return FS_STORAGE_FULL;
    }
    TRACE("[fs] open %s (%s) -> %s", gpath.c_str(), mode.c_str(), f ? "ok" : "not found");
    if (mods::trace_on() && gpath.rfind("/vol/content", 0) == 0)  // seamless-houses: what a scene change loads
        mods::trace("fs open %s%s", gpath.c_str() + 12, f ? "" : " (not found)");
    if (!f) return FS_NOT_FOUND;
    // a written file (the saves): group read/write plus read for others, so a sync tool's copy of it stays readable
    // for this app (issue #70; no other app can enter files/ anyway)
    struct stat st;
    if (mode.find_first_of("wa+") != std::string::npos && fstat(fileno(f), &st) == 0 && st.st_uid == getuid() &&
        (st.st_mode & 0664) != 0664)
        fchmod(fileno(f), (st.st_mode & 07777) | 0664);
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    uint32_t h = g_next_handle++;
    g_files[h] = {f, gpath, m, save, target};
    st32(out_handle, h);
    return FS_OK;
}

FILE* file(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    auto it = g_files.find(h);
    return it == g_files.end() ? nullptr : it->second.f;
}

int32_t stat_path(const std::string& gpath, uint32_t out) {
    struct stat st;
    std::string hp = mods::seamless_file(gpath);  // (seamless houses: sea room 50's current archive)
    if (hp.empty()) hp = host_path(gpath);
    if (stat(hp.c_str(), &st) != 0) return FS_NOT_FOUND;
    fill_stat(out, st);
    return FS_OK;
}

int32_t open_dir(const std::string& gpath, uint32_t out_handle) {
    std::string hp = host_path(gpath), rel = content_rel(gpath);
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    std::vector<packs::DirEntry> extra = gpath == "/vol/content" || gpath == "/vol/content/" ? packs::content_entries("")
                                       : rel.empty() ? std::vector<packs::DirEntry>{} : packs::content_entries(rel);
    DIR* d = opendir(hp.c_str());
    TRACE("[fs] opendir %s -> %s", gpath.c_str(), d ? "ok" : extra.empty() ? "not found" : "mod packs only");
    if (!d && extra.empty()) return FS_NOT_FOUND;
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    uint32_t h = g_next_handle++;
    g_dirs[h] = {d, hp, gpath, 0, std::move(extra)};
    st32(out_handle, h);
    return FS_OK;
}

}  // namespace

// ---------------------------------------------------------------- FS
HLE(coreinit, FSInit) {}
HLE(coreinit, FSShutdown) {}
HLE(coreinit, FSAddClient) { ret(c, 0); }
HLE(coreinit, FSDelClient) { ret(c, 0); }
HLE(coreinit, FSInitCmdBlock) { memset(mem::ptr(arg(c, 0)), 0, 0xA80); }
HLE(coreinit, FSSetCmdPriority) { ret(c, 0); }
HLE(coreinit, FSSetStateChangeNotification) {}
HLE(coreinit, FSGetVolumeState) { ret(c, 1); }  // FS_VOLSTATE_READY
HLE(coreinit, FSGetLastError) { ret(c, 0); }
HLE(coreinit, FSGetLastErrorCodeForViewer) { ret(c, 0); }
HLE(coreinit, FSGetCwd) { mem::write_cstr(arg(c, 2), "/vol/content", arg(c, 3)); ret(c, FS_OK); }

HLE(coreinit, FSOpenFile) {
    ret(c, open_file(mem::read_cstr(arg(c, 2)), mem::read_cstr(arg(c, 3)), arg(c, 4)));
}

HLE(coreinit, FSCloseFile) {
    OpenFile of{};
    {
        std::lock_guard<std::mutex> lk(g_fs_mutex);
        auto it = g_files.find(arg(c, 2));
        if (it != g_files.end()) {
            of = std::move(it->second);
            g_files.erase(it);
        }
    }
    if (of.f && of.save) {
        BlockingScope b;  // (waits until it is on the disc)
        if (!save_write::commit(of.f, of.target)) save_failed(of.path, of.target.error ? of.target.error : errno);
    } else if (of.f) {
        fclose(of.f);
    }
    ret(c, FS_OK);
}

// Quest Logs that earlier builds stamped with the time since the start instead of the date (os_time.h)
// get the file's last-modified time as their date when the game reads them, and converted GameCube
// files stuck in Lenzo's Picto Box test get the Deluxe Picto Box (picto_quest.h); the game writes the
// result back with its next save. (Original project, devel 2dd617a3 / 42f6e3d3: #322, #306.)
bool story_file(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    const std::string& p = it->second.path;
    return p.size() >= 9 && !strcasecmp(p.c_str() + p.size() - 9, "cking.sav");
}
void repair_save_blocks(FILE* f, uint64_t start, uint32_t dst, size_t n) {
    struct stat st;
    if (fstat(fileno(f), &st) != 0) return;
    const int64_t stamp = os_time::from_unix((int64_t)st.st_mtime);
    for (uint32_t k = 0; k < 3; k++) {
        const uint64_t block = (uint64_t)k * os_time::kSaveBlock;
        if (block < start || block + os_time::kSaveBlock > start + n) continue;
        uint8_t* data = mem::ptr(dst + (uint32_t)(block - start));
        if (os_time::repair_save_stamp(data, stamp))
            LOG("[save] Quest Log %u had no save date (earlier builds): using the file's date", k + 1);
        if (picto_quest::repair(data))
            LOG("[save] Quest Log %u (converted GameCube save): Lenzo's test passed without the Deluxe Picto Box, "
                "given now as in HD", k + 1);
    }
}

HLE(coreinit, FSReadFile) {
    uint32_t dst = arg(c, 2), size = arg(c, 3), count = arg(c, 4);
    FILE* f = file(arg(c, 5));
    if (!f || size == 0) { ret(c, 0); return; }
    const long start = story_file(arg(c, 5)) ? ftell(f) : -1;
    size_t n;
    {
        BlockingScope b;  // the calling thread waits for the disc; others on its core run
        ss::prepare_host_write(dst, size * count);
        const auto t0 = std::chrono::steady_clock::now();
        n = fread(mem::ptr(dst), 1, (size_t)size * count, f);
        if (mods::trace_on() && start < 0)
            mods::trace("fs read %zu bytes in %.2f ms", n,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (start >= 0) repair_save_blocks(f, (uint64_t)start, dst, n);
        memw::mark(dst, (uint32_t)n);  // DMA on the console: no flush follows
    }
    ret(c, (uint32_t)(n / size));
}

HLE(coreinit, FSWriteFile) {
    uint32_t src = arg(c, 2), size = arg(c, 3), count = arg(c, 4);
    FILE* f = file(arg(c, 5));
    if (!f || size == 0) { ret(c, 0); return; }
    size_t n;
    bool ok;
    int err;
    {
        BlockingScope b;
        n = fwrite(mem::ptr(src), 1, (size_t)size * count, f);
        ok = fflush(f) == 0 && n == (size_t)size * count;
        err = errno;
    }
    static const bool fail = getenv("WWHD_SAVE_FAIL") != nullptr;  // testing: as with full storage
    if (fail) ok = false, err = ENOSPC;
    {
        std::lock_guard<std::mutex> lk(g_fs_mutex);
        if (auto it = g_files.find(arg(c, 5)); it != g_files.end()) {
            it->second.target.dirty = true;
            if (!ok) it->second.target.failed = true, it->second.target.error = err;
        }
    }
    if (!ok) {
        LOG("[fs] write failed: %s", strerror(err));
        ret(c, FS_STORAGE_FULL);  // (closing the file tells the player)
        return;
    }
    ret(c, (uint32_t)(n / size));
}

HLE(coreinit, FSSetPosFile) {
    FILE* f = file(arg(c, 2));
    ret(c, f && fseek(f, arg(c, 3), SEEK_SET) == 0 ? FS_OK : FS_ACCESS_ERROR);
}

HLE(coreinit, FSGetStat) { ret(c, stat_path(mem::read_cstr(arg(c, 2)), arg(c, 3))); }

HLE(coreinit, FSGetStatFile) {
    FILE* f = file(arg(c, 2));
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0) { ret(c, FS_NOT_FOUND); return; }
    fill_stat(arg(c, 3), st);
    ret(c, FS_OK);
}

HLE(coreinit, FSOpenDir) { ret(c, open_dir(mem::read_cstr(arg(c, 2)), arg(c, 3))); }

HLE(coreinit, FSReadDir) {
    uint32_t out = arg(c, 3);
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    auto it = g_dirs.find(arg(c, 2));
    if (it == g_dirs.end()) { ret(c, FS_NOT_DIR); return; }
    OpenDir& od = it->second;
    auto lower = [](std::string s) {
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        return s;
    };
    struct dirent* de;
    while (od.d && (de = readdir(od.d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        if (stat((od.path + "/" + de->d_name).c_str(), &st) != 0) continue;
        if (!od.extra.empty()) {  // a pack's file of the same name stands in for it
            od.seen.push_back(lower(de->d_name));
            for (auto& e : od.extra)
                if (lower(e.name) == od.seen.back()) stat(e.host.c_str(), &st);
        }
        fill_stat(out, st);
        mem::write_cstr(out + 0x64, de->d_name, 256);
        od.read++;
        ret(c, FS_OK);
        return;
    }
    while (od.extraPos < od.extra.size()) {  // then what only the mod packs have
        const packs::DirEntry& e = od.extra[od.extraPos++];
        if (std::find(od.seen.begin(), od.seen.end(), lower(e.name)) != od.seen.end()) continue;
        struct stat st;
        if (stat(e.host.c_str(), &st) != 0) continue;
        fill_stat(out, st);
        mem::write_cstr(out + 0x64, e.name.c_str(), 256);
        od.read++;
        ret(c, FS_OK);
        return;
    }
    ret(c, FS_END);
}

HLE(coreinit, FSCloseDir) {
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    auto it = g_dirs.find(arg(c, 2));
    if (it != g_dirs.end()) {
        if (it->second.d) closedir(it->second.d);
        g_dirs.erase(it);
    }
    ret(c, FS_OK);
}

// ---------------------------------------------------------------- nn_save
// Saves live in <save dir>/<account slot or "common">/<path>
static std::string save_path(uint32_t slot, const std::string& p) {
    std::string base = slot == 0xFF ? "/vol/save/common" : "/vol/save/user";
    return base + (p.empty() || p[0] == '/' ? "" : "/") + p;
}

HLE(nn_save, SAVEInit) { ret(c, 0); }
HLE(nn_save, SAVEShutdown) {}
HLE(nn_save, SAVEInitSaveDir) {
    make_parent_dirs(host_path(save_path(arg(c, 0), "x")));
    ret(c, 0);
}
HLE(nn_save, SAVEFlushQuota) { ret(c, 0); }
HLE(nn_save, SAVEOpenFile) {
    ret(c, open_file(save_path(arg(c, 2), mem::read_cstr(arg(c, 3))), mem::read_cstr(arg(c, 4)), arg(c, 5)));
}
HLE(nn_save, SAVEGetStat) { ret(c, stat_path(save_path(arg(c, 2), mem::read_cstr(arg(c, 3))), arg(c, 4))); }
HLE(nn_save, SAVEOpenDir) {
    std::string gp = save_path(arg(c, 2), mem::read_cstr(arg(c, 3)));
    make_parent_dirs(host_path(gp) + "/");
    ret(c, open_dir(gp, arg(c, 4)));
}

// ---------------------------------------------------------------- save states: open files
#include <algorithm>
#include <vector>

void fs_ss_save(ss::Writer& w) {
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    w.u32(g_next_handle);
    std::vector<uint32_t> keys;
    for (auto& [h, f] : g_files) keys.push_back(h);
    std::sort(keys.begin(), keys.end());
    w.u32((uint32_t)keys.size());
    for (uint32_t h : keys) {
        OpenFile& f = g_files[h];
        w.u32(h);
        w.str(f.path);
        w.str(f.mode);
        w.u64((uint64_t)ftello(f.f));
    }
    keys.clear();
    for (auto& [h, d] : g_dirs) keys.push_back(h);
    std::sort(keys.begin(), keys.end());
    w.u32((uint32_t)keys.size());
    for (uint32_t h : keys) {
        w.u32(h);
        w.str(g_dirs[h].gpath);
        w.u32(g_dirs[h].read);
    }
}

void fs_ss_load(ss::Reader& r) {
    std::lock_guard<std::mutex> lk(g_fs_mutex);
    uint32_t next = r.u32();
    for (auto& [h, f] : g_files) {
        if (f.save) save_write::discard(f.f, f.target);
        else fclose(f.f);
    }
    g_files.clear();
    for (auto& [h, d] : g_dirs)
        if (d.d) closedir(d.d);
    g_dirs.clear();
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && r.ok; i++) {
        uint32_t h = r.u32();
        std::string gp = r.str(), mode = r.str();
        uint64_t pos = r.u64();
        // reopening must not truncate or create: writers continue in update mode
        std::string m = mode.find_first_of("wa+") != std::string::npos ? "r+b" : "rb";
        const bool save = m == "r+b" && gp.rfind("/vol/save", 0) == 0;
        save_write::Target target;
        FILE* f = save ? open_save(gp, host_path(gp), m, target) : fopen(host_path(gp).c_str(), m.c_str());
        if (!f) {
            LOG("[savestate] cannot reopen %s", gp.c_str());
            continue;
        }
        fseeko(f, (off_t)pos, SEEK_SET);
        g_files[h] = {f, gp, mode, save, target};
    }
    n = r.u32();
    for (uint32_t i = 0; i < n && r.ok; i++) {
        uint32_t h = r.u32();
        std::string gp = r.str();
        uint32_t read = r.u32();
        DIR* d = opendir(host_path(gp).c_str());
        if (!d) continue;
        OpenDir od{d, host_path(gp), gp, 0};
        while (od.read < read) {
            struct dirent* de = readdir(d);
            if (!de) break;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            od.read++;
        }
        g_dirs[h] = od;
    }
    g_next_handle = std::max(g_next_handle, next);
}
