// D3D11 overlay: hooks IDXGISwapChain::Present and ResizeBuffers (MinHook) and draws Dear ImGui.
//
// Threading: the game reads input with raw input + GetMessageW, and its window thread may differ
// from its render thread. So:
//  - the subclassed WndProc (window thread) never touches ImGui. It queues the messages ImGui needs
//    and decides whether to swallow input based on atomics published by the render thread;
//  - the render thread drains the queue, polls mouse buttons/hotkey with GetAsyncKeyState
//    (works even if the game registered raw input with RIDEV_NOLEGACY), and draws.
#include "overlay.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include "game/game.h"
#include "log.h"
#include "version_guard.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace goh::overlay {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;

// --- state shared between threads ---
std::mutex g_renderMutex;  // guards all ImGui/D3D objects below
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_failed{false};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_wantMouse{false};
std::atomic<bool> g_wantKeyboard{false};
std::atomic<DWORD> g_renderThread{0};
DWORD g_windowThread = 0;
HWND g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;  // never cleared: other subclassers may chain through us forever
bool g_unicodeWindow = true;

struct QueuedMsg { UINT msg; WPARAM w; LPARAM l; };
std::mutex g_queueMutex;
std::vector<QueuedMsg> g_queue;

// Input diagnostics (window thread writes, render thread reads).
struct Counters {
  std::atomic<unsigned> rawMouse{0}, rawKeyboard{0}, mouseMove{0}, mouseButton{0}, mouseWheel{0},
      keyDown{0}, charMsg{0}, swallowed{0};
} g_counters;

// --- render-thread-only state (under g_renderMutex) ---
bool g_imguiReady = false;
IDXGISwapChain* g_swapChain = nullptr;  // identity only, not ref-counted
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
bool g_toggleWasDown = false;
ULONGLONG g_toastUntil = 0;

std::mutex g_cursorMx;
std::vector<RemoteCursor> g_cursors;
std::atomic<float> g_localX{-1.f}, g_localY{-1.f};
std::atomic<bool> g_localInside{false};
unsigned long long g_frames = 0;
bool g_drawImGuiCursor = false;
bool g_showDemo = false;
char g_textTest[128] = "";
UINT g_bbWidth = 0, g_bbHeight = 0;
DXGI_FORMAT g_bbFormat = DXGI_FORMAT_UNKNOWN;
BOOL g_windowed = TRUE;
DXGI_SWAP_EFFECT g_swapEffect = DXGI_SWAP_EFFECT_DISCARD;

template <class T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------------------------------------
// Window procedure (window thread)
// ---------------------------------------------------------------------------------------------

bool IsForwardedToImGui(UINT m) {
  switch (m) {
    // Mouse buttons and position are polled on the render thread instead.
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR:
    case WM_SETFOCUS: case WM_KILLFOCUS:
      return true;
  }
  return false;
}

// Returns true if this input message should not reach the game.
// Only "down" events are swallowed, so a button/key held before the cursor reached the panel
// still gets its "up" and nothing sticks in the game.
bool ShouldSwallow(UINT m, WPARAM w, LPARAM l) {
  const bool visible = g_visible.load() && !g_shutdown.load() && !g_failed.load();
  const bool wantMouse = visible && g_wantMouse.load();
  const bool wantKeyboard = visible && g_wantKeyboard.load();
  switch (m) {
    case WM_KEYDOWN: case WM_KEYUP:
      if (w == static_cast<WPARAM>(kToggleKey)) return true;  // our hotkey never reaches the game
      return m == WM_KEYDOWN && wantKeyboard;
    case WM_SYSKEYDOWN:
      return wantKeyboard && w != VK_F4;  // keep Alt+F4 working
    case WM_CHAR: case WM_SYSCHAR:
      return wantKeyboard;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
      return wantMouse;
    case WM_INPUT: {
      RAWINPUT ri;
      UINT size = sizeof(ri);
      if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) ==
          static_cast<UINT>(-1)) {
        return false;  // HID or too big: not ours to judge
      }
      if (ri.header.dwType == RIM_TYPEMOUSE) {
        g_counters.rawMouse++;
        constexpr USHORT kDownOrWheel = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN |
                                        RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_BUTTON_4_DOWN |
                                        RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL;
        return wantMouse && (ri.data.mouse.usButtonFlags & kDownOrWheel);
      }
      if (ri.header.dwType == RIM_TYPEKEYBOARD) {
        g_counters.rawKeyboard++;
        if (ri.data.keyboard.VKey == kToggleKey) return true;
        return wantKeyboard && !(ri.data.keyboard.Flags & RI_KEY_BREAK);
      }
      return false;
    }
  }
  return false;
}

