// SPDX-License-Identifier: MPL-2.0
// Android: the "Keep off the fastest cores" setting (core_choice.h has the rules, core_mover.h the system calls), after
// the original project's platform/core_choice.cpp (#813). Ours differs in the way back: platform.cpp places the game and
// render threads again itself (place_frame_threads), as frame interpolation may have been switched meanwhile.
#ifdef __ANDROID__
#include "core_mover.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "platform.h"
#include "runtime.h"

namespace core_choice {
namespace {
struct Shared {
    std::mutex mu;
    std::condition_variable wake;
    Mover<LinuxSystem> mover;
    std::chrono::steady_clock::time_point read_at{};
    bool running = false;  // the keeper thread (started with the first "on")
    bool on = false;
};
// (never destroyed: the keeper thread runs until the process ends)
Shared& shared() {
    static Shared* s = new Shared;
    return *s;
}
std::atomic<int> g_chosen{-1};  // -1: not asked yet
std::atomic<Mask> g_rest{0};    // active_rest()

// The layout doesn't change, but while a core is offline its figures may be missing: until it is known it is read
// again, at most every 2 s.
const Layout& layout_locked(Shared& s) {
    const auto now = std::chrono::steady_clock::now();
    if (s.mover.layout.state == State::kUnreadable &&
        (s.read_at == std::chrono::steady_clock::time_point{} || now - s.read_at >= std::chrono::seconds(2))) {
        s.read_at = now;
        s.mover.layout = layout(read_cores("/sys/devices/system/cpu", int(sysconf(_SC_NPROCESSORS_CONF))));
    }
    return s.mover.layout;
}

std::string g_logged;  // the last line (the keeper thread's)

void log_sweep(const Mover<LinuxSystem>& m, const Mover<LinuxSystem>::Result& r) {
    static int lines = 0;
    if (m.frame_threads.empty()) return;  // (nothing to say before the game runs)
    char line[256];
    if (r.refused)
        snprintf(line, sizeof line, "[perf] keep off the fastest cores: the system refused cores %s for %d frame threads (%s)",
                 names(m.layout.frame).c_str(), r.refused, strerror(r.error));
    else
        snprintf(line, sizeof line, "[perf] keep off the fastest cores: on, %s left free; frame threads on cores %s, other threads on %s",
                 names(m.layout.fastest).c_str(), names(r.frame_now).c_str(), names(m.layout.rest).c_str());
    if (g_logged == line || lines >= 40) return;  // a line for each change, not for every check
    g_logged = line;
    lines++;
    LOG("%s", line);
}

void keeper() {
    platform::set_thread_name("core choice");
    Shared& s = shared();
    std::unique_lock lk(s.mu);
    bool applied = false, told = false;
    for (;;) {
        if (s.on) {
            if (layout_locked(s).usable()) {
                applied = true;
                g_rest = s.mover.layout.rest;
                log_sweep(s.mover, s.mover.sweep());
            } else if (!told) {
                told = true;
                LOG("[perf] keep off the fastest cores: %s", status(s.mover.layout, true).c_str());
            }
            s.wake.wait_for(lk, std::chrono::seconds(2));
        } else {
            if (applied) {
                applied = false;
                g_rest = 0;
                g_logged.clear();
                s.mover.restore();
                lk.unlock();  // (platform.cpp's lock is taken before ours elsewhere)
                platform::place_frame_threads();
                LOG("[perf] keep off the fastest cores: off, threads placed as before");
                lk.lock();
                continue;  // (switched on again meanwhile?)
            }
            s.wake.wait(lk);
        }
    }
}
}  // namespace

bool chosen() {
    int v = g_chosen.load();
    if (v < 0) {
        const char* e = getenv("WWHD_AVOID_FASTEST_CORES");
        g_chosen = v = e && atoi(e) != 0;
    }
    return v != 0;
}
void choose(bool on) {
    g_chosen = on;
    Shared& s = shared();
    std::lock_guard lk(s.mu);
    if (s.on == on) return;
    s.on = on;
    if (on && !s.running) {
        s.running = true;
        std::thread(keeper).detach();
    }
    s.wake.notify_all();
}
int device_state() {
    Shared& s = shared();
    std::lock_guard lk(s.mu);
    return (int)layout_locked(s).state;
}
Mask active_rest() { return g_rest.load(std::memory_order_relaxed); }
void frame_thread() {
    Shared& s = shared();
    std::lock_guard lk(s.mu);
    const pid_t tid = gettid();
    s.mover.frame_threads.insert(tid);
    if (!s.mover.pinned) s.mover.pinned = s.mover.sys.cores_of(tid);
    s.wake.notify_all();  // (moved now, not at the next check)
}
}  // namespace core_choice
#endif
