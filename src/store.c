#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#include "aligned/session.h"   /* ALIGNED_PATH_MAX */
#include "aligned/store.h"

/* ---------------------------------------------------------------- paths - */

static int mkdir_p(const char *path)
{
    char tmp[ALIGNED_PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) {
        return ALIGNED_ERR_INVAL;
    }
    memcpy(tmp, path, n + 1);
    while (n > 1 && tmp[n - 1] == '/') {
        tmp[--n] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
            return ALIGNED_ERR_IO;
        }
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return ALIGNED_ERR_IO;
    }
    return ALIGNED_OK;
}

/*
 * Recursive delete, used only on trial directories this library created.
 * Deliberately does not follow symlinks: a stray link inside a run directory
 * must never turn "drop the losing trial" into deleting something else.
 */
static int remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? ALIGNED_OK : ALIGNED_ERR_IO;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0 ? ALIGNED_OK : ALIGNED_ERR_IO;
    }

    DIR *d = opendir(path);
    if (!d) {
        return ALIGNED_ERR_IO;
    }
    struct dirent *e;
    int rc = ALIGNED_OK;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        char child[ALIGNED_PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >= (int)sizeof(child)) {
            rc = ALIGNED_ERR_INVAL;
            break;
        }
        int r = remove_tree(child);
        if (r != ALIGNED_OK) {
            rc = r;
            break;
        }
    }
    closedir(d);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    return rmdir(path) == 0 ? ALIGNED_OK : ALIGNED_ERR_IO;
}

/* ----------------------------------------------------------- frame store */

typedef struct {
    aligned_frame_meta meta;
    size_t             slot;
    int                live;
} fentry;

struct aligned_fstore {
    int      fd;
    size_t   slot_bytes;
    size_t   capacity;
    size_t   slots_used;    /* high-water slot index handed out */
    fentry  *entries;
    size_t   nentries;
    size_t   entries_cap;
    size_t   nlive;
    size_t  *free_slots;
    size_t   nfree;
    char     path[ALIGNED_PATH_MAX];
};

static int have_space_for(const char *dir, uint64_t bytes)
{
    struct statvfs vfs;
    if (statvfs(dir, &vfs) != 0) {
        return ALIGNED_OK;  /* cannot tell; let the write fail honestly later */
    }
    uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    /* Leave a little headroom so we are not the reason the disk fills. */
    return (avail > bytes + (64u << 20)) ? ALIGNED_OK : ALIGNED_ERR_NOSPACE;
}

int aligned_fstore_create(const char *dir, const char *name,
                          size_t slot_bytes, size_t capacity,
                          aligned_fstore **out)
{
    if (!dir || !name || !out || slot_bytes == 0 || capacity == 0) {
        return ALIGNED_ERR_INVAL;
    }
    int rc = mkdir_p(dir);
    if (rc != ALIGNED_OK) {
        return rc;
    }

    uint64_t total = (uint64_t)slot_bytes * (uint64_t)capacity;
    rc = have_space_for(dir, total);
    if (rc != ALIGNED_OK) {
        return rc;
    }

    aligned_fstore *fs = calloc(1, sizeof(*fs));
    if (!fs) {
        return ALIGNED_ERR_NOMEM;
    }
    fs->slot_bytes  = slot_bytes;
    fs->capacity    = capacity;
    fs->entries_cap = capacity;
    fs->entries     = calloc(fs->entries_cap, sizeof(*fs->entries));
    fs->free_slots  = calloc(capacity, sizeof(*fs->free_slots));
    if (!fs->entries || !fs->free_slots) {
        free(fs->entries);
        free(fs->free_slots);
        free(fs);
        return ALIGNED_ERR_NOMEM;
    }

    if (snprintf(fs->path, sizeof(fs->path), "%s/%s.slab", dir, name) >= (int)sizeof(fs->path)) {
        free(fs->entries);
        free(fs->free_slots);
        free(fs);
        return ALIGNED_ERR_INVAL;
    }

    fs->fd = open(fs->path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fs->fd < 0) {
        free(fs->entries);
        free(fs->free_slots);
        free(fs);
        return ALIGNED_ERR_IO;
    }

    /*
     * Reserve the whole slab now.  The point of doing this up front is that a
     * run either has room for every frame it promised or fails before the
     * cameras start, rather than dying with the experiment half captured.
     */
#if defined(__APPLE__)
    fstore_t fst = { F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0,
                     (off_t)total, 0 };
    if (fcntl(fs->fd, F_PREALLOCATE, &fst) < 0) {
        fst.fst_flags = F_ALLOCATEALL;   /* contiguous was too much to ask */
        fcntl(fs->fd, F_PREALLOCATE, &fst);
    }
#endif
    if (ftruncate(fs->fd, (off_t)total) != 0) {
        close(fs->fd);
        unlink(fs->path);
        free(fs->entries);
        free(fs->free_slots);
        free(fs);
        return ALIGNED_ERR_NOSPACE;
    }

    *out = fs;
    return ALIGNED_OK;
}