void CountMessage(UINT m) {
  switch (m) {
    case WM_MOUSEMOVE: g_counters.mouseMove++; break;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: g_counters.mouseButton++; break;
    case WM_MOUSEWHEEL: g_counters.mouseWheel++; break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: g_counters.keyDown++; break;
    case WM_CHAR: g_counters.charMsg++; break;
  }
}

LRESULT CallOrig(HWND h, UINT m, WPARAM w, LPARAM l) {
  return g_unicodeWindow ? CallWindowProcW(g_origWndProc, h, m, w, l) : CallWindowProcA(g_origWndProc, h, m, w, l);
}

void Shutdown(const char* reason);

LRESULT CALLBACK HkWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (g_shutdown.load()) return CallOrig(h, m, w, l);

  if (m == WM_DESTROY && h == g_hwnd) {
    Shutdown("game window destroyed");
    return CallOrig(h, m, w, l);
  }

  CountMessage(m);
  if (g_visible.load() && IsForwardedToImGui(m)) {
    std::lock_guard lock(g_queueMutex);
    if (g_queue.size() < 1024) g_queue.push_back({m, w, l});
  }
  if (ShouldSwallow(m, w, l)) {
    g_counters.swallowed++;
    // WM_INPUT must still reach DefWindowProc so the system frees the raw input data.
    if (m == WM_INPUT) return g_unicodeWindow ? DefWindowProcW(h, m, w, l) : DefWindowProcA(h, m, w, l);
    return 0;
  }
  return CallOrig(h, m, w, l);
}

// ---------------------------------------------------------------------------------------------
// Rendering (render thread, under g_renderMutex)
// ---------------------------------------------------------------------------------------------

const char* SwapEffectName(DXGI_SWAP_EFFECT e) {
  switch (e) {
    case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
  }
  return "?";
}

void ReadSwapChainDesc(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (SUCCEEDED(sc->GetDesc(&d))) {
    g_bbWidth = d.BufferDesc.Width;
    g_bbHeight = d.BufferDesc.Height;
    g_bbFormat = d.BufferDesc.Format;
    g_windowed = d.Windowed;
    g_swapEffect = d.SwapEffect;
  }
}

bool CreateRenderTarget() {
  ID3D11Texture2D* back = nullptr;
  if (FAILED(g_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return false;
  HRESULT hr = g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
  back->Release();
  if (FAILED(hr)) {
    log::Writef("CreateRenderTargetView failed 0x%08X (format %d)", static_cast<unsigned>(hr), g_bbFormat);
    return false;
  }
  return true;
}

bool AttachDevice(IDXGISwapChain* sc) {
  if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) {
    log::Write("swap chain has no ID3D11Device; overlay disabled");
    return false;
  }
  g_device->GetImmediateContext(&g_context);
  g_swapChain = sc;
  ReadSwapChainDesc(sc);
  log::Writef("attached to swap chain %p: %ux%u format %d, %s, %s, feature level 0x%X", static_cast<void*>(sc),
              g_bbWidth, g_bbHeight, g_bbFormat, g_windowed ? "windowed" : "fullscreen", SwapEffectName(g_swapEffect),
              g_device->GetFeatureLevel());
  return ImGui_ImplDX11_Init(g_device, g_context);
}

void DetachDevice() {
  ImGui_ImplDX11_Shutdown();
  SafeRelease(g_rtv);
  SafeRelease(g_context);
  SafeRelease(g_device);
  g_swapChain = nullptr;
}

bool InitImGui(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d)) || !d.OutputWindow) return false;
  DWORD pid = 0;
  g_windowThread = GetWindowThreadProcessId(d.OutputWindow, &pid);
  if (pid != GetCurrentProcessId()) return false;
  g_hwnd = d.OutputWindow;
  g_unicodeWindow = IsWindowUnicode(g_hwnd) != FALSE;

  wchar_t cls[128] = {}, title[256] = {};
  GetClassNameW(g_hwnd, cls, 128);
  GetWindowTextW(g_hwnd, title, 256);
  char clsA[128], titleA[256];
  WideCharToMultiByte(CP_UTF8, 0, cls, -1, clsA, sizeof(clsA), nullptr, nullptr);
  WideCharToMultiByte(CP_UTF8, 0, title, -1, titleA, sizeof(titleA), nullptr, nullptr);
  log::Writef("game window %p class '%s' title '%s' unicode=%d top-level=%d; window thread %lu, render thread %lu",
              static_cast<void*>(g_hwnd), clsA, titleA, g_unicodeWindow, GetAncestor(g_hwnd, GA_ROOT) == g_hwnd,
              g_windowThread, GetCurrentThreadId());

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;  // no imgui.ini next to the game exe
  io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;  // don't fight the game's cursor
  ImGui::StyleColorsDark();
  ImGui_ImplWin32_Init(g_hwnd);
  if (!AttachDevice(sc)) {
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    return false;
  }
  ReadSwapChainDesc(sc);
  const float scale = g_bbHeight > 1080 ? static_cast<float>(g_bbHeight) / 1080.0f : 1.0f;
  ImGui::GetStyle().ScaleAllSizes(scale);
  io.FontGlobalScale = scale;

  g_origWndProc = reinterpret_cast<WNDPROC>(
      g_unicodeWindow ? SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HkWndProc))
                      : SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HkWndProc)));
  if (!g_origWndProc) {
    log::Writef("SetWindowLongPtr failed (%lu); overlay disabled", GetLastError());
    DetachDevice();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    return false;
  }

  g_imguiReady = true;
  g_toastUntil = GetTickCount64() + 15000;
  log::Write("overlay ready; press Insert to toggle the panel");
  return true;
}

