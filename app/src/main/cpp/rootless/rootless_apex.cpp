#include "rootless_apex.h"
#include "rootless_apex_zip.h"
#include "ext4_extract.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace vine::rootless {
namespace {
namespace fs = std::filesystem;

constexpr uint64_t kManifestLimit = 1 << 20;
constexpr uint64_t kMemberLimit = 1 << 30;
constexpr const char* kIndex = ".vine-apex-v1";
constexpr const char* kList = "apex-info-list.xml";

void require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error(reason);
}

bool regular(const fs::path& path) {
    return fs::is_regular_file(fs::symlink_status(path));
}

bool directory(const fs::path& path) {
    return fs::is_directory(fs::symlink_status(path));
}

// An absolute link inside the factory APEX bind can be resolved by the
// host linker. Only materialize links to the guest's own regular system
// libraries, never arbitrary guest paths or versioned module aliases.
void localize_system_libraries(const fs::path& root, const fs::path& apex) {
    const auto libs = root / "system/lib64";
    if (!directory(root / "system") || !directory(libs)) return;
    for (const auto& module : fs::directory_iterator(apex)) {
        const auto dir = module.path() / "lib64";
        if (!directory(module.path()) || !directory(dir)) continue;
        for (const auto& entry : fs::directory_iterator(dir)) {
            const auto& link = entry.path();
            if (!fs::is_symlink(entry.symlink_status()) || link.extension() != ".so") continue;
            const auto target = fs::path("/system/lib64") / link.filename();
            const auto source = libs / link.filename();
            if (fs::read_symlink(link) != target || !regular(source)) continue;
            const auto tmp = dir / ("." + link.filename().string() + ".pending");
            fs::remove(tmp);
            fs::copy_file(source, tmp);
            fs::rename(tmp, link);
        }
    }
}

std::string read_small(const fs::path& path) {
    require(regular(path), "missing " + path.filename().string());
    auto size = fs::file_size(path);
    require(size && size <= kManifestLimit, "invalid manifest size");
    std::string bytes(size, '\0');
    std::ifstream file(path, std::ios::binary);
    require(bool(file.read(bytes.data(), size)), "short manifest read");
    return bytes;
}

void save(const fs::path& path, const std::string& data) {
    std::ofstream file(path);
    file << data;
    file.close();
    require(bool(file), "could not write " + path.string());
}

bool safe_name(const std::string& s) {
    return !s.empty() && s.size() <= 200 && s.front() != '.' && s.find("..") == s.npos &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == s.npos;
}

struct Manifest {
    std::string name, version_name;
    uint64_t version = 0;
    bool shared = false;

    std::string id() const { return name + "@" + std::to_string(version); }
};

uint64_t varint(std::string_view& input) {
    uint64_t value = 0;
    for (int shift = 0; shift <= 63; shift += 7) {
        require(!input.empty(), "truncated protobuf");
        const auto byte = static_cast<uint8_t>(input.front());
        input.remove_prefix(1);
        require(shift != 63 || byte <= 1, "protobuf overflow");
        value |= uint64_t(byte & 127) << shift;
        if (!(byte & 128)) return value;
    }
    throw std::runtime_error("bad protobuf varint");
}

// Fields of AOSP system/apex/proto/apex_manifest.proto used by apex-info-list.
Manifest manifest(std::string_view bytes) {
    Manifest m;
    while (!bytes.empty()) {
        const uint64_t key = varint(bytes);
        const auto field = key >> 3;
        const auto wire = key & 7;
        require(field && field < (1u << 29), "bad protobuf tag");
        if (field == 1 || field == 5) require(wire == 2, "bad manifest string");
        if (field == 2 || field == 11) require(wire == 0, "bad manifest integer");
        if (!wire) {
            auto number = varint(bytes);
            if (field == 2) {
                require(!m.version && number && number <= INT64_MAX, "invalid APEX version");
                m.version = number;
            }
            if (field == 11) m.shared = number != 0;
            continue;
        }
        require(wire == 1 || wire == 2 || wire == 5, "unsupported protobuf wire type");
        const auto size = wire == 2 ? varint(bytes) : (wire == 1 ? 8 : 4);
        require(size <= bytes.size(), "truncated manifest field");
        if (field == 1) {
            require(m.name.empty() && size, "invalid APEX name");
            m.name = bytes.substr(0, size);
        }
        if (field == 5) m.version_name = bytes.substr(0, size);
        bytes.remove_prefix(size);
    }
    require(safe_name(m.name) && m.version, "invalid APEX identity");
    return m;
}