void aligned_fstore_close(aligned_fstore *fs)
{
    if (!fs) {
        return;
    }
    if (fs->fd >= 0) {
        close(fs->fd);
    }
    free(fs->entries);
    free(fs->free_slots);
    free(fs);
}

static int fstore_grow_entries(aligned_fstore *fs)
{
    if (fs->nentries < fs->entries_cap) {
        return ALIGNED_OK;
    }
    size_t ncap = fs->entries_cap * 2;
    fentry *ne = realloc(fs->entries, ncap * sizeof(*ne));
    if (!ne) {
        return ALIGNED_ERR_NOMEM;
    }
    memset(ne + fs->entries_cap, 0, (ncap - fs->entries_cap) * sizeof(*ne));
    fs->entries     = ne;
    fs->entries_cap = ncap;
    return ALIGNED_OK;
}

int aligned_fstore_put(aligned_fstore *fs, const aligned_frame_meta *meta,
                       const void *data, size_t n, size_t *slot_out)
{
    if (!fs || !meta || !data) {
        return ALIGNED_ERR_INVAL;
    }
    if (n == 0 || n > fs->slot_bytes) {
        return ALIGNED_ERR_INVAL;
    }

    size_t slot;
    if (fs->nfree > 0) {
        slot = fs->free_slots[--fs->nfree];
    } else if (fs->slots_used < fs->capacity) {
        slot = fs->slots_used++;
    } else {
        return ALIGNED_ERR_NOSPACE;
    }

    int rc = fstore_grow_entries(fs);
    if (rc != ALIGNED_OK) {
        fs->free_slots[fs->nfree++] = slot;
        return rc;
    }

    off_t off = (off_t)slot * (off_t)fs->slot_bytes;
    const unsigned char *p = data;
    size_t written = 0;
    while (written < n) {
        ssize_t w = pwrite(fs->fd, p + written, n - written, off + (off_t)written);
        if (w > 0) {
            written += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            fs->free_slots[fs->nfree++] = slot;
            return ALIGNED_ERR_IO;
        }
    }

    fentry *e = &fs->entries[fs->nentries];
    e->meta  = *meta;
    e->slot  = slot;
    e->live  = 1;
    fs->nentries++;
    fs->nlive++;
    if (slot_out) {
        *slot_out = slot;
    }
    return ALIGNED_OK;
}

int aligned_fstore_drop(aligned_fstore *fs, size_t index)
{
    if (!fs || index >= fs->nentries) {
        return ALIGNED_ERR_INVAL;
    }
    fentry *e = &fs->entries[index];
    if (!e->live) {
        return ALIGNED_OK;
    }
    e->live = 0;
    fs->free_slots[fs->nfree++] = e->slot;
    fs->nlive--;
    return ALIGNED_OK;
}

int aligned_fstore_read(aligned_fstore *fs, size_t index, void *buf, size_t cap)
{
    if (!fs || !buf || index >= fs->nentries) {
        return ALIGNED_ERR_INVAL;
    }
    fentry *e = &fs->entries[index];
    if (!e->live) {
        return ALIGNED_ERR_NOTFOUND;
    }
    size_t n = e->meta.bytes;
    if (n > cap) {
        return ALIGNED_ERR_INVAL;
    }
    off_t off = (off_t)e->slot * (off_t)fs->slot_bytes;
    unsigned char *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fs->fd, p + got, n - got, off + (off_t)got);
        if (r > 0) {
            got += (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return ALIGNED_ERR_IO;
        }
    }
    return ALIGNED_OK;
}

size_t aligned_fstore_count(const aligned_fstore *fs)      { return fs ? fs->nlive : 0; }
size_t aligned_fstore_entry_count(const aligned_fstore *fs){ return fs ? fs->nentries : 0; }
size_t aligned_fstore_capacity(const aligned_fstore *fs)   { return fs ? fs->capacity : 0; }
size_t aligned_fstore_slot_bytes(const aligned_fstore *fs) { return fs ? fs->slot_bytes : 0; }

int aligned_fstore_meta(const aligned_fstore *fs, size_t index, aligned_frame_meta *out)
{
    if (!fs || !out || index >= fs->nentries) {
        return ALIGNED_ERR_INVAL;
    }
    if (!fs->entries[index].live) {
        return ALIGNED_ERR_NOTFOUND;
    }
    *out = fs->entries[index].meta;
    return ALIGNED_OK;
}

int aligned_fstore_slot(const aligned_fstore *fs, size_t index, size_t *slot_out)
{
    if (!fs || !slot_out || index >= fs->nentries) {
        return ALIGNED_ERR_INVAL;
    }
    if (!fs->entries[index].live) {
        return ALIGNED_ERR_NOTFOUND;
    }
    *slot_out = fs->entries[index].slot;
    return ALIGNED_OK;
}

typedef struct {
    aligned_ns ts;
    size_t     index;
} tl_item;

