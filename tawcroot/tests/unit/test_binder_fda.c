/* Build for Linux or with the Android NDK. Only replace the freestanding
 * system call wrappers; use the shim's actual descriptor table. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../include/binder_wire.h"

#define PROT_READ_ PROT_READ
#define PROT_WRITE_ PROT_WRITE
#define MAP_PRIVATE_ MAP_PRIVATE
#define MAP_ANONYMOUS_ MAP_ANONYMOUS
#define TAWC_ENOMEM (-ENOMEM)
#define tawcroot_loader_page_size() ((size_t)sysconf(_SC_PAGESIZE))
#define tawc_mmap(...) ((long)mmap(__VA_ARGS__))
#define tawc_munmap munmap
#define tawc_close close
#include "../../src/binder_fda.h"

static struct fda_table table;
static const uint64_t address = 0x800004000ULL;
static uint8_t commands[16];
static uint64_t snapshot;

static void *finish_earlier_call(void *arg)
{
	(void)arg;
	fda_free_consumed(&table, commands, sizeof commands, snapshot);
	return NULL;
}

int main(void)
{
	const uint32_t prefix = BC_ENTER_LOOPER, release = BC_FREE_BUFFER;
	memcpy(commands, &prefix, 4);
	memcpy(commands + 4, &release, 4);
	memcpy(commands + 8, &address, 8);
	const struct bw_fixup fix[] = {
		{ .fd_index = 0, .fda_owner = 1 },
		{ .fd_index = 1, .fda_owner = 0 },
		{ .fd_index = 2, .fda_owner = 1 },
	};
	int keep = eventfd(1, EFD_CLOEXEC);
	assert(keep >= 0);
	int fds[] = { dup(keep), dup(keep), dup(keep) };
	int saved = dup(fds[0]);
	assert(saved >= 0 && fds[2] >= 0);
	assert(fda_save(&table, address, fix, fds, 3) == 0);
	snapshot = fda_snapshot(&table);
	fda_free_consumed(&table, commands, sizeof commands - 1, snapshot);
	assert(fcntl(fds[0], F_GETFD) >= 0);

	int next = dup(keep);
	assert(next >= 0);
	assert(fda_save(&table, address, fix, &next, 1) == 0);
	pthread_t thread;
	assert(!pthread_create(&thread, NULL, finish_earlier_call, NULL));
	assert(!pthread_join(thread, NULL));
	assert(fcntl(fds[0], F_GETFD) == -1 && errno == EBADF);
	assert(fcntl(fds[2], F_GETFD) == -1 && errno == EBADF);
	assert(fcntl(fds[1], F_GETFD) >= 0 && fcntl(saved, F_GETFD) >= 0);
	assert(fcntl(next, F_GETFD) >= 0);
	fda_free_consumed(&table, commands, sizeof commands, fda_snapshot(&table));
	assert(fcntl(next, F_GETFD) == -1 && errno == EBADF);
	assert(!table.live);

	for (int i = 0; i < 100000; i++) {
		int fd = dup(keep);
		assert(fd >= 0 && fda_save(&table, address, fix, &fd, 1) == 0);
		fda_free_consumed(&table, commands, sizeof commands, fda_snapshot(&table));
		assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
	}
	assert(!table.pages->next);
	for (int i = 0; i < 96; i++) {
		next = dup(keep);
		assert(next >= 0 && fda_save(&table, address + i, fix, &next, 1) == 0);
	}
	fda_destroy(&table);
	assert(!table.live && !table.pages && !table.unused);
	assert(fcntl(next, F_GETFD) == -1 && errno == EBADF);
	assert(!close(saved) && !close(fds[1]) && !close(keep));
}