std::string xml_escape(const std::string& value) {
    std::string result;
    for (unsigned char c : value) {
        require(c >= 32, "invalid XML attribute");
        switch (c) {
            case '&': result += "&amp;"; break;
            case '<': result += "&lt;"; break;
            case '>': result += "&gt;"; break;
            case '"': result += "&quot;"; break;
            default: result += c;
        }
    }
    return result;
}

struct Package {
    std::string path, partition;
    bool flat;
};

std::vector<Package> scan(const fs::path& root) {
    std::vector<Package> packages;
    bool packaged = false;
    // Never follow an absolute guest symlink into the host's /system or /vendor.
    if (!directory(root / "system")) return {};
    for (const auto& [dir, partition] : {
            std::pair{"system", "SYSTEM"}, {"system_ext", "SYSTEM_EXT"}, {"product", "PRODUCT"},
            {"vendor", "VENDOR"}, {"system/system_ext", "SYSTEM_EXT"}, {"system/product", "PRODUCT"},
            {"system/vendor", "VENDOR"}}) {
        const auto base = root / dir / "apex";
        if (!directory(base.parent_path()) || !directory(base)) continue;
        for (const auto& item : fs::directory_iterator(base)) {
            const auto& path = item.path();
            const bool flat = directory(path);
            if (!flat && path.extension() != ".apex" && path.extension() != ".capex") continue;
            if (!flat) {
                require(regular(path), "APEX package must be a regular file");
                packaged = true;
            }
            packages.push_back({"/" + path.lexically_relative(root).string(), partition, flat});
            require(packages.size() <= 512, "too many APEX modules");
        }
    }
    if (!packaged) return {}; // Flattened ROMs retain the original init and apexd.
    std::sort(packages.begin(), packages.end(),
              [](const Package& a, const Package& b) { return a.path < b.path; });
    return packages;
}

Manifest package_manifest(const fs::path& archive, const fs::path& stage, bool* compressed = nullptr) {
    auto tmp = stage / ".manifest";
    extract_apex_member(archive, "apex_manifest.pb", tmp, kManifestLimit, compressed);
    auto m = manifest(read_small(tmp));
    fs::remove(tmp);
    return m;
}

void build_view(const fs::path& root, const fs::path& stage, const fs::path& owners,
                const std::vector<Package>& packages) {
    uint64_t remaining = 4ULL << 30;
    std::ostringstream index;
    std::set<std::string> names;
    for (const auto& package : packages) {
        const auto src = root / package.path.substr(1);
        try {
            require(safe_name(src.filename().string()), "invalid package filename");
            // Android 16 QPR images also ship compressed modules named .apex.
            bool compressed = false;
            auto m = package.flat ? manifest(read_small(src / "apex_manifest.pb")) : package_manifest(src, stage, &compressed);
            require(names.insert(m.name).second, "duplicate APEX module " + m.name);
            if (package.flat) {
                fs::create_symlink(package.path, stage / m.name);
            } else {
                auto archive = src;
                if (compressed || src.extension() == ".capex") {
                    const auto filename = "." + m.id() + ".decompressed.apex";
                    archive = stage / filename;
                    extract_apex_member(src, "original_apex", archive, kMemberLimit);
                    require(package_manifest(archive, stage).id() == m.id(), "CAPEX manifest mismatch");
                }
                const auto payload = stage / ".payload.img";
                remaining -= extract_apex_member(archive, "apex_payload.img", payload,
                                                 std::min(kMemberLimit, remaining));
                char message[512]{};
                // linkerconfig enumerates real directories without an @version
                // suffix. A symlink at the canonical name hides the module.
                const auto dest = stage / m.name;
                if (vine_ext4_extract(payload.c_str(), dest.c_str(), owners.c_str(), message, sizeof message)) {
                    throw std::runtime_error(message);
                }
                fs::remove(payload);
                fs::create_symlink(m.name, stage / m.id());
            }
            index << package.path << ' ' << m.id() << '\n';
        } catch (const std::exception& e) {
            throw std::runtime_error(package.path + ": " + e.what());
        }
    }
    save(stage / kIndex, index.str());
}