static int tl_cmp(const void *pa, const void *pb)
{
    const tl_item *a = pa, *b = pb;
    if (a->ts != b->ts) {
        return (a->ts > b->ts) - (a->ts < b->ts);
    }
    return (a->index > b->index) - (a->index < b->index);
}

int aligned_fstore_timeline(const aligned_fstore *fs, aligned_ns *ts,
                            size_t *index_of, size_t cap, size_t *n_out)
{
    if (!fs || !ts || !index_of || !n_out) {
        return ALIGNED_ERR_INVAL;
    }
    if (cap < fs->nlive) {
        return ALIGNED_ERR_INVAL;
    }

    tl_item *items = NULL;
    if (fs->nlive) {
        items = calloc(fs->nlive, sizeof(*items));
        if (!items) {
            return ALIGNED_ERR_NOMEM;
        }
    }
    size_t n = 0;
    for (size_t i = 0; i < fs->nentries; i++) {
        if (fs->entries[i].live) {
            items[n].ts    = fs->entries[i].meta.capture_ts;
            items[n].index = i;
            n++;
        }
    }
    qsort(items, n, sizeof(*items), tl_cmp);
    for (size_t i = 0; i < n; i++) {
        ts[i]       = items[i].ts;
        index_of[i] = items[i].index;
    }
    free(items);
    *n_out = n;
    return ALIGNED_OK;
}

/* Distance from t to the closest value in a sorted array. */
static aligned_ns nearest_distance(const aligned_ns *refs, size_t n, aligned_ns t)
{
    if (n == 0) {
        return (aligned_ns)INT64_MAX;
    }
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (refs[mid] < t) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    aligned_ns best = (aligned_ns)INT64_MAX;
    if (lo < n) {
        aligned_ns d = refs[lo] - t;
        if (d < best) best = d;
    }
    if (lo > 0) {
        aligned_ns d = t - refs[lo - 1];
        if (d < best) best = d;
    }
    return best;
}

int aligned_fstore_cull(aligned_fstore *fs, const aligned_ns *refs, size_t nrefs,
                        aligned_ns window, aligned_ns horizon, size_t *dropped_out)
{
    if (!fs || (nrefs && !refs) || window < 0) {
        return ALIGNED_ERR_INVAL;
    }
    size_t dropped = 0;
    for (size_t i = 0; i < fs->nentries; i++) {
        fentry *e = &fs->entries[i];
        if (!e->live) {
            continue;
        }
        /*
         * Only judge frames the local timeline has already passed.  A recent
         * MB frame may still be waiting for the MA frame that would partner
         * it; culling on incomplete evidence throws away real pairs.
         */
        if (e->meta.capture_ts > horizon) {
            continue;
        }
        if (nearest_distance(refs, nrefs, e->meta.capture_ts) > window) {
            e->live = 0;
            fs->free_slots[fs->nfree++] = e->slot;
            fs->nlive--;
            dropped++;
        }
    }
    if (dropped_out) {
        *dropped_out = dropped;
    }
    return ALIGNED_OK;
}

int aligned_fstore_set_capture_ts(aligned_fstore *fs, size_t index, aligned_ns ts)
{
    if (!fs || index >= fs->nentries) {
        return ALIGNED_ERR_INVAL;
    }
    fs->entries[index].meta.capture_ts = ts;
    return ALIGNED_OK;
}

int aligned_fstore_write_manifest(const aligned_fstore *fs, const char *path,
                                  const char *note)
{
    if (!fs || !path) {
        return ALIGNED_ERR_INVAL;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        return ALIGNED_ERR_IO;
    }
    fprintf(f, "# aligned-frames 1\n");
    if (note) {
        fprintf(f, "# note: %s\n", note);
    }
    fprintf(f, "# slab=%s slot_bytes=%zu capacity=%zu live=%zu\n",
            fs->path, fs->slot_bytes, fs->capacity, fs->nlive);
    fprintf(f, "index,slot,live,seq,capture_ns,arrival_ns,width,height,format,bytes\n");
    for (size_t i = 0; i < fs->nentries; i++) {
        const fentry *e = &fs->entries[i];
        fprintf(f, "%zu,%zu,%d,%llu,%lld,%lld,%u,%u,%s,%u\n",
                i, e->slot, e->live,
                (unsigned long long)e->meta.seq,
                (long long)e->meta.capture_ts,
                (long long)e->meta.arrival_ts,
                e->meta.width, e->meta.height,
                aligned_format_name(e->meta.format), e->meta.bytes);
    }
    int rc = (ferror(f) || fclose(f) != 0) ? ALIGNED_ERR_IO : ALIGNED_OK;
    return rc;
}

/* ------------------------------------------------------------ run writer */

struct aligned_run_writer {
    char dir[ALIGNED_PATH_MAX];
};

