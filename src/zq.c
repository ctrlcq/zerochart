#define _GNU_SOURCE
#include "zq.h"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct header {
    char magic[4];
    uint32_t json_len;
    uint64_t count;
    int64_t first, last;
};
static_assert(sizeof(struct header) == 32, "");

int zq_create(struct zq_file *z, const char *path, const char *json) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);   /* never overwrite a recording */
    if (fd < 0) return -1;
    z->f = fdopen(fd, "wb");
    if (!z->f) { close(fd); return -1; }
    setvbuf(z->f, NULL, _IOFBF, 1 << 20);
    z->count = 0;
    z->first = z->last = 0;

    struct header h = { .json_len = (uint32_t)strlen(json) };
    memcpy(h.magic, "ZQ01", 4);
    static const char zeros[32];
    fwrite(&h, sizeof h, 1, z->f);
    fwrite(json, 1, h.json_len, z->f);
    fwrite(zeros, 1, (32 - h.json_len % 32) % 32, z->f);
    return 0;
}

void zq_write(struct zq_file *z, const struct zq_event *ev, size_t n) {
    if (!n) return;
    if (!z->count) z->first = ev[0].ts;
    z->last = ev[n - 1].ts;
    z->count += n;
    fwrite(ev, sizeof *ev, n, z->f);
}

void zq_close(struct zq_file *z) {
    if (!z->f) return;
    fflush(z->f);
    fseek(z->f, 8, SEEK_SET);
    fwrite(&z->count, 8, 1, z->f);
    fwrite(&z->first, 8, 1, z->f);
    fwrite(&z->last, 8, 1, z->f);
    fclose(z->f);
    z->f = NULL;
}

int zq_load(struct zq_data *d, const char *path) {
    memset(d, 0, sizeof *d);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(struct header)) { close(fd); return -1; }
    void *m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;

    const struct header *h = m;
    size_t start = sizeof *h + (h->json_len + 31) / 32 * 32;
    if (memcmp(h->magic, "ZQ01", 4) || start > (size_t)st.st_size) {
        munmap(m, st.st_size);
        return -1;
    }
    uint64_t room = (st.st_size - start) / sizeof(struct zq_event);
    d->map = m;
    d->map_len = st.st_size;
    d->json = (const char *)m + sizeof *h;
    d->json_len = h->json_len;
    d->events = (const struct zq_event *)((const char *)m + start);
    d->count = h->count ? h->count : room;
    d->truncated = !h->count && room;
    if (d->count > room) d->count = room;
    if (d->truncated)          /* drop the half batch it was cut off in */
        while (d->count && zq_flags(&d->events[d->count - 1]) & ZQ_MORE) d->count--;
    return 0;
}

void zq_unload(struct zq_data *d) {
    if (d->map) munmap(d->map, d->map_len);
    d->map = NULL;
}
