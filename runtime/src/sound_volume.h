// Music and sound effects volume (sound_volume.cpp)
#pragma once

namespace sound_volume {
void set_music(int percent);
void set_effects(int percent);
float music_gain();
float effects_gain();
void apply();  // after the game's audio step, on the game's thread
}  // namespace sound_volume