int aligned_run_writer_open(const char *root, aligned_run_writer **out)
{
    if (!root || !out) {
        return ALIGNED_ERR_INVAL;
    }
    aligned_run_writer *w = calloc(1, sizeof(*w));
    if (!w) {
        return ALIGNED_ERR_NOMEM;
    }

    /*
     * Name the run after wall-clock seconds and pid.  Wall clock so a human
     * can find it, pid so two conductors started in the same second on one
     * machine cannot collide.
     */
    long long secs = (long long)(aligned_wall_ns() / ALIGNED_S);
    if (snprintf(w->dir, sizeof(w->dir), "%s/run-%lld-%d", root, secs, (int)getpid())
        >= (int)sizeof(w->dir)) {
        free(w);
        return ALIGNED_ERR_INVAL;
    }
    int rc = mkdir_p(w->dir);
    if (rc != ALIGNED_OK) {
        free(w);
        return rc;
    }
    *out = w;
    return ALIGNED_OK;
}

const char *aligned_run_writer_dir(const aligned_run_writer *w)
{
    return w ? w->dir : NULL;
}

int aligned_run_writer_trial_dir(aligned_run_writer *w, uint32_t trial,
                                 char *out, size_t cap)
{
    if (!w || !out) {
        return ALIGNED_ERR_INVAL;
    }
    if (snprintf(out, cap, "%s/trial-%03u", w->dir, trial) >= (int)cap) {
        return ALIGNED_ERR_INVAL;
    }
    return mkdir_p(out);
}

int aligned_run_writer_drop_trial(aligned_run_writer *w, uint32_t trial)
{
    if (!w) {
        return ALIGNED_ERR_INVAL;
    }
    char dir[ALIGNED_PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s/trial-%03u", w->dir, trial) >= (int)sizeof(dir)) {
        return ALIGNED_ERR_INVAL;
    }
    return remove_tree(dir);
}

int aligned_run_writer_close(aligned_run_writer *w)
{
    free(w);
    return ALIGNED_OK;
}

int aligned_run_write_pairs(const char *trial_dir,
                            const aligned_match_result *m,
                            const aligned_fstore *ma, const size_t *ma_index_of,
                            const aligned_fstore *mb, const size_t *mb_index_of,
                            const aligned_ns *mb_raw_ts,
                            aligned_ns eps, aligned_ns tight)
{
    if (!trial_dir || !m || !ma || !mb || !ma_index_of || !mb_index_of) {
        return ALIGNED_ERR_INVAL;
    }
    char path[ALIGNED_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/pairs.csv", trial_dir) >= (int)sizeof(path)) {
        return ALIGNED_ERR_INVAL;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        return ALIGNED_ERR_IO;
    }

    aligned_frame_meta probe;
    uint32_t w = 0, h = 0, fmt = 0;
    if (m->npairs > 0 &&
        aligned_fstore_meta(ma, ma_index_of[m->pairs[0].ai], &probe) == ALIGNED_OK) {
        w = probe.width;
        h = probe.height;
        fmt = probe.format;
    }

    fprintf(f, "# aligned-pairs 1\n");
    fprintf(f, "# pairs=%zu tight=%zu eps_ns=%lld tight_ns=%lld\n",
            m->npairs, m->n_tight, (long long)eps, (long long)tight);
    fprintf(f, "# slot_bytes=%zu width=%u height=%u format=%s\n",
            aligned_fstore_slot_bytes(ma), w, h, aligned_format_name(fmt));
    fprintf(f, "# mean_abs_ns=%.1f max_abs_ns=%lld\n",
            m->mean_abs_ns, (long long)m->max_abs_ns);
    fprintf(f, "index,ma_slot,mb_slot,ma_seq,mb_seq,ma_capture_ns,"
               "mb_capture_ns_ma_domain,mb_capture_ns_raw,delta_ns,"
               "ma_arrival_ns,mb_arrival_ns,bytes,trial\n");

    int rc = ALIGNED_OK;
    for (size_t i = 0; i < m->npairs; i++) {
        aligned_frame_meta am, bm;
        size_t ai = ma_index_of[m->pairs[i].ai];
        size_t bi = mb_index_of[m->pairs[i].bi];
        if (aligned_fstore_meta(ma, ai, &am) != ALIGNED_OK ||
            aligned_fstore_meta(mb, bi, &bm) != ALIGNED_OK) {
            rc = ALIGNED_ERR_NOTFOUND;
            break;
        }
        /* Slots, not entry indices: the reader addresses the slab directly. */
        size_t a_slot = 0, b_slot = 0;
        if (aligned_fstore_slot(ma, ai, &a_slot) != ALIGNED_OK ||
            aligned_fstore_slot(mb, bi, &b_slot) != ALIGNED_OK) {
            rc = ALIGNED_ERR_NOTFOUND;
            break;
        }
        fprintf(f, "%zu,%zu,%zu,%llu,%llu,%lld,%lld,%lld,%lld,%lld,%lld,%u,%u\n",
                i, a_slot, b_slot,
                (unsigned long long)am.seq, (unsigned long long)bm.seq,
                (long long)am.capture_ts,
                (long long)m->pairs[i].tb,
                (long long)(mb_raw_ts ? mb_raw_ts[m->pairs[i].bi] : bm.capture_ts),
                (long long)m->pairs[i].delta_ns,
                (long long)am.arrival_ts, (long long)bm.arrival_ts,
                am.bytes, 0u);
    }

    if (ferror(f)) {
        rc = ALIGNED_ERR_IO;
    }
    if (fclose(f) != 0 && rc == ALIGNED_OK) {
        rc = ALIGNED_ERR_IO;
    }
    return rc;
}

