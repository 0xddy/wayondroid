// The rootless engine prepares factory APEXes before init. Only implement
// the guest init lifecycle, not the package update or snapshot services.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __ANDROID__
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
    if (argc == 2 && !strcmp(argv[1], "--snapshotde"))
        return set_property("apexd.status", "ready") != 0;
    fprintf(stderr, "apexd: unsupported command\n");
    return 2;
}

#ifdef __ANDROID__
int main(int argc, char **argv)
{
    return vine_apexd_run(argc, argv, "/apex/apex-info-list.xml", __system_property_set);
}
#endif