void DrainQueue(bool forward) {
  std::vector<QueuedMsg> msgs;
  {
    std::lock_guard lock(g_queueMutex);
    msgs.swap(g_queue);
  }
  if (!forward) return;
  for (const auto& q : msgs) ImGui_ImplWin32_WndProcHandler(g_hwnd, q.msg, q.w, q.l);
}

void PollMouseButtons(bool focused) {
  ImGuiIO& io = ImGui::GetIO();
  const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;  // GetAsyncKeyState reports physical buttons
  const int vk[3] = {swapped ? VK_RBUTTON : VK_LBUTTON, swapped ? VK_LBUTTON : VK_RBUTTON, VK_MBUTTON};
  for (int i = 0; i < 3; ++i) io.AddMouseButtonEvent(i, focused && (GetAsyncKeyState(vk[i]) & 0x8000) != 0);
}

void DrawRemoteCursors(const std::vector<RemoteCursor>& list) {
  if (list.empty()) return;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  for (const RemoteCursor& c : list) {
    const ImVec2 p(c.x * ds.x, c.y * ds.y);
    const ImU32 col = IM_COL32((c.rgb >> 16) & 0xff, (c.rgb >> 8) & 0xff, c.rgb & 0xff, 255);
    const ImU32 dark = IM_COL32(0, 0, 0, 200);
    const float k = ds.y > 0 ? std::max(1.0f, ds.y / 1080.0f) * 1.3f : 1.3f;  // readable at 1440p+
    const ImVec2 a = p, b(p.x, p.y + 20 * k), t(p.x + 14 * k, p.y + 15 * k);
    dl->AddTriangleFilled(a, b, t, col);
    dl->AddTriangle(a, b, t, dark, 1.5f * k);
    const float fs = 15.0f * k;
    const ImVec2 lp(p.x + 14 * k, p.y + 16 * k);
    const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0.0f, c.name);
    dl->AddRectFilled(ImVec2(lp.x - 3, lp.y - 1), ImVec2(lp.x + sz.x + 3, lp.y + sz.y + 1), IM_COL32(0, 0, 0, 150), 3.0f);
    dl->AddText(ImGui::GetFont(), fs, lp, col, c.name);
  }
}

struct LivePing {
  Ping p;
  unsigned long long start = 0;
};
std::mutex g_pingMx;
std::vector<LivePing> g_pingList;
std::atomic<bool> g_localPing{false};
std::atomic<float> g_localPingX{0}, g_localPingY{0};
bool g_midWasDown = false;
constexpr unsigned long long kPingMs = 2600;

