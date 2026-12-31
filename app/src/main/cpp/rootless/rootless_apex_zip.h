#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace vine::rootless {

// Read a single fixed member of a signed APEX (ZIP32, stored or deflated).
// No archive entry name is ever passed to the filesystem. Throws on errors.
uint64_t extract_apex_member(const std::filesystem::path& archive, const std::string& member,
                             const std::filesystem::path& destination, uint64_t limit,
                             bool* is_compressed = nullptr);

} // namespace vine::rootless
