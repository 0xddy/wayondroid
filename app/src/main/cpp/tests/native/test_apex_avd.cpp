// Exercise the same unpack and per-boot preparation as the helper. No guest
// code runs on the host and no system property is written by this test.
#include "rootless/rootless_apex.h"
#include "rootless/rootless_prep.h"

#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2 && (argc != 3 || std::string(argv[2]) != "dma")) return 2;
    using namespace vine::rootless;
    if (!needs_virtual_bpf_abi("4.19.157-perf+") || !needs_virtual_bpf_abi("5.3.1") ||
        needs_virtual_bpf_abi("4.14.0") || needs_virtual_bpf_abi("5.4.186") ||
        needs_virtual_bpf_abi("6.6.0") || needs_virtual_bpf_abi("unknown")) return 3;
    const auto layout = layout_for(argv[1]);
    PrepOptions options;
    options.lib_dir = argv[1];
    options.host_has_32bit = true;
    options.dma_heap = argc == 3;
    std::string error;
    if (!prepare_apex(layout.rootfs, layout.store, &error) ||
        !has_packaged_apex(layout.rootfs) ||
        !prepare_rootfs(layout, options, &error)) {
        std::cerr << "APEX preparation failed: " << error << '\n';
        return 1;
    }
    return 0;
}