// Rebuild the list from the published payload manifests, including on cache
// hits. This checks identities and detects truncated XML without opening ZIPs.
std::string module_list(const fs::path& root, const fs::path& apex, const std::vector<Package>& packages,
                        bool legacy = false) {
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n";
    std::istringstream index(read_small(apex / kIndex));
    std::string path, id;
    for (const auto& package : packages) {
        require((index >> path >> id) && path == package.path, "APEX package list changed");
        const auto at = id.find('@');
        const auto name = id.substr(0, at);
        require(at != id.npos && safe_name(name) && id.size() > at + 1 &&
                    id.find_first_not_of("0123456789", at + 1) == id.npos, "bad APEX index");
        const auto canonical = apex / name, versioned = apex / id;
        if (package.flat) {
            require(fs::read_symlink(canonical) == path, "broken APEX link " + name);
        } else {
            // Older instances used the reverse layout. Keep the directory's
            // inode (and the owners table entry), including across a retry.
            if (directory(versioned)) {
                require(manifest(read_small(versioned / "apex_manifest.pb")).id() == id,
                        "payload manifest mismatch for " + id);
                if (fs::exists(fs::symlink_status(canonical))) {
                    require(fs::is_symlink(canonical) && fs::read_symlink(canonical) == id,
                            "broken APEX link " + name);
                    fs::remove(canonical);
                }
                fs::rename(versioned, canonical);
            }
            require(directory(canonical), "incomplete " + id);
            if (!fs::exists(fs::symlink_status(versioned))) fs::create_symlink(name, versioned);
            require(fs::is_symlink(versioned) && fs::read_symlink(versioned) == name,
                    "broken APEX link " + name);
        }
        auto active = package.path;
        const auto module = package.flat ? root / path.substr(1) : canonical;
        require(directory(module), "incomplete " + id);
        const auto m = manifest(read_small(module / "apex_manifest.pb"));
        require(m.id() == id, "payload manifest mismatch for " + id);
        const auto file = "." + id + ".decompressed.apex";
        if (!package.flat && (fs::path(path).extension() == ".capex" || regular(apex / file))) {
            require(regular(apex / file), "missing decompressed " + id);
            active = "/apex/" + file;
        }
        xml << "  <apex-info moduleName=\"" << m.name << "\" modulePath=\"" << active
            << "\" preinstalledModulePath=\"" << package.path << "\" versionCode=\"" << m.version
            << "\" versionName=\"" << xml_escape(m.version_name) << "\" isFactory=\"true\" isActive=\"true\"";
        // AOSP apexd supplies st_mtime here. odrefresh requires this field.
        if (!legacy) {
            struct stat st{};
            const auto file = active.compare(0, 6, "/apex/") == 0 ? apex / active.substr(6) : root / active.substr(1);
            require(!lstat(file.c_str(), &st), "missing active module " + name);
            xml << " lastUpdateMillis=\"" << st.st_mtime << "\"";
        }
        xml << " provideSharedApexLibs=\"" << (m.shared ? "true" : "false")
            << "\" partition=\"" << package.partition << "\"/>\n";
    }
    require(!(index >> path), "unexpected cached module");
    return xml.str() + "</apex-info-list>\n";
}

} // namespace