/* ------------------------------------------------------------ run reader */

typedef struct {
    aligned_pair_info info;
    size_t            a_slot;
    size_t            b_slot;
} rrecord;

struct aligned_reader {
    int       fd_ma;
    int       fd_mb;
    size_t    slot_bytes;
    size_t    frame_bytes;
    rrecord  *recs;
    size_t    nrecs;
    void     *buf_a;
    void     *buf_b;
};

static int reader_slab_read(int fd, size_t slot, size_t slot_bytes,
                            void *buf, size_t n)
{
    off_t off = (off_t)slot * (off_t)slot_bytes;
    unsigned char *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, off + (off_t)got);
        if (r > 0) {
            got += (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return ALIGNED_ERR_IO;
        }
    }
    return ALIGNED_OK;
}

int aligned_reader_open(const char *trial_dir, aligned_reader **out)
{
    if (!trial_dir || !out) {
        return ALIGNED_ERR_INVAL;
    }

    char path[ALIGNED_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/pairs.csv", trial_dir) >= (int)sizeof(path)) {
        return ALIGNED_ERR_INVAL;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return ALIGNED_ERR_NOTFOUND;
    }

    aligned_reader *r = calloc(1, sizeof(*r));
    if (!r) {
        fclose(f);
        return ALIGNED_ERR_NOMEM;
    }
    r->fd_ma = r->fd_mb = -1;

    uint32_t width = 0, height = 0, format = 0;
    size_t cap = 64;
    r->recs = calloc(cap, sizeof(*r->recs));
    if (!r->recs) {
        fclose(f);
        free(r);
        return ALIGNED_ERR_NOMEM;
    }

    char line[512];
    int rc = ALIGNED_OK;
    int saw_schema = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#') {
            char fmtname[32];
            unsigned long long sb = 0;
            unsigned w = 0, h = 0;
            if (sscanf(line, "# slot_bytes=%llu width=%u height=%u format=%31s",
                       &sb, &w, &h, fmtname) == 4) {
                r->slot_bytes = (size_t)sb;
                width  = w;
                height = h;
                if (aligned_format_from_name(fmtname, &format) != ALIGNED_OK) {
                    format = 0;
                }
                saw_schema = 1;
            }
            continue;
        }
        if (line[0] == 'i') {   /* the column-name row */
            continue;
        }

        unsigned long long idx = 0, a_slot = 0, b_slot = 0, a_seq = 0, b_seq = 0;
        long long a_cap_ns = 0, b_cap_ns = 0, b_raw_ns = 0, delta = 0;
        long long a_arr = 0, b_arr = 0;
        unsigned bytes = 0;
        unsigned trial = 0;
        int n = sscanf(line,
                       "%llu,%llu,%llu,%llu,%llu,%lld,%lld,%lld,%lld,%lld,%lld,%u,%u",
                       &idx, &a_slot, &b_slot, &a_seq, &b_seq,
                       &a_cap_ns, &b_cap_ns, &b_raw_ns, &delta, &a_arr, &b_arr,
                       &bytes, &trial);
        /* 12 columns is the original layout, before pairs carried the trial
         * they came from; still readable, with trial left at 0. */
        if (n != 13 && n != 12) {
            rc = ALIGNED_ERR_PROTO;
            break;
        }

        if (r->nrecs == cap) {
            size_t ncap = cap * 2;
            rrecord *nr = realloc(r->recs, ncap * sizeof(*nr));
            if (!nr) {
                rc = ALIGNED_ERR_NOMEM;
                break;
            }
            memset(nr + cap, 0, (ncap - cap) * sizeof(*nr));
            r->recs = nr;
            cap = ncap;
        }

        rrecord *rec = &r->recs[r->nrecs];
        rec->a_slot = (size_t)a_slot;
        rec->b_slot = (size_t)b_slot;
        rec->info.index = r->nrecs;
        rec->info.a.seq        = a_seq;
        rec->info.a.capture_ts = a_cap_ns;
        rec->info.a.arrival_ts = a_arr;
        rec->info.a.width      = width;
        rec->info.a.height     = height;
        rec->info.a.format     = format;
        rec->info.a.bytes      = bytes;
        rec->info.b            = rec->info.a;
        rec->info.b.seq        = b_seq;
        rec->info.b.capture_ts = b_cap_ns;
        rec->info.b.arrival_ts = b_arr;
        rec->info.b_capture_ts_raw = b_raw_ns;
        rec->info.delta_ns     = delta;
        rec->info.trial        = trial;
        r->nrecs++;
    }
    if (ferror(f)) {
        rc = ALIGNED_ERR_IO;
    }
    fclose(f);

    if (rc == ALIGNED_OK && !saw_schema) {
        rc = ALIGNED_ERR_PROTO;
    }
    if (rc != ALIGNED_OK) {
        free(r->recs);
        free(r);
        return rc;
    }

    r->frame_bytes = aligned_format_frame_bytes(format, width, height);
    if (r->frame_bytes == 0 || r->frame_bytes > r->slot_bytes) {
        /* Variable-size or unknown format: fall back to the recorded size. */
        r->frame_bytes = r->nrecs ? r->recs[0].info.a.bytes : 0;
    }

    snprintf(path, sizeof(path), "%s/ma.slab", trial_dir);
    r->fd_ma = open(path, O_RDONLY);
    snprintf(path, sizeof(path), "%s/mb.slab", trial_dir);
    r->fd_mb = open(path, O_RDONLY);
    if (r->fd_ma < 0 || r->fd_mb < 0) {
        aligned_reader_close(r);
        return ALIGNED_ERR_NOTFOUND;
    }

    *out = r;
    return ALIGNED_OK;
}

