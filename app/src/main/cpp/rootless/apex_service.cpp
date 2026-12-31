// Factory-only android.apex.IApexService for a packaged Waydroid guest.
// The property transition is made only after Binder has registered the
// service. Keystore reads the real module versions before boot can proceed.
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace {
struct Module {
    std::string name, path, preinstalled, version_name;
    int64_t version;
    int8_t partition;
};
using Modules = std::vector<Module>;

// Parse only the engine's own validated, one-record-per-line output from
// rootless_apex.cpp. Do not accept arbitrary vendor XML or partial lists.
bool read_modules(std::istream& in, Modules& modules) {
    std::string row;
    if (!std::getline(in, row) || row != "<?xml version=\"1.0\" encoding=\"utf-8\"?>" ||
        !std::getline(in, row) || row != "<apex-info-list>") return false;
    while (std::getline(in, row)) {
        if (row == "</apex-info-list>") return !modules.empty() && in.peek() == EOF;
        if (modules.size() == 512 || row.compare(0, 13, "  <apex-info ") != 0) return false;
        auto attr = [&](const std::string& key) {
            const std::string marker = " " + key + "=\"";
            auto pos = row.find(marker);
            if (pos == row.npos) return std::string();
            pos += marker.size();
            const auto end = row.find('"', pos);
            if (end == row.npos) return std::string();
            return row.substr(pos, end - pos);
        };
        Module m{attr("moduleName"), attr("modulePath"), attr("preinstalledModulePath"),
                 attr("versionName"), 0, -1};
        const auto version = attr("versionCode");
        if (m.name.empty() || m.path.empty() || m.preinstalled.empty() || version.empty() ||
            attr("isFactory") != "true" || attr("isActive") != "true") return false;
        for (char ch : version) {
            if (ch < '0' || ch > '9' || m.version > (INT64_MAX - (ch - '0')) / 10) return false;
            m.version = m.version * 10 + ch - '0';
        }
        for (const auto& [entity, ch] : {std::pair{"&quot;", '"'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}}) {
            size_t off = 0;
            while ((off = m.version_name.find(entity, off)) != std::string::npos)
                m.version_name.replace(off++, std::char_traits<char>::length(entity), 1, ch);
        }
        const auto partition = attr("partition");
        static const char* const names[] = {"SYSTEM", "SYSTEM_EXT", "PRODUCT", "VENDOR", "ODM"};
        for (int8_t i = 0; i < 5; ++i) if (partition == names[i]) m.partition = i;
        if (m.partition < 0) return false;
        modules.push_back(std::move(m));
    }
    return false;
}

// AOSP android16-release, system/apex/apexd/aidl/android/apex/ApexInfo.aidl.
// Each element of the typed array has a presence word and size-prefixed body.
binder_status_t write_module(AParcel* out, const void* data, size_t index) {
    const auto& m = static_cast<const Modules*>(data)->at(index);
    auto put = [&](const std::string& s) { return AParcel_writeString(out, s.c_str(), s.size()); };
    if (AParcel_writeInt32(out, 1)) return STATUS_NO_MEMORY;
    const int32_t start = AParcel_getDataPosition(out);
    if (AParcel_writeInt32(out, 0) || put(m.name) || put(m.path) || put(m.preinstalled) ||
        AParcel_writeInt64(out, m.version) || put(m.version_name) ||
        AParcel_writeBool(out, true) || AParcel_writeBool(out, true) ||
        AParcel_writeBool(out, false) || AParcel_writeBool(out, false) ||
        AParcel_writeByte(out, m.partition)) return STATUS_NO_MEMORY;
    const int32_t end = AParcel_getDataPosition(out);
    if (AParcel_setDataPosition(out, start) || AParcel_writeInt32(out, end - start))
        return STATUS_BAD_VALUE;
    return AParcel_setDataPosition(out, end);
}

binder_status_t transact(AIBinder* binder, transaction_code_t code, const AParcel*, AParcel* out) {
    // Transaction order in android16-release IApexService.aidl.
    constexpr uint32_t sessions = 4, active = 7, all = 8, boot_completed = 20;
    if (code != sessions && code != active && code != all && code != boot_completed)
        return STATUS_UNKNOWN_TRANSACTION;
    const uid_t uid = AIBinder_getCallingUid();
    if (uid != 0 && uid != 1000 && !(uid == 1017 && code == active)) return STATUS_PERMISSION_DENIED;
    const auto* modules = static_cast<const Modules*>(AIBinder_getUserData(binder));
    if (AParcel_writeInt32(out, EX_NONE)) return STATUS_NO_MEMORY;
    if (code == sessions) return AParcel_writeInt32(out, 0); // no staged updates
    if (code == boot_completed) return STATUS_OK;
    return AParcel_writeParcelableArray(out, modules, modules->size(), write_module);
}
} // namespace

int main() {
    std::ifstream in("/apex/apex-info-list.xml");
    Modules modules;
    if (!read_modules(in, modules)) return 1;
    // These platform APIs are exported by the guest system's libbinder_ndk,
    // but are not part of the public app NDK stub library.
    auto add = reinterpret_cast<binder_status_t (*)(AIBinder*, const char*)>(
        dlsym(RTLD_DEFAULT, "AServiceManager_addService"));
    auto join = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "ABinderProcess_joinThreadPool"));
    if (!add || !join) return 2;
    auto* cls = AIBinder_Class_define("android.apex.IApexService",
        [](void* p) { return p; }, [](void*) {}, transact);
    if (!cls) return 3;
    auto* service = AIBinder_new(cls, &modules);
    if (!service || add(service, "apexservice") != STATUS_OK) return 4;
    if (__system_property_set("apexd.status", "activated")) return 5;
    join();
    return 6;
}
