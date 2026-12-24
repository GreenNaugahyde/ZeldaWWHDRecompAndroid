// Mod pack import (ModPacks.java): unpacking a zip or RAR archive with libarchive into a folder.
#include <archive.h>
#include <archive_entry.h>
#include <jni.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

void make_dirs(const std::string& path) {
    for (size_t i = 1; i < path.size(); i++)
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
}

// "" when the entry name is unsafe (absolute, "..", empty parts)
std::string safe_name(std::string n) {
    for (char& c : n)
        if (c == '\\') c = '/';
    if (!n.empty() && n[0] == '/') return "";
    std::string out;
    size_t i = 0;
    while (i <= n.size()) {
        size_t e = n.find('/', i);
        if (e == std::string::npos) e = n.size();
        std::string part = n.substr(i, e - i);
        if (part == "..") return "";
        if (!part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
        i = e + 1;
    }
    return out;
}

// room left where the files go; unpacking stops before the phone is full (also for an archive that unpacks to
// far more than its size)
constexpr uint64_t kLeaveFree = 300ull << 20;
uint64_t free_bytes(const std::string& dir) {
    struct statvfs v;
    return statvfs(dir.c_str(), &v) == 0 ? (uint64_t)v.f_bavail * v.f_frsize : UINT64_MAX;
}
const char* reason(archive* a) {
    const char* s = archive_error_string(a);
    return s ? s : "unreadable";
}

// null when done, else why not
std::string extract(int fd, const std::string& dest) {
    archive* a = archive_read_new();
    archive_read_support_format_zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_format_7zip(a);  // (stored, deflate, LZMA/LZMA2 through liblzma)
    std::string err;
    if (archive_read_open_fd(a, fd, 1 << 16) != ARCHIVE_OK) {
        err = std::string("not an archive this app can read (zip, RAR): ") + reason(a);
        archive_read_free(a);
        return err;
    }
    archive_entry* entry;
    char buf[1 << 16];
    uint64_t sinceCheck = kLeaveFree;  // (looks at the first block)
    int r;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        if (archive_entry_is_encrypted(entry)) {
            err = "the archive is password protected";
            break;
        }
        if (archive_entry_filetype(entry) != AE_IFREG) continue;  // folders come with their files; no links
        // (a name outside ASCII has no form in the "C" locale: then as UTF-8)
        const char* raw = archive_entry_pathname(entry);
        if (!raw) raw = archive_entry_pathname_utf8(entry);
        if (!raw) {
            err = "a file name in the archive cannot be read";
            break;
        }
        std::string name = safe_name(raw);
        if (name.empty()) continue;
        std::string path = dest + "/" + name;
        make_dirs(path);
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            err = "cannot write " + path;
            break;
        }
        la_ssize_t n;
        bool written = true;
        while ((n = archive_read_data(a, buf, sizeof buf)) > 0) {
            if ((sinceCheck += (uint64_t)n) >= (32u << 20)) {
                sinceCheck = 0;
                if (free_bytes(dest) < kLeaveFree) {
                    errno = ENOSPC;
                    written = false;
                    break;
                }
            }
            if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
                written = false;
                break;
            }
        }
        int e = errno;
        if (fclose(f) != 0 && written) written = false, e = errno;
        if (!written) {
            err = name + ": " + strerror(e);
            break;
        }
        if (n < 0) {
            err = std::string(name) + ": " + reason(a);
            break;
        }
    }
    if (err.empty() && r != ARCHIVE_EOF) err = std::string("damaged archive: ") + reason(a);
    archive_read_free(a);
    return err;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL Java_org_wwhdrecomp_app_Native_extractModArchive(JNIEnv* env, jclass, jint fd, jstring destDir) {
    const char* d = env->GetStringUTFChars(destDir, nullptr);
    std::string dest = d;
    env->ReleaseStringUTFChars(destDir, d);
    mkdir(dest.c_str(), 0755);
    int own = dup(fd);  // libarchive reads it; the caller keeps its own
    std::string err = extract(own, dest);
    close(own);
    for (char& c : err)
        if ((unsigned char)c >= 0x80) c = '?';  // (a file name in any encoding: NewStringUTF takes only its own)
    return err.empty() ? nullptr : env->NewStringUTF(err.c_str());
}