void aligned_reader_close(aligned_reader *r)
{
    if (!r) {
        return;
    }
    if (r->fd_ma >= 0) close(r->fd_ma);
    if (r->fd_mb >= 0) close(r->fd_mb);
    free(r->recs);
    free(r->buf_a);
    free(r->buf_b);
    free(r);
}

size_t aligned_reader_count(const aligned_reader *r)
{
    return r ? r->nrecs : 0;
}

size_t aligned_reader_frame_bytes(const aligned_reader *r)
{
    return r ? r->frame_bytes : 0;
}

int aligned_reader_info(const aligned_reader *r, size_t i, aligned_pair_info *out)
{
    if (!r || !out) {
        return ALIGNED_ERR_INVAL;
    }
    if (i >= r->nrecs) {
        return ALIGNED_ERR_NOTFOUND;
    }
    *out = r->recs[i].info;
    return ALIGNED_OK;
}

int aligned_reader_load(aligned_reader *r, size_t i,
                        void *a_buf, size_t a_cap, void *b_buf, size_t b_cap)
{
    if (!r || !a_buf || !b_buf) {
        return ALIGNED_ERR_INVAL;
    }
    if (i >= r->nrecs) {
        return ALIGNED_ERR_NOTFOUND;
    }
    const rrecord *rec = &r->recs[i];
    size_t na = rec->info.a.bytes ? rec->info.a.bytes : r->frame_bytes;
    size_t nb = rec->info.b.bytes ? rec->info.b.bytes : r->frame_bytes;
    if (na > a_cap || nb > b_cap) {
        return ALIGNED_ERR_INVAL;
    }
    int rc = reader_slab_read(r->fd_ma, rec->a_slot, r->slot_bytes, a_buf, na);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    return reader_slab_read(r->fd_mb, rec->b_slot, r->slot_bytes, b_buf, nb);
}

int aligned_reader_foreach(aligned_reader *r, aligned_pair_fn fn, void *user)
{
    if (!r || !fn) {
        return ALIGNED_ERR_INVAL;
    }
    if (r->frame_bytes == 0) {
        return ALIGNED_ERR_UNSUPPORTED;
    }
    if (!r->buf_a) {
        r->buf_a = malloc(r->frame_bytes);
        r->buf_b = malloc(r->frame_bytes);
        if (!r->buf_a || !r->buf_b) {
            return ALIGNED_ERR_NOMEM;
        }
    }
    for (size_t i = 0; i < r->nrecs; i++) {
        int rc = aligned_reader_load(r, i, r->buf_a, r->frame_bytes,
                                     r->buf_b, r->frame_bytes);
        if (rc != ALIGNED_OK) {
            return rc;
        }
        int stop = fn(&r->recs[i].info, r->buf_a, r->buf_b, r->frame_bytes, user);
        if (stop) {
            return stop;
        }
    }
    return ALIGNED_OK;
}

/* ------------------------------------------------------------ aggregate */

typedef struct {
    size_t     ma_index;     /* entry index in the aggregate's own stores */
    size_t     mb_index;
    aligned_ns a_ts;         /* MA capture instant; the sort key */
    aligned_ns b_raw;
    int64_t    delta;
    uint32_t   trial;
} agg_rec;

struct aligned_aggregate {
    aligned_fstore *ma;
    aligned_fstore *mb;
    agg_rec        *recs;
    size_t          n;
    size_t          capacity;
    char            dir[ALIGNED_PATH_MAX];
};

