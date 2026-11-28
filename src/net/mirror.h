#pragma once
// Campaign save files for Conquest MP: locating the host's save and writing a client's mirror copy.
#include <cstdint>
#include <filesystem>
#include <string>

namespace goh::mirror {

// Name used for a client's mirror campaign: both the file name and the internal {name "..."}.
// The game autosaves to "<internal name>.sav", so a mirror must never share a name with a real
// campaign (see the save-copy trap in docs/HANDOFF.md).
inline constexpr const char* kMirrorName = "goh_coop mirror";

// Documents\my games\gates of hell\profiles\<steam account id>\campaign
std::filesystem::path CampaignDir(uint64_t steamId);

bool ReadAll(const std::filesystem::path& p, std::string& out);

// Internal campaign name of a save file's bytes ({name "..."} in the "status" zip entry), "" if unreadable.
std::string CampaignNameOf(const std::string& saveBytes);

// Writes saveBytes as <dir>\<kMirrorName>.sav with the internal name replaced by kMirrorName.
bool WriteMirror(const std::filesystem::path& dir, const std::string& saveBytes, std::filesystem::path& written);

}  // namespace goh::mirror
