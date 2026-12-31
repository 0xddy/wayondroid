// Exercise the same unpack and per-boot preparation as the helper. No guest
// code runs on the host and no system property is written by this test.
#include "rootless/rootless_apex.h"
#include "rootless/rootless_prep.h"

#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    using namespace vine::rootless;
    const auto layout = layout_for(argv[1]);
    PrepOptions options;
    options.lib_dir = argv[1];
    options.host_has_32bit = true;
    std::string error;
    if (!prepare_apex(layout.rootfs, layout.store, &error) ||
        !has_packaged_apex(layout.rootfs) ||
        !prepare_rootfs(layout, options, &error)) {
        std::cerr << "APEX preparation failed: " << error << '\n';
        return 1;
    }
    return 0;
}