int aligned_aggregate_open(const char *dir, size_t slot_bytes, size_t capacity,
                           aligned_aggregate **out)
{
    if (!dir || !out || slot_bytes == 0 || capacity == 0) {
        return ALIGNED_ERR_INVAL;
    }
    aligned_aggregate *ag = calloc(1, sizeof(*ag));
    if (!ag) {
        return ALIGNED_ERR_NOMEM;
    }
    ag->capacity = capacity;
    ag->recs = calloc(capacity, sizeof(*ag->recs));
    if (!ag->recs) {
        free(ag);
        return ALIGNED_ERR_NOMEM;
    }
    snprintf(ag->dir, sizeof(ag->dir), "%s", dir);

    int rc = aligned_fstore_create(dir, "ma", slot_bytes, capacity, &ag->ma);
    if (rc == ALIGNED_OK) {
        rc = aligned_fstore_create(dir, "mb", slot_bytes, capacity, &ag->mb);
    }
    if (rc != ALIGNED_OK) {
        aligned_fstore_close(ag->ma);
        free(ag->recs);
        free(ag);
        return rc;
    }
    *out = ag;
    return ALIGNED_OK;
}

static size_t agg_worst_index(const aligned_aggregate *ag)
{
    size_t worst = 0;
    int64_t worst_abs = -1;
    for (size_t i = 0; i < ag->n; i++) {
        int64_t d = ag->recs[i].delta < 0 ? -ag->recs[i].delta : ag->recs[i].delta;
        if (d > worst_abs) {
            worst_abs = d;
            worst = i;
        }
    }
    return worst;
}

int64_t aligned_aggregate_worst(const aligned_aggregate *ag)
{
    if (!ag || ag->n < ag->capacity) {
        return INT64_MAX;   /* still room; nothing has to be displaced */
    }
    size_t w = agg_worst_index(ag);
    int64_t d = ag->recs[w].delta;
    return d < 0 ? -d : d;
}

int aligned_aggregate_add(aligned_aggregate *ag, uint32_t trial,
                          const aligned_frame_meta *a, const void *a_data,
                          const aligned_frame_meta *b, const void *b_data,
                          aligned_ns b_raw_ts, int64_t delta_ns,
                          int *accepted)
{
    if (!ag || !a || !b || !a_data || !b_data) {
        return ALIGNED_ERR_INVAL;
    }
    if (accepted) {
        *accepted = 0;
    }

    int64_t mine = delta_ns < 0 ? -delta_ns : delta_ns;

    if (ag->n == ag->capacity) {
        size_t w = agg_worst_index(ag);
        int64_t worst = ag->recs[w].delta < 0 ? -ag->recs[w].delta : ag->recs[w].delta;
        if (mine >= worst) {
            return ALIGNED_OK;   /* not an improvement; decline politely */
        }
        /*
         * Displace the worst.  Dropping returns both slots to the free list,
         * so the put() calls below reuse them and the slab never grows past
         * the capacity that was reserved at open time.
         */
        aligned_fstore_drop(ag->ma, ag->recs[w].ma_index);
        aligned_fstore_drop(ag->mb, ag->recs[w].mb_index);
        ag->recs[w] = ag->recs[ag->n - 1];
        ag->n--;
    }

    size_t before_ma = 0, before_mb = 0;
    int rc = aligned_fstore_put(ag->ma, a, a_data, a->bytes, &before_ma);
    if (rc != ALIGNED_OK) {
        return rc;
    }
    rc = aligned_fstore_put(ag->mb, b, b_data, b->bytes, &before_mb);
    if (rc != ALIGNED_OK) {
        return rc;
    }

    /* put() appends, so the new entry is the last one in each store. */
    agg_rec *r = &ag->recs[ag->n++];
    r->ma_index = aligned_fstore_entry_count(ag->ma) - 1;
    r->mb_index = aligned_fstore_entry_count(ag->mb) - 1;
    r->a_ts     = a->capture_ts;
    r->b_raw    = b_raw_ts;
    r->delta    = delta_ns;
    r->trial    = trial;

    if (accepted) {
        *accepted = 1;
    }
    return ALIGNED_OK;
}

size_t aligned_aggregate_count(const aligned_aggregate *ag)
{
    return ag ? ag->n : 0;
}

uint32_t aligned_aggregate_tight_count(const aligned_aggregate *ag, aligned_ns tight)
{
    if (!ag || tight <= 0) {
        return 0;
    }
    uint32_t n = 0;
    for (size_t i = 0; i < ag->n; i++) {
        int64_t d = ag->recs[i].delta < 0 ? -ag->recs[i].delta : ag->recs[i].delta;
        if (d <= (int64_t)tight) {
            n++;
        }
    }
    return n;
}

void aligned_aggregate_stats(const aligned_aggregate *ag,
                             double *mean_abs_ns, int64_t *max_abs_ns)
{
    double total = 0;
    int64_t maxa = 0;
    if (ag) {
        for (size_t i = 0; i < ag->n; i++) {
            int64_t d = ag->recs[i].delta < 0 ? -ag->recs[i].delta : ag->recs[i].delta;
            total += (double)d;
            if (d > maxa) {
                maxa = d;
            }
        }
    }
    if (mean_abs_ns) {
        *mean_abs_ns = (ag && ag->n) ? total / (double)ag->n : 0.0;
    }
    if (max_abs_ns) {
        *max_abs_ns = maxa;
    }
}