bool has_packaged_apex(const std::string& root) {
    std::error_code ec;
    auto path = fs::path(root) / "apex";
    return fs::is_directory(fs::symlink_status(path, ec)) &&
           fs::is_regular_file(fs::symlink_status(path / kIndex, ec));
}

bool prepare_apex(const std::string& root, const std::string& store, std::string* error) {
    const auto apex = fs::path(root) / "apex";
    const auto pending = fs::path(root).parent_path() / "apex.pending";
    const auto stage = pending / "view";
    bool staging = false;
    try {
        const auto packages = scan(root);
        if (has_packaged_apex(root)) {
            localize_system_libraries(root, apex);
            const auto previous = read_small(apex / kList);
            const auto current = module_list(root, apex, packages);
            require(!packages.empty(), "APEX list changed or incomplete");
            if (previous != current) {
                require(previous == module_list(root, apex, packages, true), "APEX list changed or incomplete");
                const auto tmp = apex / ".list.pending";
                fs::remove(tmp);
                save(tmp, current);
                fs::rename(tmp, apex / kList);
            }
            return true;
        }
        if (packages.empty()) return true;
        require(!fs::exists(fs::symlink_status(apex)) || (directory(apex) && fs::is_empty(apex)),
                "refusing to replace existing /apex");
        // Outside the guest tree. A killed extraction can be retried without
        // invalidating rootfs.stamp or resetting an existing guest's /data.
        fs::remove_all(pending);
        fs::create_directory(pending);
        staging = true;
        fs::create_directory(stage);
        // Keep inode registrations for failed extractions out of the live table.
        const auto owners = fs::path(store) / "owners";
        const auto new_owners = pending / "owners";
        if (fs::exists(fs::symlink_status(owners))) {
            require(regular(owners), "invalid ownership table");
            fs::copy_file(owners, new_owners);
        }
        build_view(root, stage, new_owners, packages);
        localize_system_libraries(root, stage);
        save(stage / kList, module_list(root, stage, packages));
        fs::rename(new_owners, owners);
        fs::rename(stage, apex);
        std::error_code ignored;
        fs::remove(pending, ignored);
        return true;
    } catch (const std::exception& e) {
        if (staging) {
            // Keep the empty pending marker for retry, but release disk space.
            std::error_code ignored;
            fs::remove_all(stage, ignored);
            fs::remove(pending / "owners", ignored);
        }
        if (error) *error = std::string("APEX: ") + e.what();
        return false;
    }
}

bool redirect_apexd(std::string* rc, std::string* error) {
    std::istringstream input(*rc);
    std::string line, result;
    std::set<std::string> found;
    while (std::getline(input, line)) {
        std::istringstream words(line);
        std::string directive, service, command, option;
        if ((words >> directive >> service >> command) && directive == "service" &&
            (service == "apexd" || service == "apexd-bootstrap" || service == "apexd-snapshotde")) {
            std::string extra;
            words >> option;
            if (!option.empty() && option[0] == '#') option.clear();
            const char* expected = service == "apexd" ? "" :
                                   service == "apexd-bootstrap" ? "--bootstrap" : "--snapshotde";
            if ((command != "/system/bin/apexd" && command != "/system/bin/vine_apexd") ||
                option != expected || (!option.empty() && (words >> extra) && extra[0] != '#') ||
                !found.insert(service).second) {
                if (error) *error = "unsupported APEX init service: " + service;
                return false;
            }
            line.replace(line.find(command), command.size(), "/system/bin/vine_apexd");
        }
        result += line;
        if (!input.eof()) result += '\n';
    }
    if (found.size() != 3) {
        if (error) *error = "missing apexd, apexd-bootstrap or apexd-snapshotde in apexd.rc";
        return false;
    }
    *rc = std::move(result);
    return true;
}

} // namespace vine::rootless
