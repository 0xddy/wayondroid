#include "rootless_apex.h"
#include "hwc_gralloc.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace vine::rootless;

extern "C" int vine_apexd_run(int, char**, const char*, int (*)(const char*, const char*));

static std::vector<std::string> states;
static int set_property(const char* key, const char* value) {
    states.emplace_back(std::string(key) + "=" + value);
    return 0;
}

static void test_init(const std::string& list) {
    const std::string original =
        "# service apexd /system/bin/apexd\n"
        "service  apexd  /system/bin/apexd\n    disabled\n"
        "service apexd-bootstrap /system/bin/apexd --bootstrap\n"
        "service apexd-snapshotde /system/bin/apexd --snapshotde\n"
        "service unrelated /system/bin/apexd --other\n";
    std::string edited = original, error;
    assert(redirect_apexd(&edited, &error));
    assert(edited.find("vine_apexd\n    disabled") != edited.npos);
    assert(edited.find("vine_apexd --bootstrap") != edited.npos);
    assert(edited.find("vine_apexd --snapshotde") != edited.npos);
    assert(edited.find("unrelated /system/bin/apexd") != edited.npos);
    assert(edited.find("# service apexd /system/bin/apexd") == 0);
    const std::string once = edited;
    assert(redirect_apexd(&edited, &error) && edited == once);
    edited = "service apexd /system/bin/apexd";
    assert(!redirect_apexd(&edited, &error));
    edited = original + "service apexd /system/bin/apexd\n";
    assert(!redirect_apexd(&edited, &error));

    char program[] = "apexd", boot[] = "--bootstrap", snapshot[] = "--snapshotde", other[] = "--other";
    char* args[] = {program, boot, nullptr};
    assert(vine_apexd_run(1, args, list.c_str(), set_property) != 0);
    std::ofstream(list) << "<apex-info-list/>";
    assert(vine_apexd_run(2, args, list.c_str(), set_property) == 0 && states.empty());
    assert(vine_apexd_run(1, args, list.c_str(), set_property) == 0);
    assert(states.size() == 1 && states[0] == "apexd.status=activated");
    args[1] = snapshot;
    assert(vine_apexd_run(2, args, list.c_str(), set_property) == 0);
    assert(states.size() == 3 && states[1] == "apexd.status=ready" && states[2] == "apex.all.ready=true");
    assert(vine_apexd_run(2, args, list.c_str(), [](const char* key, const char*) {
        assert(std::string(key) == "apexd.status");
        return -1;
    }) != 0);
    assert(vine_apexd_run(2, args, list.c_str(), [](const char* key, const char*) {
        return std::string(key) == "apex.all.ready" ? -1 : 0;
    }) != 0);
    args[1] = other;
    assert(vine_apexd_run(2, args, list.c_str(), set_property) != 0 && states.size() == 3);
    assert(vine_apexd_run(1, args, list.c_str(), [](const char*, const char*) { return -1; }) != 0);
}

int main(int argc, char** argv) {
    {
        static const char* flag = "1";
        static const char* vk = "gfxstream";
        const auto read = [](const char* key, char* out, const char*) {
            strcpy(out, !strcmp(key, "ro.vendor.vine.gpu") ? flag : vk);
            return (int)strlen(out);
        };
        char value[92] = "default";
        const char* key = "ro.hardware.gralloc";
        assert(vine_hwc_gralloc("unrelated", value, 7, read) == 7);
        flag = "0";
        assert(vine_hwc_gralloc(key, value, 7, read) == 7);
        flag = "1";
        vk = "different";
        assert(vine_hwc_gralloc(key, value, 7, read) == 7);
        vk = "gfxstream";
        assert(vine_hwc_gralloc(key, value, 7, read) == 4 && !strcmp(value, "vine"));
        strcpy(value, "minigbm");
        assert(vine_hwc_gralloc(key, value, 7, read) == 7 && !strcmp(value, "minigbm"));
    }
    if (argc == 2) {
        test_init(argv[1]);
        return 0;
    }
    if (argc != 3) return 2;
    std::string error;
    if (!prepare_apex(argv[1], argv[2], &error)) {
        std::cerr << error << "\n";
        return 1;
    }
    std::cout << (has_packaged_apex(argv[1]) ? "packaged" : "flat") << "\n";
    return 0;
}
