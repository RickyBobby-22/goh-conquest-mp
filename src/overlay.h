#pragma once

namespace goh::overlay {

// Toggle hotkey for the panel (polled with GetAsyncKeyState, so it works with raw input).
inline constexpr int kToggleKey = 0x2D;  // VK_INSERT

// Hooks IDXGISwapChain::Present/ResizeBuffers. Call from a worker thread, not DllMain.
bool Install();

// Called from DllMain on process exit. Does no hook/D3D work (other threads are already gone).
void OnProcessExit();

}  // namespace goh::overlay

namespace goh::overlay {

// Other players' cursors (presence), drawn on top of the game even when the panel is hidden.
// x/y are fractions of the game window; rgb is 0xRRGGBB.
struct RemoteCursor {
  float x = 0, y = 0;
  unsigned rgb = 0xffffff;
  char name[32] = {};
};
void SetRemoteCursors(const RemoteCursor* list, int count);  // any thread; count 0 clears

// This game's cursor as a fraction of the game window (render thread keeps it current).
// Returns false when the cursor is outside the window or the game isn't focused.
bool LocalCursor(float& x, float& y);

}  // namespace goh::overlay

namespace goh::overlay {

// Dev aid: saves the next presented frame (the game's back buffer, before our overlay draws) as a
// 32-bit BMP at `path`. Any thread; the render thread writes it on its next Present.
void RequestShot(const char* path);

}  // namespace goh::overlay
