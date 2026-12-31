// Exercise the production keeper with a bounded set of synthetic children.
// Build only this translation unit and vine_utils with section GC.
#include "../../rootless/rootless_instance.cpp"

int main(int argc, char** argv) {
    if (argc == 2) {
        const std::string mode = argv[1];
        for (int i = 0; i < 12; ++i) {
            const pid_t child = fork();
            if (child < 0) return 3;
            if (!child) {
                prctl(PR_SET_NAME, mode == "services" ? "service" : "init");
                if (mode == "transient") {
                    usleep(100000);
                    prctl(PR_SET_NAME, "service");
                }
                sleep(4);
                _exit(0);
            }
        }
        sleep(2);
        return 0;
    }
    for (const std::string mode : {"services", "transient", "stalled"}) {
        int report[2];
        if (pipe(report) != 0) return 2;
        const pid_t keeper = fork();
        if (keeper < 0) return 2;
        if (!keeper) vine::rootless::keeper_main({argv[0], mode}, {}, ".", -1, report[1]);
        close(report[1]);
        pid_t guest;
        if (read(report[0], &guest, sizeof guest) != sizeof guest || guest < 1) return 2;
        close(report[0]);
        int status;
        if (waitpid(keeper, &status, 0) != keeper || !WIFEXITED(status) ||
            WEXITSTATUS(status) != (mode == "stalled" ? 124 : 0)) return 1;
        printf("PASS %s\n", mode.c_str());
    }
}
