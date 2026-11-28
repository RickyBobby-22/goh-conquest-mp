#pragma once

namespace goh::overlay {

// Toggle hotkey for the panel (polled with GetAsyncKeyState, so it works with raw input).
inline constexpr int kToggleKey = 0x2D;  // VK_INSERT

// Hooks IDXGISwapChain::Present/ResizeBuffers. Call from a worker thread, not DllMain.
bool Install();

// Called from DllMain on process exit. Does no hook/D3D work (other threads are already gone).
void OnProcessExit();

}  // namespace goh::overlay
