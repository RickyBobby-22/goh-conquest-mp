#pragma once
#include <filesystem>
#include <string_view>

namespace goh::log {
// Log file: %USERPROFILE%\Documents\my games\gates of hell\goh_coop\goh_coop.log
void Init();
void Write(std::string_view msg);
void Writef(const char* fmt, ...);
void Shutdown();
// The goh_coop folder in Documents (empty if Init failed).
const std::filesystem::path& Dir();
}  // namespace goh::log
