/* BINDER_TYPE_FDA descriptors belong to the received transaction buffer.
 * Keep the actual SCM_RIGHTS numbers private, never close numbers read
 * back from a parcel. Access under binder.c's table lock. */
#pragma once

struct fda_batch {
	struct fda_batch *next;
	uint64_t address, serial;
	unsigned count;
	int fds[BW_MAX_FDS];
};

struct fda_page {
	struct fda_page *next;
	struct fda_batch batches[];
};

struct fda_table {
	struct fda_page *pages;
	struct fda_batch *live, *unused;
	uint64_t serial;
};

/* A completed BC_FREE_BUFFER may return to the caller after another
 * thread has already received a new transaction at the same address.
 * Only retire deliveries visible when this write began. */
static uint64_t fda_snapshot(const struct fda_table *t)
{
	return __atomic_load_n(&t->serial, __ATOMIC_ACQUIRE);
}

static int fda_save(struct fda_table *t, uint64_t address,
		    const struct bw_fixup *fix, const int *fds, int count)
{
	if (!t->unused) {
		const size_t size = tawcroot_loader_page_size();
		long mem = tawc_mmap(0, size, PROT_READ_ | PROT_WRITE_,
				     MAP_PRIVATE_ | MAP_ANONYMOUS_, -1, 0);
		if (mem < 0 && mem > -4096) return TAWC_ENOMEM;
		struct fda_page *page = (struct fda_page *)mem;
		page->next = t->pages;
		t->pages = page;
		size_t n = (size - sizeof *page) / sizeof(struct fda_batch);
		for (size_t i = 0; i < n; i++) {
			page->batches[i].next = t->unused;
			t->unused = &page->batches[i];
		}
	}
	struct fda_batch *batch = t->unused;
	t->unused = batch->next;
	batch->address = address;
	batch->count = 0;
	for (int i = 0; i < count; i++)
		if (fix[i].fda_owner) batch->fds[batch->count++] = fds[fix[i].fd_index];
	batch->next = t->live;
	t->live = batch;
	batch->serial = __atomic_add_fetch(&t->serial, 1, __ATOMIC_RELEASE);
	return 0;
}

static void fda_release(struct fda_table *t, uint64_t address, uint64_t through)
{
	struct fda_batch **link = &t->live;
	while (*link) {
		struct fda_batch *batch = *link;
		if (batch->address != address || batch->serial > through) {
			link = &batch->next;
			continue;
		}
		*link = batch->next;
		for (unsigned i = 0; i < batch->count; i++) tawc_close(batch->fds[i]);
		batch->next = t->unused;
		t->unused = batch;
	}
}

static void fda_free_consumed(struct fda_table *t, const uint8_t *bc, uint64_t size,
			     uint64_t through)
{
	for (uint64_t pos = 0; t->live && size - pos >= 4;) {
		uint32_t cmd;
		memcpy(&cmd, bc + pos, 4);
		uint64_t len = _IOC_SIZE(cmd);
		if (size - pos - 4 < len) break;
		if (cmd == BC_FREE_BUFFER) {
			uint64_t address;
			memcpy(&address, bc + pos + 4, sizeof address);
			fda_release(t, address, through);
		}
		pos += 4 + len;
	}
}

static void fda_destroy(struct fda_table *t)
{
	for (struct fda_batch *b = t->live; b; b = b->next)
		for (unsigned i = 0; i < b->count; i++) tawc_close(b->fds[i]);
	while (t->pages) {
		struct fda_page *page = t->pages;
		t->pages = page->next;
		tawc_munmap(page, tawcroot_loader_page_size());
	}
	*t = (struct fda_table){0};
}