void DrawPings(std::vector<LivePing>& list) {
  if (list.empty()) return;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  const float k = ds.y > 0 ? std::max(1.0f, ds.y / 1080.0f) * 1.3f : 1.3f;
  const unsigned long long now = GetTickCount64();
  for (const LivePing& lp : list) {
    const float t = static_cast<float>(now - lp.start) / kPingMs;  // 0..1
    if (t < 0 || t > 1) continue;
    const ImVec2 c(lp.p.x * ds.x, lp.p.y * ds.y);
    const int r = (lp.p.rgb >> 16) & 0xff, g = (lp.p.rgb >> 8) & 0xff, b = lp.p.rgb & 0xff;
    const int a = static_cast<int>(255 * (t < 0.75f ? 1.0f : (1.0f - t) / 0.25f));
    const ImU32 col = IM_COL32(r, g, b, a), dark = IM_COL32(0, 0, 0, a * 3 / 4);
    if (lp.p.hasRect) {  // outline the pinged card: snaps in from a wider frame, then pulses
      const ImVec2 p0(lp.p.rx * ds.x, lp.p.ry * ds.y), p1((lp.p.rx + lp.p.rw) * ds.x, (lp.p.ry + lp.p.rh) * ds.y);
      const float in = t < 0.15f ? (1.0f - t / 0.15f) * 14.0f * k : 0.0f;
      const float pulse = 0.5f + 0.5f * std::cos(t * 6.2832f * 3.0f);
      dl->AddRect(ImVec2(p0.x - in - 2, p0.y - in - 2), ImVec2(p1.x + in + 2, p1.y + in + 2), dark, 4.0f, 0, 5.0f * k);
      dl->AddRect(ImVec2(p0.x - in, p0.y - in), ImVec2(p1.x + in, p1.y + in), col, 4.0f, 0, (2.0f + 1.5f * pulse) * k);
      dl->AddRectFilled(p0, p1, IM_COL32(r, g, b, static_cast<int>(a * 0.12f * pulse)), 4.0f);
      std::string text = lp.p.name;
      if (lp.p.label[0]) text += std::string("  ") + lp.p.label;
      const float fs = 15.0f * k;
      const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0.0f, text.c_str());
      const ImVec2 tp((p0.x + p1.x) / 2 - sz.x / 2, p0.y - 8.0f * k - sz.y);
      dl->AddRectFilled(ImVec2(tp.x - 4, tp.y - 2), ImVec2(tp.x + sz.x + 4, tp.y + sz.y + 2), IM_COL32(0, 0, 0, a * 2 / 3), 3.0f);
      dl->AddText(ImGui::GetFont(), fs, tp, col, text.c_str());
      continue;
    }
    for (int ring = 0; ring < 2; ++ring) {  // two expanding rings, the second one trailing
      const float rt = std::fmod(t * 2.0f + ring * 0.5f, 1.0f);
      const float rad = (8.0f + 34.0f * rt) * k;
      const int ra = static_cast<int>(a * (1.0f - rt));
      dl->AddCircle(c, rad, IM_COL32(r, g, b, ra), 40, 3.0f * k);
    }
    dl->AddCircleFilled(c, 5.0f * k, col, 20);
    dl->AddCircle(c, 5.0f * k, dark, 20, 1.5f * k);
    std::string text = lp.p.name;
    if (lp.p.label[0]) text += std::string("  ") + lp.p.label;
    const float fs = 15.0f * k;
    const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0.0f, text.c_str());
    const ImVec2 tp(c.x - sz.x / 2, c.y - 46.0f * k - sz.y);
    dl->AddRectFilled(ImVec2(tp.x - 4, tp.y - 2), ImVec2(tp.x + sz.x + 4, tp.y + sz.y + 2), IM_COL32(0, 0, 0, a * 2 / 3), 3.0f);
    dl->AddText(ImGui::GetFont(), fs, tp, col, text.c_str());
  }
}

std::mutex g_outlineMx;
std::vector<Outline> g_outlines;