/*
 * The MA capture instant is kept in the record rather than looked up, so this
 * is a plain qsort comparator.  qsort_r would need a context pointer, and its
 * argument order differs between BSD and glibc -- not something to inflict on
 * a library that claims to be portable.
 */
static int agg_rec_by_time(const void *pa, const void *pb)
{
    const agg_rec *a = pa, *b = pb;
    if (a->a_ts != b->a_ts) {
        return (a->a_ts > b->a_ts) - (a->a_ts < b->a_ts);
    }
    return (a->delta > b->delta) - (a->delta < b->delta);
}

int aligned_aggregate_finish(aligned_aggregate *ag, aligned_ns eps, aligned_ns tight)
{
    if (!ag) {
        return ALIGNED_ERR_INVAL;
    }

    /* Chronological order, so a consumer walking the pairs sees time move
     * forward even though they were collected across separate trials. */
    qsort(ag->recs, ag->n, sizeof(*ag->recs), agg_rec_by_time);

    char path[ALIGNED_PATH_MAX];
    snprintf(path, sizeof(path), "%s/pairs.csv", ag->dir);
    FILE *f = fopen(path, "w");
    if (!f) {
        return ALIGNED_ERR_IO;
    }

    size_t n_tight = 0;
    int64_t total = 0, maxa = 0;
    for (size_t i = 0; i < ag->n; i++) {
        int64_t d = ag->recs[i].delta < 0 ? -ag->recs[i].delta : ag->recs[i].delta;
        total += d;
        if (d > maxa) {
            maxa = d;
        }
        if (tight > 0 && d <= tight) {
            n_tight++;
        }
    }

    aligned_frame_meta probe;
    uint32_t w = 0, h = 0, fmt = 0;
    if (ag->n && aligned_fstore_meta(ag->ma, ag->recs[0].ma_index, &probe) == ALIGNED_OK) {
        w = probe.width;
        h = probe.height;
        fmt = probe.format;
    }

    fprintf(f, "# aligned-pairs 1\n");
    fprintf(f, "# aggregate of the best pairs across every trial in this run\n");
    fprintf(f, "# pairs=%zu tight=%zu eps_ns=%lld tight_ns=%lld\n",
            ag->n, n_tight, (long long)eps, (long long)tight);
    fprintf(f, "# slot_bytes=%zu width=%u height=%u format=%s\n",
            aligned_fstore_slot_bytes(ag->ma), w, h, aligned_format_name(fmt));
    fprintf(f, "# mean_abs_ns=%.1f max_abs_ns=%lld\n",
            ag->n ? (double)total / (double)ag->n : 0.0, (long long)maxa);
    fprintf(f, "index,ma_slot,mb_slot,ma_seq,mb_seq,ma_capture_ns,"
               "mb_capture_ns_ma_domain,mb_capture_ns_raw,delta_ns,"
               "ma_arrival_ns,mb_arrival_ns,bytes,trial\n");

    int rc = ALIGNED_OK;
    for (size_t i = 0; i < ag->n; i++) {
        const agg_rec *r = &ag->recs[i];
        aligned_frame_meta am, bm;
        size_t a_slot = 0, b_slot = 0;
        if (aligned_fstore_meta(ag->ma, r->ma_index, &am) != ALIGNED_OK ||
            aligned_fstore_meta(ag->mb, r->mb_index, &bm) != ALIGNED_OK ||
            aligned_fstore_slot(ag->ma, r->ma_index, &a_slot) != ALIGNED_OK ||
            aligned_fstore_slot(ag->mb, r->mb_index, &b_slot) != ALIGNED_OK) {
            rc = ALIGNED_ERR_NOTFOUND;
            break;
        }
        fprintf(f, "%zu,%zu,%zu,%llu,%llu,%lld,%lld,%lld,%lld,%lld,%lld,%u,%u\n",
                i, a_slot, b_slot,
                (unsigned long long)am.seq, (unsigned long long)bm.seq,
                (long long)am.capture_ts, (long long)bm.capture_ts,
                (long long)r->b_raw, (long long)r->delta,
                (long long)am.arrival_ts, (long long)bm.arrival_ts,
                am.bytes, r->trial);
    }
    if (ferror(f)) {
        rc = ALIGNED_ERR_IO;
    }
    if (fclose(f) != 0 && rc == ALIGNED_OK) {
        rc = ALIGNED_ERR_IO;
    }

    snprintf(path, sizeof(path), "%s/frames_ma.csv", ag->dir);
    aligned_fstore_write_manifest(ag->ma, path, "aggregate; MA's own clock");
    snprintf(path, sizeof(path), "%s/frames_mb.csv", ag->dir);
    aligned_fstore_write_manifest(ag->mb, path,
        "aggregate; capture_ns mapped into MA's clock domain");
    return rc;
}

void aligned_aggregate_close(aligned_aggregate *ag)
{
    if (!ag) {
        return;
    }
    aligned_fstore_close(ag->ma);
    aligned_fstore_close(ag->mb);
    free(ag->recs);
    free(ag);
}
