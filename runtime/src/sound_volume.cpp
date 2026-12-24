// Music and sound effects volume (Game > Music volume / Sound effects volume, issue #81).
//
// HD mixes nearly all of its sound itself in JAudio (JASVirtualDSP); AX gets one mixed signal, so the two are
// told apart inside JAudio. Every JAudio sequence has volume lines (SeqParameter +0x110, MoveParaSet[20] of 16
// bytes: +0 target, +4 current, +8 step, +0xC frames left) that JAInter::SequenceMgr's update multiplies into
// the sequence's root volume (checkPlayingSeqUpdateMultiplication 028094AC, from 02809C28). The game uses lines
// 0..11 (main/sub BGM volume, distance, demo, direct, fade-out, SE ducking, pause...); the loop runs over
// PlayTrackMax + 12 of them, so line 12 is ours: the music gain on the music sequences, the effects gain on the
// one sequence that holds every sound effect (JAInter::SeMgr::seHandle: the effects are its tracks).
// Set like JAISound::setSeqInterVolume (0280B2AC) with no fade, right after the game's audio step
// (hook_020315CC), on the game's thread, and only when the value differs.
// A sound the HD build plays through its own player (JAISound +0x40) is left alone: setSeqInterVolume hands those
// its value without the line (AX voices: ax.cpp scales those by kind instead, ax_voice_gain).
// Voices and Ambience volume (from upstream ade441bb3, #1102): every effect is a track of that one sequence, so its
// line carries the loudest of the three volumes, and each effect its own share of it (never above 1): its category's
// volume is scaled while the game works out the effect's (sendSeAllParameter 02806824). The kind comes from the
// effect's name in the game's sound table: JA_SE_CV_* and JA_SE_LK_V_* voices; JA_SE_ATM_*, SEA_*, SEASHORE_*, MAGMA_*
// ambience; the rest effects. With the three volumes alike nothing changes here. A sound already playing once keeps
// its share; held and looping ones follow.
// debug: WWHD_SND_VOLUME_TRACE=1 logs each effect's kind once, and each sequence the first time it is seen (slot, sound id, own player).
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "guest_addr.h"
#include "release.h"
#include "runtime.h"