void DrawOutlines(const std::vector<Outline>& list) {
  if (list.empty()) return;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  const float k = ds.y > 0 ? std::max(1.0f, ds.y / 1080.0f) * 1.3f : 1.3f;
  const float pulse = 0.5f + 0.5f * std::cos(static_cast<float>(GetTickCount64() % 1600) / 1600.0f * 6.2832f);
  int stack = 0;  // several players on the same element: nested frames
  for (size_t i = 0; i < list.size(); ++i) {
    const Outline& o = list[i];
    stack = (i > 0 && list[i - 1].x == o.x && list[i - 1].y == o.y) ? stack + 1 : 0;
    const float g = (2.0f + 4.0f * stack) * k;
    const ImVec2 p0(o.x * ds.x - g, o.y * ds.y - g), p1((o.x + o.w) * ds.x + g, (o.y + o.h) * ds.y + g);
    const ImU32 col = IM_COL32((o.rgb >> 16) & 0xff, (o.rgb >> 8) & 0xff, o.rgb & 0xff, static_cast<int>(150 + 105 * pulse));
    dl->AddRect(p0, p1, col, 3.0f, 0, 2.5f * k);
  }
}

void DrawToast() {
  ImGui::SetNextWindowPos(ImVec2(12, 12));
  ImGui::SetNextWindowBgAlpha(0.6f);
  ImGui::Begin("##goh_coop_toast", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  ImGui::TextUnformatted("goh_coop overlay loaded - press Insert");
  ImGui::End();
}

void DrawPanel() {
  ImGui::SetNextWindowPos(ImVec2(40, 40), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_FirstUseEver);
  if (ImGui::Begin("goh_coop - stage 4 probe")) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::Text("Game build %s verified", version::kTargetBuild);
    ImGui::Text("%.1f fps, frame %llu", io.Framerate, g_frames);
    ImGui::Text("Back buffer %ux%u, format %d, %s, %s", g_bbWidth, g_bbHeight, g_bbFormat,
                g_windowed ? "windowed" : "fullscreen", SwapEffectName(g_swapEffect));
    ImGui::Text("Threads: window %lu, render %lu (%s)", g_windowThread, g_renderThread.load(),
                g_windowThread == g_renderThread.load() ? "same" : "different");

    game::DrawProbePanel();

    ImGui::SeparatorText("Input diagnostics (messages seen by the game window)");
    ImGui::Text("WM_INPUT mouse %u, keyboard %u", g_counters.rawMouse.load(), g_counters.rawKeyboard.load());
    ImGui::Text("WM_MOUSEMOVE %u, button-down %u, wheel %u", g_counters.mouseMove.load(),
                g_counters.mouseButton.load(), g_counters.mouseWheel.load());
    ImGui::Text("WM_KEYDOWN %u, WM_CHAR %u", g_counters.keyDown.load(), g_counters.charMsg.load());
    ImGui::Text("Swallowed (kept from the game): %u", g_counters.swallowed.load());
    ImGui::Text("ImGui wants mouse: %s, keyboard: %s", io.WantCaptureMouse ? "yes" : "no",
                io.WantCaptureKeyboard ? "yes" : "no");

    ImGui::SeparatorText("Tests");
    ImGui::InputText("Type here", g_textTest, sizeof(g_textTest));
    ImGui::Checkbox("Draw ImGui mouse cursor", &g_drawImGuiCursor);
    ImGui::Checkbox("Show ImGui demo window", &g_showDemo);
    if (ImGui::Button("Write marker to log")) log::Writef("MARKER from panel (frame %llu)", g_frames);
    ImGui::SameLine();
    if (ImGui::Button("Write diagnostics to log")) {
      log::Writef("diag: %ux%u fmt %d %s %s; threads win %lu render %lu; WM_INPUT m%u k%u; MOVE %u BTN %u WHEEL %u "
                  "KEY %u CHAR %u; swallowed %u",
                  g_bbWidth, g_bbHeight, g_bbFormat, g_windowed ? "windowed" : "fullscreen",
                  SwapEffectName(g_swapEffect), g_windowThread, g_renderThread.load(), g_counters.rawMouse.load(),
                  g_counters.rawKeyboard.load(), g_counters.mouseMove.load(), g_counters.mouseButton.load(),
                  g_counters.mouseWheel.load(), g_counters.keyDown.load(), g_counters.charMsg.load(),
                  g_counters.swallowed.load());
    }
  }
  ImGui::End();
  if (g_showDemo) ImGui::ShowDemoWindow(&g_showDemo);
}

std::mutex g_shotMx;
std::string g_shotPath;  // non-empty = capture the next frame

