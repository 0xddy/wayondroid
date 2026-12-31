#pragma once

#include <string>

namespace vine::rootless {

// Publish the factory APEX view before resolving any /apex/... guest symlink.
// The original ROM and the instance's /data are never modified here.
bool prepare_apex(const std::string& root, const std::string& store, std::string* error);
bool has_packaged_apex(const std::string& root);
bool redirect_apexd(std::string* rc, std::string* error);

} // namespace vine::rootless
