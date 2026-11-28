#pragma once
// Game integration (stage 4 probe): resolves engine functions/objects by signature + RTTI, tracks
// the conquest prep page and battle state, and reads the campaign model. Read-only for now.
// See docs/RE_NOTES.md for every address, offset and signature used here.

namespace goh::game {

// Resolves everything and installs the (observe-only) hooks. MinHook must already be initialised.
// Returns false if a required piece is missing; the overlay then keeps running without game data.
bool Install();

// Per-frame poll from the render thread (= the game's main/UI thread): logs battle start/end etc.
void Tick();

// Draws the "Game state" section of the overlay panel.
void DrawProbePanel();

}  // namespace goh::game