// Copies back buffer 0 to a staging texture and writes it as a top-down BMP. Render thread only.
void CaptureShot(IDXGISwapChain* sc) {
  std::string path;
  {
    std::lock_guard<std::mutex> lk(g_shotMx);
    if (g_shotPath.empty()) return;
    path.swap(g_shotPath);
  }
  ID3D11Texture2D* back = nullptr;
  if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) {
    log::Write("shot: GetBuffer failed");
    return;
  }
  D3D11_TEXTURE2D_DESC d{};
  back->GetDesc(&d);
  ID3D11Texture2D* src = back;
  ID3D11Texture2D* resolved = nullptr;
  if (d.SampleDesc.Count > 1) {
    D3D11_TEXTURE2D_DESC r = d;
    r.SampleDesc = {1, 0};
    r.BindFlags = 0;
    r.MiscFlags = 0;
    if (SUCCEEDED(g_device->CreateTexture2D(&r, nullptr, &resolved))) {
      g_context->ResolveSubresource(resolved, 0, back, 0, d.Format);
      src = resolved;
    }
  }
  D3D11_TEXTURE2D_DESC s = d;
  s.SampleDesc = {1, 0};
  s.Usage = D3D11_USAGE_STAGING;
  s.BindFlags = 0;
  s.MiscFlags = 0;
  s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  s.MipLevels = 1;
  s.ArraySize = 1;
  ID3D11Texture2D* staging = nullptr;
  bool ok = false;
  if (SUCCEEDED(g_device->CreateTexture2D(&s, nullptr, &staging))) {
    g_context->CopyResource(staging, src);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
      const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      FILE* f = nullptr;
      if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
        const DWORD rowBytes = d.Width * 4, img = rowBytes * d.Height;
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER ih{};
        fh.bfType = 0x4d42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + img;
        ih.biSize = sizeof(ih);
        ih.biWidth = static_cast<LONG>(d.Width);
        ih.biHeight = -static_cast<LONG>(d.Height);  // top-down
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        ih.biSizeImage = img;
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        std::vector<unsigned char> row(rowBytes);
        for (UINT y = 0; y < d.Height; ++y) {
          const unsigned char* p = static_cast<const unsigned char*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
          for (UINT x = 0; x < d.Width; ++x) {
            const unsigned char* px = p + x * 4;
            unsigned char* o = &row[x * 4];
            o[0] = rgba ? px[2] : px[0];
            o[1] = px[1];
            o[2] = rgba ? px[0] : px[2];
            o[3] = 255;
          }
          fwrite(row.data(), 1, rowBytes, f);
        }
        fclose(f);
        ok = true;
      }
      g_context->Unmap(staging, 0);
    }
    staging->Release();
  }
  SafeRelease(resolved);
  back->Release();
  log::Writef("shot: %ux%u format %d -> %s (%s)", d.Width, d.Height, static_cast<int>(d.Format), path.c_str(), ok ? "ok" : "FAILED");
}

