// Tests of hle/save_write.h on the PC:
//   g++ -std=c++20 -fsanitize=address,undefined runtime/tools/save_write_test.cpp -o /tmp/t && /tmp/t <empty folder>
#include "../src/hle/save_write.h"

#include <sys/resource.h>

#include <csignal>
#include <cstdlib>

using namespace save_write;
static int g_bad = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); g_bad++; } } while (0)

static void put(const std::string& p, const std::string& s, time_t at = 0) {
    FILE* f = fopen(p.c_str(), "wb");
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
    if (at) {
        timespec t[2] = {{at, 0}, {at, 0}};
        utimensat(AT_FDCWD, p.c_str(), t, 0);
    }
}
static bool there(const std::string& p) { return access(p.c_str(), F_OK) == 0; }

int main(int, char** argv) {
    const std::string d = argv[1], p = d + "/cking.sav", e = d + "/earlier";
    Target t;
    // new file
    FILE* f = open(p, "wb", e, t);
    CHECK(f);
    fwrite("one", 1, 3, f);
    CHECK(!there(p));
    CHECK(commit(f, t) && read_all(p) == "one" && !there(p + ".part"));
    // r+ of a missing file: as fopen
    CHECK(!open(d + "/none", "r+b", "", t) && errno == ENOENT && !there(d + "/none.part"));
    // the app ends mid-save (never closed): the old file stays, the next save cleans up
    f = open(p, "wb", e, t);
    fwrite("tw", 1, 2, f);
    fflush(f);
    CHECK(read_all(p) == "one");
    fclose(f);
    // in place: only a part changes
    f = open(p, "r+b", e, t);
    fseek(f, 1, SEEK_SET);
    fwrite("X", 1, 1, f);
    t.dirty = true;
    CHECK(read_all(p) == "one");
    CHECK(commit(f, t) && read_all(p) == "oXe");
    // opened, nothing written; a failed write; discarded
    f = open(p, "r+b", e, t);
    CHECK(commit(f, t) && read_all(p) == "oXe" && !there(p + ".part"));
    f = open(p, "wb", e, t);
    t.failed = true;
    CHECK(!commit(f, t) && read_all(p) == "oXe" && !there(p + ".part"));
    f = open(p, "wb", e, t);
    discard(f, t);
    CHECK(read_all(p) == "oXe" && !there(p + ".part"));
    // append
    f = open(p, "ab", e, t);
    fwrite("+", 1, 1, f);
    t.dirty = true;
    CHECK(commit(f, t) && read_all(p) == "oXe+");
    // kept versions: at least 10 minutes apart, 5 at most, the newest ones
    system(("rm -rf '" + e + "'").c_str());
    const time_t t0 = 1700000000;
    for (int i = 0; i < 20; i++) {
        put(p, "v" + std::to_string(i), t0 + i * 240);  // a save every 4 minutes
        f = open(p, "wb", e, t);
        fwrite("new", 1, 3, f);
        CHECK(commit(f, t) && read_all(p) == "new");
    }
    auto v = earlier_files(e);
    CHECK(v.size() == 5);
    CHECK(!v.empty() && read_all(e + "/" + v.back()) == "v18");
    CHECK(!v.empty() && read_all(e + "/" + v.front()) == "v6");
    // the same contents again: not kept twice
    put(p, "v18", t0 + 100000);
    f = open(p, "wb", e, t);
    CHECK(commit(f, t) && earlier_files(e) == v);
    // no room (here: a file size limit): the old save stays and it is told
    {
        const std::string q = d + "/full.sav", old(8966, 'a'), b(8966, 'b');
        put(q, old);
        signal(SIGXFSZ, SIG_IGN);
        rlimit was, small;
        getrlimit(RLIMIT_FSIZE, &was);
        small = was;
        small.rlim_cur = 4096;
        setrlimit(RLIMIT_FSIZE, &small);
        f = open(q, "wb", "", t);
        CHECK(f);
        if (fwrite(b.data(), 1, b.size(), f) != b.size() || fflush(f) != 0) t.failed = true;
        CHECK(t.failed && !commit(f, t) && read_all(q) == old && !there(q + ".part"));
        f = open(q, "r+b", "", t);  // no room for a copy: written in place
        CHECK(f && t.part.empty() && !there(q + ".part"));
        fwrite("c", 1, 1, f);
        t.dirty = true;
        CHECK(commit(f, t) && read_all(q)[0] == 'c' && read_all(q).size() == old.size());
        setrlimit(RLIMIT_FSIZE, &was);
    }
    printf(g_bad ? "%d checks failed\n" : "all checks passed\n", g_bad);
    return g_bad != 0;
}
