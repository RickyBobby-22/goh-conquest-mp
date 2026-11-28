#pragma once
#include <string>

// Mod version (shown in the log and by the installer) and the game version shown to players.
#define GOH_COOP_VERSION "0.14.0-release-prep"
#define GOH_TARGET_BUILD_W "1.0.6.9"  // must match kTargetBuild below

namespace goh::version {

// The exact build we were written against. The exe has no VERSIONINFO resource,
// so we identify it by file size + SHA-256 (and log the PE timestamp for reference).
inline constexpr const char* kTargetBuild = "1.0.6.9-fd5c5ce0f";
inline constexpr unsigned long long kTargetSize = 23762944ull;
inline constexpr const char* kTargetSha256 = "81A13DE787C1869B766004CDCADB9FF99012F0B1B58B89DB9A7741B10B9F059A";

struct Result {
  bool ok = false;
  std::string reason;       // human readable, always set
  bool gameClient = false;  // we are inside call_to_arms.exe (a mismatch there = game patch day)
  std::string sha256;       // of the running exe (identifies the build that didn't match)
};

// Checks that we are inside call_to_arms.exe of the exact target build. Logs details.
Result Check();

}  // namespace goh::version