void RenderFrame(IDXGISwapChain* sc) {
  if (!g_imguiReady) {
    if (!InitImGui(sc)) return;
  } else if (sc != g_swapChain) {
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d)) || d.OutputWindow != g_hwnd) return;  // some other swap chain: ignore
    log::Write("game replaced its swap chain; re-attaching");
    DetachDevice();
    if (!AttachDevice(sc)) { g_failed = true; return; }
  }
  g_renderThread = GetCurrentThreadId();
  ++g_frames;
  game::Tick();

  const bool focused = GetForegroundWindow() == GetAncestor(g_hwnd, GA_ROOT);
  {
    POINT pt{};
    RECT rc{};
    bool inside = false;
    if (focused && GetCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
      const float fx = static_cast<float>(pt.x) / rc.right, fy = static_cast<float>(pt.y) / rc.bottom;
      inside = fx >= 0 && fx <= 1 && fy >= 0 && fy <= 1;
      g_localX = fx;
      g_localY = fy;
    }
    g_localInside = inside;
  }
  const bool toggleDown = focused && (GetAsyncKeyState(kToggleKey) & 0x8000) != 0;
  if (toggleDown && !g_toggleWasDown) {
    g_visible = !g_visible.load();
    g_toastUntil = 0;
    log::Writef("panel %s", g_visible.load() ? "shown" : "hidden");
  }
  g_toggleWasDown = toggleDown;
  {  // middle-click = ping (only while our panel is closed, so it never steals panel clicks)
    const bool midDown = focused && (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    if (midDown && !g_midWasDown && g_localInside.load() && !g_visible.load()) {
      g_localPingX = g_localX.load();
      g_localPingY = g_localY.load();
      g_localPing = true;
    }
    g_midWasDown = midDown;
  }

  const bool visible = g_visible.load();
  DrainQueue(visible);
  std::vector<RemoteCursor> cursors;
  {
    std::lock_guard<std::mutex> lk(g_cursorMx);
    cursors = g_cursors;
  }
  std::vector<Outline> outlines;
  {
    std::lock_guard<std::mutex> lk(g_outlineMx);
    outlines = g_outlines;
  }
  std::vector<LivePing> pings;
  {
    std::lock_guard<std::mutex> lk(g_pingMx);
    const unsigned long long now = GetTickCount64();
    g_pingList.erase(std::remove_if(g_pingList.begin(), g_pingList.end(),
                                    [now](const LivePing& p) { return now - p.start > kPingMs; }),
                     g_pingList.end());
    pings = g_pingList;
  }
  if (!visible && GetTickCount64() >= g_toastUntil && cursors.empty() && pings.empty() && outlines.empty()) {
    g_wantMouse = false;
    g_wantKeyboard = false;
    CaptureShot(sc);
    return;
  }
  if (!g_rtv && !CreateRenderTarget()) return;

  ImGui_ImplDX11_NewFrame();
  ImGui_ImplWin32_NewFrame();
  ImGuiIO& io = ImGui::GetIO();
  io.MouseDrawCursor = visible && g_drawImGuiCursor;
  PollMouseButtons(visible && focused);
  ImGui::NewFrame();
  if (visible) DrawPanel();
  else if (GetTickCount64() < g_toastUntil) DrawToast();
  DrawRemoteCursors(cursors);
  DrawOutlines(outlines);
  DrawPings(pings);
  ImGui::Render();

  ID3D11RenderTargetView* prevRtv = nullptr;
  ID3D11DepthStencilView* prevDsv = nullptr;
  g_context->OMGetRenderTargets(1, &prevRtv, &prevDsv);
  g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
  g_context->OMSetRenderTargets(1, &prevRtv, prevDsv);
  SafeRelease(prevRtv);
  SafeRelease(prevDsv);

  g_wantMouse = visible && io.WantCaptureMouse;
  g_wantKeyboard = visible && io.WantCaptureKeyboard;
  CaptureShot(sc);  // after our overlay, so shots show cursors and the panel
}

// No C++ objects with destructors here, so SEH is allowed.
bool RenderFrameSafe(IDXGISwapChain* sc) {
  __try {
    RenderFrame(sc);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

HRESULT STDMETHODCALLTYPE HkPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
  if (!(flags & DXGI_PRESENT_TEST) && !g_shutdown.load() && !g_failed.load()) {
    std::lock_guard lock(g_renderMutex);
    if (!g_shutdown.load() && !RenderFrameSafe(sc)) {
      g_failed = true;
      g_wantMouse = false;
      g_wantKeyboard = false;
      log::Write("exception while drawing the overlay; overlay disabled for this session");
    }
  }
  return g_origPresent(sc, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE HkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                          UINT flags) {
  {
    std::lock_guard lock(g_renderMutex);
    if (sc == g_swapChain) SafeRelease(g_rtv);  // must drop back buffer references before resizing
  }
  HRESULT hr = g_origResizeBuffers(sc, count, w, h, fmt, flags);
  {
    std::lock_guard lock(g_renderMutex);
    if (sc == g_swapChain && !g_shutdown.load()) {
      ReadSwapChainDesc(sc);
      log::Writef("ResizeBuffers -> %ux%u (hr 0x%08X)", g_bbWidth, g_bbHeight, static_cast<unsigned>(hr));
    }
  }
  return hr;
}

// ---------------------------------------------------------------------------------------------
// Install / shutdown
// ---------------------------------------------------------------------------------------------

// Creates a throwaway device + swap chain to read the IDXGISwapChain vtable.
bool GetSwapChainFunctions(void*& present, void*& resizeBuffers) {
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"goh_coop_dummy";
  RegisterClassExW(&wc);
  HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                             wc.hInstance, nullptr);
  if (!wnd) {
    log::Writef("dummy window failed (%lu)", GetLastError());
    return false;
  }
  DXGI_SWAP_CHAIN_DESC scd{};
  scd.BufferCount = 1;
  scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.OutputWindow = wnd;
  scd.SampleDesc.Count = 1;
  scd.Windowed = TRUE;
  scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

  IDXGISwapChain* sc = nullptr;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  HRESULT hr = E_FAIL;
  for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
    hr = D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &scd, &sc, &dev,
                                       nullptr, &ctx);
    if (SUCCEEDED(hr)) break;
  }
  bool ok = SUCCEEDED(hr);
  if (ok) {
    void** vtbl = *reinterpret_cast<void***>(sc);
    present = vtbl[8];
    resizeBuffers = vtbl[13];
  } else {
    log::Writef("dummy D3D11 device failed 0x%08X", static_cast<unsigned>(hr));
  }
  SafeRelease(sc);
  SafeRelease(ctx);
  SafeRelease(dev);
  DestroyWindow(wnd);
  UnregisterClassW(wc.lpszClassName, wc.hInstance);
  return ok;
}

