// The game's save files are written beside the old ones and take their place when complete: an app
// ended while the game saves (low memory, a crash, an empty battery) leaves the save before it. Full storage
// is reported instead of leaving a cut-off file. Of cking.sav (the three files) the last few are kept in
// <save folder>/earlier (Options > Saves > Earlier saves). Used by fs.cpp; no game or app types here, so it
// compiles alone (runtime/tools/save_write_test.cpp).
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace save_write {

struct Target {
    std::string path;     // the save file
    std::string part;     // what is written ("": the file itself, in place)
    std::string earlier;  // the folder its replaced versions go to ("": none kept)
    bool dirty = false;   // something to put in place
    bool failed = false;  // a write went wrong: the old file stays
    int error = 0;        // ... why (errno)
};

constexpr int kKeepEarlier = 5;            // versions kept
constexpr time_t kEarlierApart = 10 * 60;  // ... at least this long apart

inline bool copy_file(const std::string& from, const std::string& to, bool sync) {
    FILE* in = fopen(from.c_str(), "rb");
    if (!in) return false;
    FILE* out = fopen(to.c_str(), "wb");
    if (!out) {
        const int e = errno;
        fclose(in);
        errno = e;
        return false;
    }
    char buf[65536];
    bool ok = true;
    for (size_t n; ok && (n = fread(buf, 1, sizeof buf, in)) > 0;) ok = fwrite(buf, 1, n, out) == n;
    ok = ok && !ferror(in);
    ok = fflush(out) == 0 && ok;
    if (ok && sync) ok = fsync(fileno(out)) == 0;
    int e = errno;
    fclose(in);
    if (fclose(out) != 0 && ok) ok = false, e = errno;
    if (!ok) unlink(to.c_str());
    errno = e;
    return ok;
}

inline std::string read_all(const std::string& path) {
    std::string s;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[16384];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) s.append(buf, n);
        fclose(f);
    }
    return s;
}

// the kept versions' names, the oldest first (named by their time: cking-20261224-081530.sav)
inline std::vector<std::string> earlier_files(const std::string& dir) {
    std::vector<std::string> v;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.rfind("cking-", 0) == 0 && n.size() > 4 && n.compare(n.size() - 4, 4, ".sav") == 0) v.push_back(n);
        }
        closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}

// `path` is about to be replaced: a copy of it into `dir`. Never stops the save itself.
inline void keep_earlier(const std::string& path, const std::string& dir) {
    struct stat st, last;
    if (stat(path.c_str(), &st) != 0 || st.st_size == 0) return;
    std::vector<std::string> have = earlier_files(dir);
    if (!have.empty() && stat((dir + "/" + have.back()).c_str(), &last) == 0) {
        const time_t apart = st.st_mtime - last.st_mtime;
        if (apart >= 0 && apart < kEarlierApart) return;
        if (last.st_size == st.st_size && read_all(dir + "/" + have.back()) == read_all(path)) return;
    }
    mkdir(dir.c_str(), 0777);
    char name[40];
    struct tm tm{};
    localtime_r(&st.st_mtime, &tm);
    strftime(name, sizeof name, "/cking-%Y%m%d-%H%M%S.sav", &tm);
    const std::string to = dir + name, part = to + ".part";
    if (!copy_file(path, part, false)) return;
    const struct timespec times[2] = {{st.st_mtime, 0}, {st.st_mtime, 0}};
    utimensat(AT_FDCWD, part.c_str(), times, 0);
    if (rename(part.c_str(), to.c_str()) != 0) {
        unlink(part.c_str());
        return;
    }
    have = earlier_files(dir);
    for (size_t i = 0; i + kKeepEarlier < have.size(); i++) unlink((dir + "/" + have[i]).c_str());
}

// Opens a save file for writing (mode w, w+, r+, a ..., with or without b). Null: errno says why
// (ENOENT: r+ of a file that isn't there, as fopen).
inline FILE* open(const std::string& path, const std::string& mode, const std::string& earlier, Target& t) {
    t = Target{};
    t.path = path;
    t.earlier = earlier;
    t.part = path + ".part";
    unlink(t.part.c_str());  // (left by a save that never finished)
    if (mode[0] == 'w') {
        t.dirty = true;
        return fopen(t.part.c_str(), mode.c_str());
    }
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        if (copy_file(path, t.part, false))
            if (FILE* f = fopen(t.part.c_str(), mode.c_str())) return f;
        // no room for a copy: written in place, which needs none
        unlink(t.part.c_str());
        t.part.clear();
    } else if (mode[0] == 'r') {
        errno = ENOENT;
        return nullptr;
    }
    if (t.part.empty()) return fopen(path.c_str(), mode.c_str());
    return fopen(t.part.c_str(), mode.c_str());
}

// Closes it and puts it in place: false if the save could not be written (the old file is still there)
inline bool commit(FILE* f, const Target& t) {
    bool ok = fflush(f) == 0 && !ferror(f) && !t.failed;
    if (ok && t.dirty && !t.earlier.empty()) ok = fsync(fileno(f)) == 0;  // on the disc before it replaces the old one
    ok = fclose(f) == 0 && ok;
    if (t.part.empty()) return ok;
    if (ok && t.dirty) {
        if (!t.earlier.empty()) keep_earlier(t.path, t.earlier);
        ok = rename(t.part.c_str(), t.path.c_str()) == 0;
    }
    if (!ok || !t.dirty) {
        const int e = errno;
        unlink(t.part.c_str());
        errno = e;
    }
    return ok;
}

// closes it without putting it in place (a save state is loaded over it)
inline void discard(FILE* f, const Target& t) {
    fclose(f);
    if (!t.part.empty()) unlink(t.part.c_str());
}

}  // namespace save_write
