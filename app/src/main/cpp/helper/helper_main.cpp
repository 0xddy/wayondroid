#include "rootless_server.h"
#include "line_server.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char** argv) {
    using namespace vine;
    signal(SIGPIPE, SIG_IGN);
    // --send SOCKET CMD ARGS...: one request to a running helper's debug socket
    if (argc >= 4 && !strcmp(argv[1], "--send")) return line_server_send(argv[2], std::vector<std::string>(argv + 3, argv + argc));
    std::string base_dir;
    std::string debug_socket;
    std::string self = argc > 0 ? argv[0] : "";
    const size_t slash = self.rfind('/');
    std::string lib_dir = slash == std::string::npos ? "" : self.substr(0, slash);
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--base" && has_value) base_dir = argv[++i];
        else if (a == "--libdir" && has_value) lib_dir = argv[++i];
        else if (a == "--debug-socket" && has_value) debug_socket = argv[++i];
    }
    if (base_dir.empty()) {
        fprintf(stderr, "usage: vine_helper --base <instances dir> [--libdir dir]\n");
        return 2;
    }
    umask(022);
    RootlessServer server(STDIN_FILENO, STDOUT_FILENO, {base_dir, lib_dir});
    std::string error;
    if (!debug_socket.empty() && !server.listen_debug(debug_socket, &error)) fprintf(stderr, "%s\n", error.c_str());
    return server.run();
}
