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
// debug: WWHD_SND_VOLUME_TRACE=1 logs each sequence the first time it is seen (slot, sound id, own player).
#include <atomic>
#include <cstdlib>

#include "release.h"
#include "runtime.h"

namespace sound_volume {
namespace {
std::atomic<int> g_music{100}, g_effects{100};  // percent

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
float music_gain() { return g_music.load(std::memory_order_relaxed) / 100.0f; }
float effects_gain() { return g_effects.load(std::memory_order_relaxed) / 100.0f; }

// after the game's audio step (game thread)
void apply() {
    const uint32_t count = ld32(kPlayTrackMax);
    if (count == 0 || count + 12 > kLines) return;  // not the layout read above: leave it
    const uint32_t info = ld32(kSeqTrackInfo), se = ld32(kSeHandle);
    const float music = music_gain(), effects = effects_gain();
    if (guest(info))
        for (uint32_t i = 0; i < count && i < 16; i++) {
            const uint32_t s = ld32(info + kSlotSize * i + kSlotSequence);
            if (s) set_line(s, s == se ? effects : music, (int)i);
        }
    if (se) set_line(se, effects, -1);
}
}  // namespace sound_volume
