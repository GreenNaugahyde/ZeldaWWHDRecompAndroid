// AAudio output (Android 8+) pulling from a single-producer ring buffer, like the CoreAudio backend.
// WWHD_AUDIO_DUMP=file.wav additionally records everything pushed by the game.
// WWHD_NO_AUDIO=1 skips opening the device (the mix still runs and can be dumped).
#include <aaudio/AAudio.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "audio_out.h"
#include "runtime.h"

namespace audio {
namespace {

constexpr int kCapacity = 1 << 15;  // frames (~680 ms)
// Android output paths buffer more than CoreAudio; a little more headroom avoids underruns when
// the device asks for its larger bursts
constexpr int kTarget = kRate * 60 / 1000;

int16_t g_ring[kCapacity * 2];
std::atomic<uint32_t> g_read{0}, g_write{0};
std::atomic<bool> g_started{false};
std::atomic<bool> g_active{false};  // a stream exists and consumes the ring
std::atomic<bool> g_flush{false};   // consumer skips everything queued (a save state was loaded)
std::atomic<bool> g_muted{false};   // silence goes in instead of the game's sound
std::mutex g_stream_mutex;
AAudioStream* g_stream = nullptr;
float g_volume = 1.0f;

std::atomic<uint64_t> g_underrun{0}, g_dropped{0};

FILE* g_dump = nullptr;
uint32_t g_dump_frames = 0;

void write_wav_header() {
    uint32_t data = g_dump_frames * 4;
    uint8_t h[44];
    auto u32 = [&](int o, uint32_t v) { memcpy(h + o, &v, 4); };
    auto u16 = [&](int o, uint16_t v) { memcpy(h + o, &v, 2); };
    memcpy(h, "RIFF", 4);
    u32(4, 36 + data);
    memcpy(h + 8, "WAVEfmt ", 8);
    u32(16, 16);
    u16(20, 1);
    u16(22, 2);
    u32(24, kRate);
    u32(28, kRate * 4);
    u16(32, 4);
    u16(34, 16);
    memcpy(h + 36, "data", 4);
    u32(40, data);
    long pos = ftell(g_dump);
    fseek(g_dump, 0, SEEK_SET);
    fwrite(h, 1, 44, g_dump);
    fseek(g_dump, pos, SEEK_SET);
    fflush(g_dump);
}

std::atomic<uint32_t> g_renders{0};  // times the output asked for sound
aaudio_data_callback_result_t render(AAudioStream*, void*, void* data, int32_t frames) {
    g_renders.fetch_add(1, std::memory_order_relaxed);
    auto* out = (int16_t*)data;
    uint32_t r = g_read.load(std::memory_order_relaxed), w = g_write.load(std::memory_order_acquire);
    if (g_flush.exchange(false)) r = w;
    uint32_t avail = w - r, n = std::min<uint32_t>(avail, (uint32_t)frames);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (r + i) & (kCapacity - 1);
        out[i * 2] = g_ring[idx * 2];
        out[i * 2 + 1] = g_ring[idx * 2 + 1];
    }
    if (g_volume != 1.0f)
        for (uint32_t i = 0; i < n * 2; i++) out[i] = (int16_t)(out[i] * g_volume);
    if (n < (uint32_t)frames) {  // underrun: silence
        memset(out + n * 2, 0, (frames - n) * 4);
        g_underrun += frames - n;
    }
    g_read.store(r + n, std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void open_stream();
void retry_normal();
bool g_paused = false;  // the app is in the background (g_stream_mutex)
std::atomic<bool> g_low_latency{true};

// the device went away (headphones unplugged, Bluetooth switch): reopen on another thread, as
// AAudio requires
void on_error(AAudioStream*, void*, aaudio_result_t err) {
    std::thread([err] {  // (any error: the stream has stopped for good)
        std::lock_guard<std::mutex> lk(g_stream_mutex);
        if (g_stream) {
            AAudioStream_close(g_stream);
            g_stream = nullptr;
        }
        g_active = false;
        if (g_paused) return;  // opened again on resume
        LOG("[audio] output gone (%s), reopening", AAudio_convertResultToText(err));
        open_stream();
        if (!g_stream && !g_low_latency) retry_normal();  // (after a failed low-latency open it retries by itself)
    }).detach();
}

// The low-latency output: on some systems it takes the phone's audio service down (seen on a Mi 9 with Android 17: the
// vendor's audio HAL crashes making the shared buffer, at every start; the open takes ~8 s and
// often fails: no sound at all). After a failed open the normal output is used for this start. After two starts in
// a row with a failed or slow open, the next ones go straight to it (once may be chance: a busy phone, a call):
// counted in no_low_latency_audio with the system build, so a system update tries low latency again.
const char* kNoLowLatency = "no_low_latency_audio";
std::string system_build() {
    char b[PROP_VALUE_MAX] = {};
    __system_property_get("ro.build.fingerprint", b);
    return b;
}
std::string marker_path() {
    return config::cache_dir.empty() ? std::string() : config::cache_dir + "/" + kNoLowLatency;
}

// testing: WWHD_LOW_LATENCY_FAIL=open, start or stall; set (also to none), low latency is tried whatever was counted
bool low_latency_test(const char* what) {
    static const char* const fail = getenv("WWHD_LOW_LATENCY_FAIL");
    return fail && !strcmp(fail, what);
}

constexpr int kFailedStarts = 2;
int failed_starts() {
    std::string build;
    int n = 0;
    if (const std::string p = marker_path(); !p.empty()) std::ifstream(p) >> build >> n;
    return !build.empty() && build == system_build() ? std::max(n, 1) : 0;
}
void note_low_latency(bool failed) {  // the first open of this start decides
    static bool noted = false;
    const std::string p = marker_path();
    if (noted || p.empty()) return;
    noted = true;
    if (!failed) {
        unlink(p.c_str());
        return;
    }
    const int n = failed_starts() + 1;
    std::ofstream(p) << system_build() << " " << n;
}

void retry_normal() {  // the audio service may still be starting again: a few tries
    std::thread([] {
        for (int i = 0; i < 10; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(i ? 1500 : 500));
            std::lock_guard<std::mutex> lk(g_stream_mutex);
            if (g_stream || g_paused) return;
            open_stream();
            if (g_stream) return;
        }
        LOG("[audio] no output: given up");
    }).detach();
}

void low_latency_failed() {
    note_low_latency(true);
    g_low_latency = false;
    LOG("[audio] low latency failed: trying the normal output");
    retry_normal();
}

// started: good once it also asks for sound (an output that never does is silent without any error)
void check_low_latency(bool slow) {
    const uint32_t before = g_renders;
    std::thread([slow, before, stream = g_stream] {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::lock_guard<std::mutex> lk(g_stream_mutex);
        if (g_stream != stream || g_paused) return;  // (closed or in the background meanwhile: nothing known)
        if (g_renders == before || low_latency_test("stall")) {
            LOG("[audio] the output runs but asks for no sound");
            AAudioStream_close(g_stream);
            g_stream = nullptr;
            g_active = false;
            low_latency_failed();
            return;
        }
        if (slow) LOG("[audio] the low-latency output was slow to open");
        note_low_latency(slow);
    }).detach();
}

void open_stream() {  // g_stream_mutex held
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) {
        LOG("[audio] AAudio unavailable");
        return;
    }
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, kRate);
    const bool low = g_low_latency;
    AAudioStreamBuilder_setPerformanceMode(b, low ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY : AAUDIO_PERFORMANCE_MODE_NONE);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setDataCallback(b, render, nullptr);
    AAudioStreamBuilder_setErrorCallback(b, on_error, nullptr);
    const auto t0 = std::chrono::steady_clock::now();
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &g_stream);
    AAudioStreamBuilder_delete(b);
    if (low && r == AAUDIO_OK && low_latency_test("open")) {
        AAudioStream_close(g_stream);
        r = AAUDIO_ERROR_UNAVAILABLE;
    }
    if (r != AAUDIO_OK) {
        LOG("[audio] cannot open output stream: %s", AAudio_convertResultToText(r));
        g_stream = nullptr;
        if (low) low_latency_failed();
        return;
    }
    // the device may run at another rate (AAudio resamples since Android 10); the burst size tells
    // how much it pulls at a time
    int32_t burst = AAudioStream_getFramesPerBurst(g_stream);
    AAudioStream_setBufferSizeInFrames(g_stream, burst * 2);
    r = low && low_latency_test("start") ? AAUDIO_ERROR_INVALID_STATE : AAudioStream_requestStart(g_stream);
    if (r != AAUDIO_OK) {
        LOG("[audio] cannot start output stream: %s", AAudio_convertResultToText(r));
        AAudioStream_close(g_stream);
        g_stream = nullptr;
        if (low) low_latency_failed();
        return;
    }
    g_active = true;
    // (seconds: the audio service went down and came back; it may even have opened in the end)
    if (low) check_low_latency(std::chrono::steady_clock::now() - t0 > std::chrono::seconds(3));
    LOG("[audio] AAudio output started (%d Hz stereo, burst %d frames)", AAudioStream_getSampleRate(g_stream), burst);
}

}  // namespace

