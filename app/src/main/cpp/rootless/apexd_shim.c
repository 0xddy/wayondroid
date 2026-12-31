// The rootless engine prepares factory APEXes before init. Only implement
// the guest init lifecycle, not the package update or snapshot services.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __ANDROID__
#include <sys/mount.h>
#include <unistd.h>
#include <sys/system_properties.h>
#endif

int vine_apexd_run(int argc, char **argv, const char *list,
                   int (*set_property)(const char *, const char *))
{
    struct stat st;
    if (lstat(list, &st) || !S_ISREG(st.st_mode) || st.st_size == 0) {
        fprintf(stderr, "apexd: missing prepared APEX list\n");
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "--bootstrap")) return 0;
    // init waits for 'activated' before perform_apex_config. Publishing
    // 'ready' in the same invocation could race that wait indefinitely.
    if (argc == 1) return set_property("apexd.status", "activated") != 0;
    if (argc == 2 && !strcmp(argv[1], "--snapshotde")) {
        // Match apexd OnAllPackagesReady. Vendor VINTF stays on the
        // bootstrap manifest until the second property is published.
        if (set_property("apexd.status", "ready")) return 1;
        return set_property("apex.all.ready", "true") != 0;
    }
    fprintf(stderr, "apexd: unsupported command\n");
    return 2;
}

#ifdef __ANDROID__
int main(int argc, char **argv)
{
    // Bootstrap and default may have different /apex tmpfs mounts. Publish
    // the prepared factory view in each before advertising activation.
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--bootstrap"))) {
        if (mount("/factory-apex", "/apex", NULL, MS_BIND | MS_RDONLY, NULL)) {
            perror("apexd: bind prepared modules");
            return 1;
        }
    }
    if (argc == 1) {
        execl("/system/bin/vine_apex_service", "vine_apex_service", (char*)NULL);
        perror("apexd: start factory service");
        return 1;
    }
    return vine_apexd_run(argc, argv, "/apex/apex-info-list.xml", __system_property_set);
}
#endif
