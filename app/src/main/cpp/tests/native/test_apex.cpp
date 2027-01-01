#include "rootless_apex.h"
#include "hwc_gralloc.h"
#include "hwc_passthrough.h"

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
    // Single-layer fullscreen DEVICE passthrough eligibility checks.
    {
        struct FakeHandle {
            int version, numFds, numInts;
            int data[2 + 17];
        } cb{};
        cb.version = 12;
        cb.numFds = VINE_CB_NUM_FDS;
        cb.numInts = VINE_CB_MIN_INTS;
        int* ints = cb.data + cb.numFds;
        ints[VINE_CB_INT_WIDTH] = 1600;
        ints[VINE_CB_INT_HEIGHT] = 720;
        ints[VINE_CB_INT_MAGIC] = (int)VINE_CB_MAGIC;
        ints[VINE_CB_INT_HOST_HANDLE] = 42;
        ints[VINE_CB_INT_FORMAT] = VINE_HAL_PIXEL_FORMAT_RGBA_8888;

        struct FakeDisplay {
            vine_hwc_display_contents_1_t header;
            vine_hwc_layer_1_t extra[2];
        } disp{};
        disp.header.numHwLayers = 2;
        vine_hwc_layer_1_t& l0 = disp.header.hwLayers[0];
        vine_hwc_layer_1_t& l1 = disp.header.hwLayers[1];
        l0.compositionType = VINE_HWC_FRAMEBUFFER;
        l0.handle = reinterpret_cast<const vine_native_handle_t*>(&cb);
        l0.transform = 4; // HAL_TRANSFORM_ROT_90
        l0.blending = VINE_HWC_BLENDING_NONE;
        l0.sourceCropf = {0.0f, 0.0f, 1600.0f, 720.0f};
        l0.displayFrame = {0, 0, 720, 1600};
        l0.planeAlpha = 255;
        l1.compositionType = VINE_HWC_FRAMEBUFFER_TARGET;
        l1.displayFrame = {0, 0, 720, 1600};

        vine_gpu_handle_info_t info{};
        assert(vine_hwc_can_passthrough(&disp.header, &info));
        assert(info.host_handle == 42 && info.width == 1600 && info.height == 720 &&
               info.format == VINE_HAL_PIXEL_FORMAT_RGBA_8888);

        // Multi-layer scene must fall back to CLIENT.
        disp.header.numHwLayers = 3;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        disp.header.numHwLayers = 2;

        // Skip flag, alpha < 255, partial crop, partial displayFrame, bad magic -> CLIENT.
        l0.flags = VINE_HWC_SKIP_LAYER;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        l0.flags = 0;

        l0.planeAlpha = 200;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        l0.planeAlpha = 255;

        l0.sourceCropf.right = 800.0f;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        l0.sourceCropf.right = 1600.0f;

        l0.displayFrame.bottom = 1504;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        l0.displayFrame.bottom = 1600;

        l0.transform = 8;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        l0.transform = 7; // ROT_270
        assert(vine_hwc_can_passthrough(&disp.header, nullptr));

        ints[VINE_CB_INT_MAGIC] = 0;
        assert(!vine_hwc_can_passthrough(&disp.header, nullptr));
        ints[VINE_CB_INT_MAGIC] = (int)VINE_CB_MAGIC;
        assert(vine_hwc_can_passthrough(&disp.header, nullptr));

        // Monotonic host_handle -> unique native_handle_t* key cache prevents
        // hwcomposer.waydroid.so stale buffer_map hits after app force-stop/relaunch.
        vine_device_key_cache_t cache{};
        alignas(8) uint8_t slots[4][VINE_HANDLE_KEY_SLOT_BYTES];
        assert(vine_copy_native_handle_to_slot(slots[0], sizeof(slots[0]),
                                               reinterpret_cast<const vine_native_handle_t*>(&cb)));
        const auto* k0 = reinterpret_cast<const vine_native_handle_t*>(slots[0]);
        vine_gpu_handle_info_t copied{};
        assert(vine_hwc_extract_gpu_handle(k0, &copied) && copied.host_handle == 42 &&
               copied.width == 1600 && copied.height == 720);
        assert(vine_device_key_find(&cache, 42) == nullptr);
        vine_device_key_insert(&cache, 42, slots[0]);
        assert(vine_device_key_find(&cache, 42) == slots[0]);

        // Simulated relaunch: same caller native_handle_t* address now holds host_handle=99.
        ints[VINE_CB_INT_HOST_HANDLE] = 99;
        assert(vine_device_key_find(&cache, 99) == nullptr);
        assert(vine_copy_native_handle_to_slot(slots[1], sizeof(slots[1]),
                                               reinterpret_cast<const vine_native_handle_t*>(&cb)));
        assert(static_cast<void*>(slots[1]) != static_cast<void*>(slots[0]));
        vine_device_key_insert(&cache, 99, slots[1]);
        assert(vine_device_key_find(&cache, 99) == slots[1]);
        assert(vine_device_key_find(&cache, 42) == slots[0]);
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