void init() {
    if (g_started.exchange(true)) return;
    if (const char* p = getenv("WWHD_AUDIO_DUMP")) {
        g_dump = fopen(p, "wb");
        if (g_dump) {
            write_wav_header();
            fseek(g_dump, 44, SEEK_SET);
        }
    }
    if (getenv("WWHD_NO_AUDIO")) return;
    // debug: WWHD_AUDIO_VOLUME=0..1 scales the output (e.g. silent tests of the real output path)
    if (const char* v = getenv("WWHD_AUDIO_VOLUME")) g_volume = std::clamp((float)atof(v), 0.0f, 1.0f);
    if (failed_starts() >= kFailedStarts && !getenv("WWHD_LOW_LATENCY_FAIL")) {
        g_low_latency = false;
        LOG("[audio] normal output (low latency failed at the last starts)");
    }
    std::lock_guard<std::mutex> lk(g_stream_mutex);
    open_stream();
}

void push(const int16_t* stereo, int frames) {
    if (g_dump) {
        fwrite(stereo, 4, frames, g_dump);
        g_dump_frames += frames;
        if (g_dump_frames % kRate < (uint32_t)frames) write_wav_header();  // keep the file valid about once a second
    }
    if (!g_active) return;
    uint32_t w = g_write.load(std::memory_order_relaxed), r = g_read.load(std::memory_order_acquire);
    if (w - r + frames > kCapacity) {  // device stalled: drop rather than overwrite
        g_dropped += frames;
        return;
    }
    const bool muted = g_muted.load(std::memory_order_relaxed);
    for (int i = 0; i < frames; i++) {
        uint32_t idx = (w + i) & (kCapacity - 1);
        g_ring[idx * 2] = muted ? 0 : stereo[i * 2];
        g_ring[idx * 2 + 1] = muted ? 0 : stereo[i * 2 + 1];
    }
    g_write.store(w + frames, std::memory_order_release);
}

// without a device the AX thread paces itself as if the queue sat at its target
int buffered_frames() {
    if (!g_active) return kTarget;
    return (int)(g_write.load(std::memory_order_acquire) - g_read.load(std::memory_order_acquire));
}

int target_frames() { return kTarget; }

void flush() { g_flush = true; }

void set_muted(bool muted) { g_muted = muted; }

void stats(uint64_t& underrun, uint64_t& dropped) {
    underrun = g_underrun;
    dropped = g_dropped;
}

void set_paused(bool paused) {
    std::lock_guard<std::mutex> lk(g_stream_mutex);
    g_paused = paused;
    if (!g_stream) {  // lost, or not there yet: once more
        if (!paused && g_started && !getenv("WWHD_NO_AUDIO")) retry_normal();
        return;
    }
    if (paused) {
        AAudioStream_requestPause(g_stream);
        g_active = false;
        g_read.store(g_write.load());  // drop what was queued; it would play late on resume
    } else {
        g_read.store(g_write.load());
        AAudioStream_requestStart(g_stream);
        g_active = true;
    }
}

}  // namespace audio