void Shutdown(const char* reason) {
  if (g_shutdown.exchange(true)) return;
  log::Writef("shutting down overlay: %s", reason);
  // Restore the WndProc only if nobody subclassed after us; otherwise our proc stays as a pass-through.
  if (g_hwnd && g_origWndProc &&
      GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&HkWndProc)) {
    if (g_unicodeWindow) SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
    else SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
  }
  // Disable but don't remove: a thread may still be inside a trampoline. The module is pinned.
  MH_DisableHook(MH_ALL_HOOKS);
  {
    std::lock_guard lock(g_renderMutex);
    if (g_imguiReady) {
      DetachDevice();
      ImGui_ImplWin32_Shutdown();
      ImGui::DestroyContext();
      g_imguiReady = false;
    }
  }
  log::Write("overlay shut down cleanly");
}

}  // namespace

bool Install() {
  void* present = nullptr;
  void* resizeBuffers = nullptr;
  if (!GetSwapChainFunctions(present, resizeBuffers)) return false;
  log::Writef("IDXGISwapChain::Present at %p, ResizeBuffers at %p", present, resizeBuffers);

  MH_STATUS st = MH_Initialize();
  if (st != MH_OK) { log::Writef("MH_Initialize: %s", MH_StatusToString(st)); return false; }
  st = MH_CreateHook(present, reinterpret_cast<void*>(&HkPresent), reinterpret_cast<void**>(&g_origPresent));
  if (st != MH_OK) { log::Writef("hook Present: %s", MH_StatusToString(st)); return false; }
  st = MH_CreateHook(resizeBuffers, reinterpret_cast<void*>(&HkResizeBuffers),
                     reinterpret_cast<void**>(&g_origResizeBuffers));
  if (st != MH_OK) { log::Writef("hook ResizeBuffers: %s", MH_StatusToString(st)); return false; }
  st = MH_EnableHook(MH_ALL_HOOKS);
  if (st != MH_OK) { log::Writef("enable hooks: %s", MH_StatusToString(st)); return false; }
  log::Write("D3D11 hooks installed; waiting for the game's first Present");
  return true;
}

void SetRemoteCursors(const RemoteCursor* list, int count) {
  std::lock_guard<std::mutex> lk(g_cursorMx);
  g_cursors.assign(list, list + (count > 0 ? count : 0));
}

bool LocalCursor(float& x, float& y) {
  x = g_localX.load();
  y = g_localY.load();
  return g_localInside.load();
}

void OnProcessExit() {
  if (!g_shutdown.load()) {
    log::Write("process exiting without WM_DESTROY; skipping hook/D3D teardown (threads are gone)");
  }
}

}  // namespace goh::overlay

namespace goh::overlay {

void RequestShot(const char* path) {
  std::lock_guard<std::mutex> lk(g_shotMx);
  g_shotPath = path ? path : "";
}

}  // namespace goh::overlay

namespace goh::overlay {

void AddPing(const Ping& p) {
  std::lock_guard<std::mutex> lk(g_pingMx);
  if (g_pingList.size() >= 16) g_pingList.erase(g_pingList.begin());
  g_pingList.push_back(LivePing{p, GetTickCount64()});
}

bool TakeLocalPing(float& x, float& y) {
  if (!g_localPing.exchange(false)) return false;
  x = g_localPingX.load();
  y = g_localPingY.load();
  return true;
}

}  // namespace goh::overlay

namespace goh::overlay {

void SetOutlines(const Outline* list, int count) {
  std::lock_guard<std::mutex> lk(g_outlineMx);
  g_outlines.assign(list, list + (count > 0 ? count : 0));
}

}  // namespace goh::overlay