namespace sound_volume {
namespace {
std::atomic<int> g_music{100}, g_effects{100}, g_voices{100}, g_ambience{100};  // percent

const release::Data kSeHandle{0x104B5018};       // JAInter::SeMgr::seHandle (JAISound*)
const release::Data kSeqTrackInfo{0x104B5094};   // JAInter::SequenceMgr::seqTrackInfo (SeqUpdateData[], 0x50 each)
const release::Data kPlayTrackMax{0x101F9BE0};   // JAIGlobalParameter's sequence slot count (getter 0280470C)
constexpr uint32_t kSlotSize = 0x50, kSlotSequence = 0x48;
constexpr uint32_t kSoundId = 0x08, kSoundSeqParam = 0x38, kSoundOwnPlayer = 0x40;
constexpr uint32_t kParamVolumes = 0x110, kParamUpdateData = 0x135C, kUpdateFlags = 0x08, kUpdateVolume = 0x40000;
constexpr uint32_t kLine = 12, kLines = 20;

bool guest(uint32_t p) { return p >= 0x10000000 && p < 0x50000000 && !(p & 3); }

void trace_once(uint32_t sound, int slot, bool own) {
    static const bool on = getenv("WWHD_SND_VOLUME_TRACE") != nullptr;
    if (!on) return;
    static uint32_t seen[64];
    static int n = 0;
    for (int i = 0; i < n; i++)
        if (seen[i] == sound) return;
    if (n < 64) seen[n++] = sound;
    LOG("[snd-volume] slot %d sound %08X id %08X%s", slot, sound, ld32(sound + kSoundId), own ? " (own player: left alone)" : "");
}

void set_line(uint32_t sound, float v, int slot) {
    if (!guest(sound) || (ld32(sound + kSoundId) & 0xC0000000u) != 0x80000000u) return;  // sequences only
    const bool own = ld32(sound + kSoundOwnPlayer) != 0;
    trace_once(sound, slot, own);
    if (own) return;
    const uint32_t param = ld32(sound + kSoundSeqParam);
    if (!guest(param)) return;
    const uint32_t line = param + kParamVolumes + 0x10 * kLine;
    if ((float)ldf32(line + 4) == v && (float)ldf32(line) == v && ld32(line + 0xC) == 0) return;
    stf32(line, v);
    stf32(line + 4, v);
    stf32(line + 8, 0.0);
    st32(line + 0xC, 0);
    const uint32_t upd = ld32(param + kParamUpdateData);
    if (guest(upd)) st32(upd + kUpdateFlags, ld32(upd + kUpdateFlags) | kUpdateVolume);
}
}  // namespace

void set_music(int percent) { g_music = percent; }
void set_effects(int percent) { g_effects = percent; }
void set_voices(int percent) { g_voices = percent; }
void set_ambience(int percent) { g_ambience = percent; }
float music_gain() { return g_music.load(std::memory_order_relaxed) / 100.0f; }
float effects_gain() { return g_effects.load(std::memory_order_relaxed) / 100.0f; }

float loudest_effects_gain() {
    return std::max({g_effects.load(std::memory_order_relaxed), g_voices.load(std::memory_order_relaxed),
                     g_ambience.load(std::memory_order_relaxed)}) / 100.0f;
}

namespace {
enum Kind : uint8_t { kUnknown, kEffect, kVoice, kAmbience };
uint8_t g_kind[0x10000];  // by effect id, game thread only
bool starts(const char* s, const char* prefix) { return !strncmp(s, prefix, strlen(prefix)); }

Kind effect_kind(Cpu* c, uint32_t id) {
    if (id > 0xFFFF) return kEffect;
    if (g_kind[id]) return Kind(g_kind[id]);
    const Kind unnamed = (id >> 12) == 4 ? kVoice : kEffect;  // (category 4: the voices)
    const uint32_t archive = guest_call(c, GC(0x0202C54C));   // hdBridgeArchive
    if (!archive) return unnamed;                             // (the sound table isn't loaded yet)
    char name[48] = {};
    if (const uint32_t text = guest_call(c, GC(0x0202B87C), {archive, id}))  // hdBridgeLookupName
        for (size_t i = 0; i + 1 < sizeof name && (name[i] = (char)ld8(text + (uint32_t)i)); i++) {}
    Kind k = kEffect;
    if (!name[0]) k = unnamed;
    else if (starts(name, "JA_SE_CV_") || starts(name, "JA_SE_LK_V_")) k = kVoice;
    else if (starts(name, "JA_SE_ATM_") || starts(name, "JA_SE_SEA_") || starts(name, "JA_SE_SEASHORE_") || starts(name, "JA_SE_MAGMA_"))
        k = kAmbience;
    g_kind[id] = k;
    static const bool trace = getenv("WWHD_SND_VOLUME_TRACE") != nullptr;
    if (trace) LOG("[snd-volume] effect %04X %s: %s", id, name[0] ? name : "(no name)", k == kVoice ? "voice" : k == kAmbience ? "ambience" : "effect");
    return k;
}
}  // namespace

// this effect's share of the effect sequence's volume (0..1)
float effect_share(Cpu* c, uint32_t sound) {
    const int e = g_effects.load(std::memory_order_relaxed), v = g_voices.load(std::memory_order_relaxed),
              a = g_ambience.load(std::memory_order_relaxed), top = std::max({e, v, a});
    if ((e == v && e == a) || top <= 0) return 1.0f;
    if (ld32(sound + kSoundOwnPlayer)) return 1.0f;  // (the HD player's: ax.cpp)
    const Kind k = effect_kind(c, ld32(sound + kSoundId));
    return (float)(k == kVoice ? v : k == kAmbience ? a : e) / (float)top;
}

// after the game's audio step (game thread)
void apply() {
    const uint32_t count = ld32(kPlayTrackMax);
    if (count == 0 || count + 12 > kLines) return;  // not the layout read above: leave it
    const uint32_t info = ld32(kSeqTrackInfo), se = ld32(kSeHandle);
    const float music = music_gain(), effects = loudest_effects_gain();
    if (guest(info))
        for (uint32_t i = 0; i < count && i < 16; i++) {
            const uint32_t s = ld32(info + kSlotSize * i + kSlotSequence);
            if (s) set_line(s, s == se ? effects : music, (int)i);
        }
    if (se) set_line(se, effects, -1);
}
}  // namespace sound_volume

// sendSeAllParameter(JAISound*): an effect's volume, pan, pitch, ... sent to its track
extern "C" void f_02806824_orig(Cpu* c);
extern "C" void hook_02806824(Cpu* c) {
    constexpr int kCategories = 8;
    const uint32_t sound = c->r[3], lr = c->lr;
    const float share = sound_volume::effect_share(c, sound);
    c->r[3] = sound, c->lr = lr;
    const uint32_t table = share == 1.0f ? 0 : ld32(GD(0x104B501C));  // be<f32>* seCategoryVolume, by id >> 12
    if (!table) return f_02806824_orig(c);
    uint32_t saved[kCategories];
    for (int i = 0; i < kCategories; i++) {
        saved[i] = ld32(table + 4 * i);
        st32(table + 4 * i, f32_as_u32(u32_as_f32(saved[i]) * share));
    }
    f_02806824_orig(c);
    for (int i = 0; i < kCategories; i++) st32(table + 4 * i, saved[i]);
}
