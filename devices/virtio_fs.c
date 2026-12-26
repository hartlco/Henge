/* virtio-fs: the shared folder as a file system the Mac reads directly (see virtio_fs.h).

   The Mac knows files by node IDs this side hands out (LOOKUP, CREATE, MKDIR, SYMLINK, LINK) and gives them back by
   count (FORGET). A node is its parent's node and its name, so a folder renamed or moved keeps everything under it
   reachable. The same file (device and inode) found again under another name gets the same node, which then follows
   that name: a rename done on the device side is picked up at the Mac's next lookup. Open files and folders are
   handles. The guest's names are single path components, and every path this side builds refuses symbolic links on
   the way (O_NOFOLLOW_ANY and the like), so nothing the guest writes into the folder leads outside it: the guest sees
   its links as links and follows them in its own file system.

   Apple's driver (24G90: AppleVirtIOFS_FuseOps) sends INIT, DESTROY, STATFS, LOOKUP, FORGET, GETATTR, SETATTR, the
   xattr calls, CREATE, UNLINK, MKDIR, RMDIR, OPEN, RELEASE, READ, WRITE, OPENDIR, RELEASEDIR, READDIR, FSYNC,
   FSYNCDIR, LSEEK, READLINK, RENAME, SYMLINK and LINK, in Linux's layouts (fuse_attr of 88 bytes, fuse_init_in of
   64). HV_FS_LOG=1 logs each request. */
#define _DARWIN_C_SOURCE
#include "virtio_fs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

/* ---- FUSE (Linux include/uapi/linux/fuse.h) ---- */

enum {
    OP_LOOKUP = 1, OP_FORGET = 2, OP_GETATTR = 3, OP_SETATTR = 4, OP_READLINK = 5, OP_SYMLINK = 6, OP_MKNOD = 8,
    OP_MKDIR = 9, OP_UNLINK = 10, OP_RMDIR = 11, OP_RENAME = 12, OP_LINK = 13, OP_OPEN = 14, OP_READ = 15,
    OP_WRITE = 16, OP_STATFS = 17, OP_RELEASE = 18, OP_FSYNC = 20, OP_SETXATTR = 21, OP_GETXATTR = 22,
    OP_LISTXATTR = 23, OP_REMOVEXATTR = 24, OP_FLUSH = 25, OP_INIT = 26, OP_OPENDIR = 27, OP_READDIR = 28,
    OP_RELEASEDIR = 29, OP_FSYNCDIR = 30, OP_ACCESS = 34, OP_CREATE = 35, OP_INTERRUPT = 36, OP_DESTROY = 38,
    OP_BATCH_FORGET = 42, OP_RENAME2 = 45, OP_LSEEK = 46,
};

#define ROOT_ID 1ull
#define FATTR_MODE (1u << 0)
#define FATTR_UID (1u << 1)
#define FATTR_GID (1u << 2)
#define FATTR_SIZE (1u << 3)
#define FATTR_ATIME (1u << 4)
#define FATTR_MTIME (1u << 5)
#define FATTR_FH (1u << 6)
#define FATTR_ATIME_NOW (1u << 7)
#define FATTR_MTIME_NOW (1u << 8)
#define GETATTR_FH 1u
/* fuse_init flags offered back when the guest asks for them. */
#define INIT_ASYNC_READ (1u << 0)
#define INIT_BIG_WRITES (1u << 5)
#define INIT_PARALLEL_DIROPS (1u << 18)
#define INIT_MAX_PAGES (1u << 22)
#define INIT_SETXATTR_EXT (1u << 29)
#define MAX_WRITE (1u << 20)
#define MAX_PAGES 256

/* Linux's numbers for what the guest sends and gets back. */
#define L_O_ACCMODE 03
#define L_O_CREAT 0100
#define L_O_EXCL 0200
#define L_O_TRUNC 01000
#define L_XATTR_CREATE 1
#define L_XATTR_REPLACE 2
#define L_SEEK_DATA 3
#define L_SEEK_HOLE 4

typedef struct { uint32_t len, opcode; uint64_t unique, nodeid; uint32_t uid, gid, pid; uint16_t total_extlen, padding; } InHeader;
typedef struct { uint32_t len; int32_t error; uint64_t unique; } OutHeader;
typedef struct {
    uint64_t ino, size, blocks, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, flags;
} Attr;
typedef struct { uint64_t nodeid, generation, entry_valid, attr_valid; uint32_t entry_valid_nsec, attr_valid_nsec; Attr attr; } EntryOut;
typedef struct { uint64_t attr_valid; uint32_t attr_valid_nsec, dummy; Attr attr; } AttrOut;
typedef struct { uint64_t fh; uint32_t open_flags; int32_t backing_id; } OpenOut;
typedef struct { uint64_t fh, offset; uint32_t size, flags; uint64_t lock_owner; uint32_t flags2, padding; } ReadIn; /* also write_in */
typedef struct {
    uint32_t valid, padding;
    uint64_t fh, size, lock_owner, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
} SetattrIn;
typedef struct { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, padding, spare[6]; } StatfsOut;
typedef struct {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment;
    uint32_t flags2, max_stack_depth, unused[6];
} InitOut;
typedef struct { uint64_t ino, off; uint32_t namelen, type; } Dirent;

_Static_assert(sizeof(InHeader) == 40, "fuse_in_header");
_Static_assert(sizeof(OutHeader) == 16, "fuse_out_header");
_Static_assert(sizeof(Attr) == 88, "fuse_attr");
_Static_assert(sizeof(EntryOut) == 128, "fuse_entry_out");
_Static_assert(sizeof(AttrOut) == 104, "fuse_attr_out");
_Static_assert(sizeof(OpenOut) == 16, "fuse_open_out");
_Static_assert(sizeof(ReadIn) == 40, "fuse_read_in");
_Static_assert(sizeof(SetattrIn) == 88, "fuse_setattr_in");
_Static_assert(offsetof(SetattrIn, padding) == 4 && offsetof(SetattrIn, unused4) == 72 &&
               offsetof(SetattrIn, unused5) == 84, "Mac creation time in reserved SETATTR words");
_Static_assert(sizeof(StatfsOut) == 80, "fuse_kstatfs");
_Static_assert(sizeof(InitOut) == 64, "fuse_init_out");
_Static_assert(sizeof(Dirent) == 24, "fuse_dirent");

/* This host's errno as Linux numbers it (the guest's driver turns those into its own). */
static int32_t lerr(int e) {
    switch (e) {
    case 0: return 0;
    case EAGAIN: return -11;
    case EDEADLK: return -35;
    case ENAMETOOLONG: return -36;
    case ENOLCK: return -37;
    case ENOSYS: return -38;
    case ENOTEMPTY: return -39;
    case ELOOP: return -40;
    case ENOATTR: return -61; /* ENODATA */
    case EOVERFLOW: return -75;
    case EILSEQ: return -84;
    case ENOTSUP: case EOPNOTSUPP: return -95;
    case ETIMEDOUT: return -110;
    case ESTALE: return -116;
    case EDQUOT: return -122;
    case ECANCELED: return -125;
    default: return e > 0 && e <= 34 ? -e : -5; /* EPERM..ERANGE are the same; anything else is EIO */
    }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ---- the folder's nodes and handles ---- */

typedef struct Node {
    uint64_t id, parent, nlookup;
    uint64_t dev, ino;
    uint64_t guest_ino;
    struct timespec birth;
    uint32_t kids;           /* nodes that have this one as their parent: it stays while they do */
    uint32_t extra;          /* an added folder's serial: this node is that folder, at the top of the share */
    char *name;              /* in the parent; NULL for the root */
    struct Node *hash_next;  /* by (dev, ino) */
} Node;

typedef struct DirList {
    uint32_t n;
    struct { uint64_t ino, dev; uint32_t type, name; } *e; /* name: where it starts in names */
    char *names;
} DirList;

typedef struct Handle {
    uint64_t node;
    int fd;                  /* -1: opened again by name when used (after a restore) */
    int flags;               /* this host's open flags */
    int dir;
    DirList *list;           /* a folder's entries, read when a listing starts (under mu: workers swap it) */
    uint32_t refs;           /* the table's, and each request using it (under mu): a RELEASE can't free it mid-read */
} Handle;

#define TOPS 64

struct HvVfsTable {
    pthread_mutex_t mu;
    int root;
    uint64_t root_dev;
    int linux_guest; /* one mapped user, only Shared, no Mac-specific bookmarks */
    struct { uint32_t serial; uint64_t node; } tops[TOPS]; /* the node standing for each added folder */
    uint32_t minor, init_flags;
    Node **nodes;            /* by id; ids are never reused */
    uint64_t next_id, cap;
    Node **hash;             /* by (dev, ino) */
    uint64_t buckets, live;
    Handle **handles;        /* fh = index + 1 */
    uint64_t nhandles;
    int log;
    int nocache; /* HV_FS_CACHE=0: files' reads and writes skip the host's cache (F_NOCACHE) */
    _Atomic uint64_t reqs, bytes_read, bytes_written, errors;
};

static uint64_t hash_of(uint64_t dev, uint64_t ino) {
    uint64_t h = (dev * 0x9e3779b97f4a7c15ull) ^ (ino * 0xc2b2ae3d27d4eb4full);
    return h ^ (h >> 29);
}

static void hash_add(struct HvVfsTable *t, Node *n) {
    if (t->live + 1 > t->buckets) {
        uint64_t nb = t->buckets ? t->buckets * 2 : 1024;
        Node **h = calloc(nb, sizeof *h);
        if (h) {
            for (uint64_t i = 0; i < t->buckets; i++)
                for (Node *x = t->hash[i], *next; x; x = next) {
                    next = x->hash_next;
                    uint64_t b = hash_of(x->dev, x->ino) & (nb - 1);
                    x->hash_next = h[b];
                    h[b] = x;
                }
            free(t->hash);
            t->hash = h;
            t->buckets = nb;
        }
    }
    uint64_t b = hash_of(n->dev, n->ino) & (t->buckets - 1);
    n->hash_next = t->hash[b];
    t->hash[b] = n;
    t->live++;
}

static void hash_del(struct HvVfsTable *t, Node *n) {
    if (!t->buckets) return;
    for (Node **p = &t->hash[hash_of(n->dev, n->ino) & (t->buckets - 1)]; *p; p = &(*p)->hash_next)
        if (*p == n) {
            *p = n->hash_next;
            t->live--;
            return;
        }
}

static Node *hash_find(struct HvVfsTable *t, uint64_t dev, uint64_t ino) {
    if (!t->buckets) return NULL;
    for (Node *n = t->hash[hash_of(dev, ino) & (t->buckets - 1)]; n; n = n->hash_next)
        if (n->dev == dev && n->ino == ino) return n;
    return NULL;
}

static Node *node_get(struct HvVfsTable *t, uint64_t id) { return id && id < t->next_id && id < t->cap ? t->nodes[id] : NULL; }

int hv_virtio_fs_file_open(HvVirtioFs *f, uint64_t dev, uint64_t ino) {
    if (!f || !f->t) return -1;
    struct HvVfsTable *t = f->t;
    int found = 0;
    pthread_mutex_lock(&t->mu);
    for (uint64_t i = 0; i < t->nhandles; i++) {
        Handle *h = t->handles[i];
        if (!h || h->dir) continue;
        /* Even a read handle may be used for writeback. Identify the inode
           so a temporary file renamed to its final name stays pending. */
        Node *node = node_get(t, h->node);
        if (node && node->dev == dev && node->ino == ino) { found = 1; break; }
    }
    pthread_mutex_unlock(&t->mu);
    return found;
}

static int node_put(struct HvVfsTable *t, Node *n) {
    if (n->id >= t->cap) {
        uint64_t cap = t->cap ? t->cap * 2 : 4096;
        while (cap <= n->id) cap *= 2;
        Node **a = realloc(t->nodes, cap * sizeof *a);
        if (!a) return -1;
        memset(a + t->cap, 0, (cap - t->cap) * sizeof *a);
        t->nodes = a, t->cap = cap;
    }
    t->nodes[n->id] = n;
    if (n->id >= t->next_id) t->next_id = n->id + 1;
    return 0;
}

/* A node the guest no longer holds, with nothing under it, goes, and so may its parent then. */
static void node_release(struct HvVfsTable *t, Node *n) {
    while (n && n->id != ROOT_ID && !n->nlookup && !n->kids) {
        Node *p = node_get(t, n->parent);
        hash_del(t, n);
        if (n->extra)
            for (int i = 0; i < TOPS; i++)
                if (t->tops[i].node == n->id) t->tops[i].serial = 0, t->tops[i].node = 0;
        t->nodes[n->id] = NULL;
        free(n->name);
        free(n);
        if (p) p->kids--;
        n = p;
    }
}

static int is_ancestor(struct HvVfsTable *t, uint64_t a, uint64_t of) {
    for (int depth = 0; of && depth < 4096; depth++) {
        if (of == a) return 1;
        Node *n = node_get(t, of);
        if (!n || n->id == ROOT_ID) return 0;
        of = n->parent;
    }
    return 1;
}

/* Under mu: n is now found at (parent, name). Not if that would put it inside itself. */
static void node_move(struct HvVfsTable *t, Node *n, uint64_t parent, const char *name) {
    Node *p = node_get(t, parent);
    if (!p || n->id == ROOT_ID || (n->parent == parent && !strcmp(n->name, name)) || is_ancestor(t, n->id, parent)) return;
    char *nm = strdup(name);
    if (!nm) return;
    free(n->name);
    n->name = nm;
    if (n->parent != parent) {
        Node *old = node_get(t, n->parent);
        p->kids++;
        n->parent = parent;
        if (old) old->kids--, node_release(t, old);
    }
}

/* The node for (parent, name) with these attributes, counted as one more lookup. Under mu. */
static Node *node_intern(struct HvVfsTable *t, uint64_t parent, const char *name, const struct stat *st) {
    Node *n = hash_find(t, (uint64_t)st->st_dev, st->st_ino);
    Node *p = node_get(t, parent);
    if (!p) return NULL;
    if (n) {
        node_move(t, n, parent, name);
        n->nlookup++;
        return n;
    }
    n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->name = strdup(name);
    n->id = t->next_id;
    n->parent = parent, n->nlookup = 1, n->dev = (uint64_t)st->st_dev, n->ino = st->st_ino;
    if (!n->name || node_put(t, n)) {
        free(n->name);
        free(n);
        return NULL;
    }
    hash_add(t, n);
    p->kids++;
    return n;
}

/* ---- folders added beside the shared folder ----
   Folders picked on the device (an SD card, a drive, another app's folder) appear at the top of the share as folders
   of their own, by name, and can come and go while the Mac runs. One machine runs at a time, so the list is the
   process's. Each gets a serial number, which the node standing for it keeps: a folder taken away or replaced leaves
   its nodes gone (ENOENT) rather than pointing somewhere else. */

#define MAX_EXTRA 16
#define EXTRA_GONE UINT32_MAX /* a restored node for a folder that isn't added now */

typedef struct Extra {
    uint32_t serial;
    int fd;
    uint64_t dev, ino;
    char name[NAME_MAX + 1], path[PATH_MAX];
} Extra;

static pthread_mutex_t extra_mu = PTHREAD_MUTEX_INITIALIZER;
static Extra extras[MAX_EXTRA];
static int nextras;
static uint32_t extra_serial;

static int extra_by_name(const char *name) { /* under extra_mu */
    for (int i = 0; i < nextras; i++)
        if (!strcmp(extras[i].name, name)) return i;
    return -1;
}

static int extra_by_serial(uint32_t serial) { /* under extra_mu */
    for (int i = 0; i < nextras; i++)
        if (extras[i].serial == serial) return i;
    return -1;
}

static uint32_t extra_named(const char *name) {
    pthread_mutex_lock(&extra_mu);
    int i = extra_by_name(name);
    uint32_t serial = i >= 0 ? extras[i].serial : 0;
    pthread_mutex_unlock(&extra_mu);
    return serial;
}

/* A name at the top of the share that an added folder has: the Mac can't make, remove or rename it there. */
static int reserved(struct HvVfsTable *t, uint64_t parent, const char *name) {
    return !t->linux_guest && parent == ROOT_ID && extra_named(name);
}

/* Where a node is: the folder to start from and the path from there ("." for that folder itself). The start is the
   shared folder's own descriptor, or a copy of an added folder's, so taking a folder away while a request uses it is
   safe (close_base either way). 0, or -errno. */
static int where(struct HvVfsTable *t, uint64_t id, int *base, char *out, size_t cap) {
    const char *parts[256];
    int n = 0, r = 0;
    uint32_t extra = 0;
    *base = -1;
    pthread_mutex_lock(&t->mu);
    while (id != ROOT_ID) {
        Node *x = node_get(t, id);
        if (!x) {
            r = -ESTALE;
            break;
        }
        if (x->extra) {
            extra = x->extra;
            break;
        }
        if (n == 256) {
            r = -ENAMETOOLONG;
            break;
        }
        parts[n++] = x->name;
        id = x->parent;
    }
    if (!r && !n) r = snprintf(out, cap, ".") < (int)cap ? 0 : -ENAMETOOLONG;
    size_t len = 0;
    for (int i = n - 1; !r && i >= 0; i--) {
        size_t k = strlen(parts[i]);
        if (len + k + 2 > cap) {
            r = -ENAMETOOLONG;
            break;
        }
        memcpy(out + len, parts[i], k);
        len += k;
        out[len++] = i ? '/' : 0;
    }
    if (!r) *base = t->root;
    if (!r && extra) {
        pthread_mutex_lock(&extra_mu);
        int i = extra_by_serial(extra);
        *base = i >= 0 ? fcntl(extras[i].fd, F_DUPFD_CLOEXEC, 0) : -1;
        if (*base < 0) r = i >= 0 ? -errno : -ENOENT; /* taken away: gone, as a file deleted on the iPad is */
        pthread_mutex_unlock(&extra_mu);
    }
    pthread_mutex_unlock(&t->mu);
    return r;
}

static void close_base(struct HvVfsTable *t, int base) {
    if (base >= 0 && base != t->root) close(base);
}

/* A folder node opened for calls relative to it (the folder itself is not closed: see close_dir). -errno on failure. */
static int open_dir(struct HvVfsTable *t, uint64_t id) {
    if (id == ROOT_ID) return t->root;
    char path[PATH_MAX];
    int base, r = where(t, id, &base, path, sizeof path);
    if (r) return r;
    int fd = openat(base, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
    r = fd < 0 ? -errno : fd;
    close_base(t, base);
    return r;
}

static void close_dir(struct HvVfsTable *t, int fd) {
    if (fd >= 0 && fd != t->root) close(fd);
}

/* A name the guest gave: one path component. */
static int bad_name(const char *s) {
    return !*s || strchr(s, '/') || !strcmp(s, ".") || !strcmp(s, "..");
}

static int stat_node(struct HvVfsTable *t, uint64_t id, struct stat *st) {
    if (id == ROOT_ID) return fstat(t->root, st) ? -errno : 0;
    char path[PATH_MAX];
    int base, r = where(t, id, &base, path, sizeof path);
    if (r) return r;
    r = fstatat(base, path, st, AT_SYMLINK_NOFOLLOW_ANY) ? -errno : 0;
    close_base(t, base);
    return r;
}

/* The inode number the Mac sees. The Mac takes the whole share as one volume, and a folder added from another volume
   can have the same numbers as files in the shared folder, so those carry a mark of their volume in the top bits. */
static uint64_t guest_ino(struct HvVfsTable *t, uint64_t dev, uint64_t ino) {
    if (dev == t->root_dev) return ino;
    uint64_t h = (dev + 1) * 0x9e3779b97f4a7c15ull;
    return ino ^ ((h >> 48 | 1) << 48);
}

/* FUSE 7.36 has only atime, mtime and ctime (inode change, not creation).
   Keep birthtime from the same stat as the driver's cached fuse_attr. No
   path lookup or file access on the CPU thread. Node IDs aren't reused.
   Like the timestamps in the reply this is refreshed by GETATTR, including
   after a restore. The source filesystem is authoritative. */
static int shared_birthtime(struct HvVfsTable *t, uint64_t id, uint64_t ino, uint64_t stamp[2]) {
    pthread_mutex_lock(&t->mu);
    Node *n = node_get(t, id);
    int found = n && n->guest_ino == ino && (n->birth.tv_sec || n->birth.tv_nsec);
    if (found) {
        stamp[0] = n->birth.tv_sec;
        stamp[1] = n->birth.tv_nsec;
    }
    pthread_mutex_unlock(&t->mu);
    return found;
}

static void fill_attr(struct HvVfsTable *t, uint64_t id, Attr *a, const struct stat *st) {
    memset(a, 0, sizeof *a);
    a->ino = guest_ino(t, (uint64_t)st->st_dev, st->st_ino);
    a->size = (uint64_t)st->st_size;
    a->blocks = (uint64_t)st->st_blocks;
    a->atime = (uint64_t)st->st_atimespec.tv_sec, a->atimensec = (uint32_t)st->st_atimespec.tv_nsec;
    a->mtime = (uint64_t)st->st_mtimespec.tv_sec, a->mtimensec = (uint32_t)st->st_mtimespec.tv_nsec;
    a->ctime = (uint64_t)st->st_ctimespec.tv_sec, a->ctimensec = (uint32_t)st->st_ctimespec.tv_nsec;
    a->mode = st->st_mode;
    a->nlink = st->st_nlink;
    a->uid = t->linux_guest ? 1000 : st->st_uid;
    a->gid = t->linux_guest ? 1000 : st->st_gid;
    a->rdev = (uint32_t)st->st_rdev;
    a->blksize = (uint32_t)st->st_blksize;
    if (!t->linux_guest) {
        pthread_mutex_lock(&t->mu);
        Node *n = node_get(t, id);
        if (n) {
            n->guest_ino = a->ino;
            n->birth = st->st_birthtimespec;
        }
        pthread_mutex_unlock(&t->mu);
    }
}

/* How long the guest may trust a name or attributes before asking again: short, as the device side can change the
   folder at any time. */
#define VALID_SEC 1

static void fill_entry(struct HvVfsTable *t, EntryOut *e, uint64_t id, const struct stat *st) {
    memset(e, 0, sizeof *e);
    e->nodeid = id;
    e->entry_valid = e->attr_valid = VALID_SEC;
    fill_attr(t, id, &e->attr, st);
}

static uint64_t handle_add(struct HvVfsTable *t, Handle *h) {
    pthread_mutex_lock(&t->mu);
    uint64_t i = 0;
    while (i < t->nhandles && t->handles[i]) i++;
    if (i == t->nhandles) {
        uint64_t nn = t->nhandles ? t->nhandles * 2 : 64;
        Handle **a = realloc(t->handles, nn * sizeof *a);
        if (!a) {
            pthread_mutex_unlock(&t->mu);
            return 0;
        }
        memset(a + t->nhandles, 0, (nn - t->nhandles) * sizeof *a);
        t->handles = a, t->nhandles = nn;
    }
    h->refs = 1;
    t->handles[i] = h;
    pthread_mutex_unlock(&t->mu);
    return i + 1;
}

/* The handle for a request, held until handle_put. */
static Handle *handle_get(struct HvVfsTable *t, uint64_t fh) {
    pthread_mutex_lock(&t->mu);
    Handle *h = fh && fh <= t->nhandles ? t->handles[fh - 1] : NULL;
    if (h) h->refs++;
    pthread_mutex_unlock(&t->mu);
    return h;
}

static void handle_free(Handle *h);

static void handle_put(struct HvVfsTable *t, Handle *h) {
    if (!h) return;
    pthread_mutex_lock(&t->mu);
    int last = !--h->refs;
    pthread_mutex_unlock(&t->mu);
    if (last) handle_free(h);
}

/* Out of the table (RELEASE), with the table's hold on it: handle_put that. */
static Handle *handle_take(struct HvVfsTable *t, uint64_t fh) {
    pthread_mutex_lock(&t->mu);
    Handle *h = fh && fh <= t->nhandles ? t->handles[fh - 1] : NULL;
    if (h) t->handles[fh - 1] = NULL;
    pthread_mutex_unlock(&t->mu);
    return h;
}

static void dirlist_free(DirList *l) {
    if (!l) return;
    free(l->e);
    free(l->names);
    free(l);
}

static void handle_free(Handle *h) {
    if (!h) return;
    if (h->fd >= 0) close(h->fd);
    dirlist_free(h->list);
    free(h);
}

/* The handle's file, opened again by name if a restore left it closed. -errno on failure. */
/* A file opened for the Mac's reads and writes. With HV_FS_CACHE=0 they skip the host's cache, as the Mac's own disk
   does on an iPad (host/disk.c): the Mac keeps its own copy of what it reads and writes, and on an iPad already at its
   memory limit a big copy through the shared folder would otherwise ask iPadOS for a fresh page per 16 KB. A file
   system that refuses F_NOCACHE keeps its cache. */
static int file_fd(struct HvVfsTable *t, int fd) {
    if (fd >= 0 && t->nocache) (void)fcntl(fd, F_NOCACHE, 1);
    return fd;
}

static int handle_fd(struct HvVfsTable *t, Handle *h) {
    if (h->fd >= 0) return h->fd;
    char path[PATH_MAX];
    int base, r = where(t, h->node, &base, path, sizeof path);
    if (r) return r;
    int fd = file_fd(t, openat(base, path, (h->flags & ~(O_CREAT | O_EXCL | O_TRUNC)) | O_NOFOLLOW_ANY | O_CLOEXEC));
    int e = errno;
    close_base(t, base);
    if (fd < 0) return -e;
    pthread_mutex_lock(&t->mu);
    if (h->fd < 0) h->fd = fd, fd = -1;
    pthread_mutex_unlock(&t->mu);
    if (fd >= 0) close(fd);
    return h->fd;
}

static int dirlist_add(DirList *l, size_t *cap, size_t *ncap, size_t *nlen, const char *name, uint64_t ino, uint64_t dev,
                       uint32_t type) {
    size_t k = strlen(name) + 1;
    if (l->n == *cap) {
        size_t c = *cap ? *cap * 2 : 64;
        void *e = realloc(l->e, c * sizeof *l->e);
        if (!e) return 0;
        l->e = e, *cap = c;
    }
    if (*nlen + k > *ncap || *nlen + k > UINT32_MAX) {
        size_t c = *ncap ? *ncap : 4096;
        while (*nlen + k > c) c *= 2;
        char *nm = c <= UINT32_MAX ? realloc(l->names, c) : NULL;
        if (!nm) return 0;
        l->names = nm, *ncap = c;
    }
    memcpy(l->names + *nlen, name, k);
    l->e[l->n].ino = ino, l->e[l->n].dev = dev, l->e[l->n].type = type, l->e[l->n].name = (uint32_t)*nlen;
    l->n++;
    *nlen += k;
    return 1;
}

/* A folder's entries. At the top of the share (top) also the added folders, in place of anything there by their names. */
static DirList *dirlist_read(int dirfd, int top) {
    int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); /* its own position: a dup would share the folder's */
    struct stat st;
    DIR *d = fd >= 0 && !fstat(fd, &st) ? fdopendir(fd) : NULL;
    if (!d) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    DirList *l = calloc(1, sizeof *l);
    size_t cap = 0, ncap = 0, nlen = 0;
    int ok = l != NULL;
    struct dirent *de;
    while (ok && (de = readdir(d)))
        if (!top || !extra_named(de->d_name)) ok = dirlist_add(l, &cap, &ncap, &nlen, de->d_name, de->d_ino, (uint64_t)st.st_dev, de->d_type);
    closedir(d);
    if (ok && top) {
        pthread_mutex_lock(&extra_mu);
        for (int i = 0; ok && i < nextras; i++) ok = dirlist_add(l, &cap, &ncap, &nlen, extras[i].name, extras[i].ino, extras[i].dev, DT_DIR);
        pthread_mutex_unlock(&extra_mu);
    }
    if (!ok) {
        dirlist_free(l);
        return NULL;
    }
    return l;
}

/* ---- requests ---- */

typedef struct Req {
    HvVirtio *v;
    const HvVirtqElem *e;
    InHeader in;
    uint8_t *arg;            /* the readable bytes after the header (not a write's data) */
    uint32_t arglen, readable, writable;
    uint8_t *out;            /* the reply after its header */
    uint32_t outlen;
    int32_t error;
    int no_reply;
    uint32_t direct;         /* bytes of a read already put in the guest's buffers after the header */
} Req;

static const char *op_name(uint32_t op) {
    static const char *names[] = {
        [OP_LOOKUP] = "LOOKUP", [OP_FORGET] = "FORGET", [OP_GETATTR] = "GETATTR", [OP_SETATTR] = "SETATTR",
        [OP_READLINK] = "READLINK", [OP_SYMLINK] = "SYMLINK", [OP_MKNOD] = "MKNOD", [OP_MKDIR] = "MKDIR",
        [OP_UNLINK] = "UNLINK", [OP_RMDIR] = "RMDIR", [OP_RENAME] = "RENAME", [OP_LINK] = "LINK", [OP_OPEN] = "OPEN",
        [OP_READ] = "READ", [OP_WRITE] = "WRITE", [OP_STATFS] = "STATFS", [OP_RELEASE] = "RELEASE",
        [OP_FSYNC] = "FSYNC", [OP_SETXATTR] = "SETXATTR", [OP_GETXATTR] = "GETXATTR", [OP_LISTXATTR] = "LISTXATTR",
        [OP_REMOVEXATTR] = "REMOVEXATTR", [OP_FLUSH] = "FLUSH", [OP_INIT] = "INIT", [OP_OPENDIR] = "OPENDIR",
        [OP_READDIR] = "READDIR", [OP_RELEASEDIR] = "RELEASEDIR", [OP_FSYNCDIR] = "FSYNCDIR", [OP_ACCESS] = "ACCESS",
        [OP_CREATE] = "CREATE", [OP_INTERRUPT] = "INTERRUPT", [OP_DESTROY] = "DESTROY",
        [OP_BATCH_FORGET] = "BATCH_FORGET", [OP_RENAME2] = "RENAME2", [OP_LSEEK] = "LSEEK",
    };
    return op < sizeof names / sizeof *names && names[op] ? names[op] : "?";
}

static int reply(Req *r, const void *p, uint32_t n) {
    uint8_t *o = malloc(n ? n : 1);
    if (!o) return r->error = -12, -1;
    memcpy(o, p, n);
    free(r->out);
    r->out = o, r->outlen = n;
    return 0;
}

/* A NUL-terminated string at *off in the arguments, moved past. NULL if there is none. */
static const char *arg_str(Req *r, uint32_t *off) {
    if (*off >= r->arglen) return NULL;
    const char *s = (const char *)r->arg + *off;
    const char *z = memchr(s, 0, r->arglen - *off);
    if (!z) return NULL;
    *off += (uint32_t)(z - s) + 1;
    return s;
}

/* iovecs over the element's readable (writable = 0) or writable buffers from byte off, len bytes. Count or -1. */
static int seg_iov(HvVirtio *v, const HvVirtqElem *e, int writable, uint32_t off, uint32_t len, struct iovec *iov, int max) {
    int n = 0;
    for (int s = 0; s < e->nseg && len; s++) {
        const HvVirtqSeg *g = &e->seg[s];
        if (g->write != writable) continue;
        if (off >= g->len) {
            off -= g->len;
            continue;
        }
        uint32_t k = g->len - off < len ? g->len - off : len;
        void *p = hv_phys_ptr(v->m, g->addr + off, k);
        if (!p || n == max) return -1;
        iov[n++] = (struct iovec){p, k};
        len -= k;
        off = 0;
    }
    return len ? -1 : n;
}

static void dma_written(HvVirtio *v, const HvVirtqElem *e, uint32_t off, uint32_t len) {
    for (int s = 0; s < e->nseg && len; s++) {
        const HvVirtqSeg *g = &e->seg[s];
        if (!g->write) continue;
        if (off >= g->len) {
            off -= g->len;
            continue;
        }
        uint32_t k = g->len - off < len ? g->len - off : len;
        hv_dma_written(v->m, g->addr + off, k);
        len -= k;
        off = 0;
    }
}

static int host_open_flags(uint32_t l) {
    int f = (int)(l & L_O_ACCMODE);
    if (l & L_O_CREAT) f |= O_CREAT;
    if (l & L_O_EXCL) f |= O_EXCL;
    if (l & L_O_TRUNC) f |= O_TRUNC;
    return f; /* append, sync and the rest: the guest gives every write its offset and flushes by itself */
}

/* An added folder at the top of the share: its node (one per folder, kept in tops), counted. Under mu. */
static Node *top_node(struct HvVfsTable *t, uint32_t serial, const char *name) {
    for (int i = 0; i < TOPS; i++) {
        Node *n = t->tops[i].serial == serial ? node_get(t, t->tops[i].node) : NULL;
        if (n) {
            n->nlookup++;
            return n;
        }
    }
    Node *p = node_get(t, ROOT_ID), *n = calloc(1, sizeof *n);
    if (!n || !(n->name = strdup(name))) {
        free(n);
        return NULL;
    }
    n->id = t->next_id, n->parent = ROOT_ID, n->nlookup = 1, n->extra = serial;
    if (node_put(t, n)) {
        free(n->name);
        free(n);
        return NULL;
    }
    p->kids++;
    for (int i = 0; i < TOPS; i++)
        if (!t->tops[i].serial) {
            t->tops[i].serial = serial, t->tops[i].node = n->id;
            break;
        }
    return n;
}

/* LOOKUP at the top of the share of a name an added folder has. 1 if it was one (answered). */
static int lookup_extra(struct HvVfsTable *t, Req *r, const char *name) {
    struct stat st;
    pthread_mutex_lock(&extra_mu);
    int i = extra_by_name(name);
    uint32_t serial = i >= 0 ? extras[i].serial : 0;
    int e = i >= 0 && fstat(extras[i].fd, &st) ? errno : 0;
    pthread_mutex_unlock(&extra_mu);
    if (i < 0) return 0;
    if (e) return r->error = lerr(e), 1;
    pthread_mutex_lock(&t->mu);
    Node *n = top_node(t, serial, name);
    uint64_t id = n ? n->id : 0;
    pthread_mutex_unlock(&t->mu);
    if (!id) return r->error = -12, 1;
    EntryOut eo;
    fill_entry(t, &eo, id, &st);
    reply(r, &eo, sizeof eo);
    return 1;
}

static void do_lookup(struct HvVfsTable *t, Req *r) {
    uint32_t off = 0;
    const char *name = arg_str(r, &off);
    if (!name) return (void)(r->error = -22);
    struct stat st;
    uint64_t parent = r->in.nodeid;
    if (!strcmp(name, ".") || !strcmp(name, "..")) {
        pthread_mutex_lock(&t->mu);
        Node *n = node_get(t, parent);
        if (n && !strcmp(name, "..") && n->id != ROOT_ID) n = node_get(t, n->parent);
        uint64_t id = n ? n->id : 0;
        pthread_mutex_unlock(&t->mu);
        int e = id ? stat_node(t, id, &st) : -ESTALE;
        if (e) return (void)(r->error = lerr(-e));
        pthread_mutex_lock(&t->mu);
        if ((n = node_get(t, id))) n->nlookup++;
        pthread_mutex_unlock(&t->mu);
        if (!n) return (void)(r->error = lerr(ESTALE));
        EntryOut eo;
        fill_entry(t, &eo, id, &st);
        reply(r, &eo, sizeof eo);
        return;
    }
    if (bad_name(name)) return (void)(r->error = -22);
    if (!t->linux_guest && parent == ROOT_ID && lookup_extra(t, r, name)) return;
    int dfd = open_dir(t, parent);
    if (dfd < 0) return (void)(r->error = lerr(-dfd));
    int e = fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) ? errno : 0;
    close_dir(t, dfd);
    if (e) return (void)(r->error = lerr(e));
    pthread_mutex_lock(&t->mu);
    Node *n = node_intern(t, parent, name, &st);
    uint64_t id = n ? n->id : 0;
    pthread_mutex_unlock(&t->mu);
    if (!id) return (void)(r->error = -12);
    EntryOut eo;
    fill_entry(t, &eo, id, &st);
    reply(r, &eo, sizeof eo);
}

static void forget(struct HvVfsTable *t, uint64_t id, uint64_t count) {
    pthread_mutex_lock(&t->mu);
    Node *n = node_get(t, id);
    if (n && n->id != ROOT_ID) {
        n->nlookup = count > n->nlookup ? 0 : n->nlookup - count;
        node_release(t, n);
    }
    pthread_mutex_unlock(&t->mu);
}

static void do_getattr(struct HvVfsTable *t, Req *r) {
    struct stat st;
    int e;
    uint32_t flags = 0;
    uint64_t fh = 0;
    if (r->arglen >= 16) memcpy(&flags, r->arg, 4), memcpy(&fh, r->arg + 8, 8);
    Handle *h = flags & GETATTR_FH ? handle_get(t, fh) : NULL;
    int fd = h ? handle_fd(t, h) : -1;
    if (fd >= 0) e = fstat(fd, &st) ? -errno : 0;
    else e = stat_node(t, r->in.nodeid, &st);
    handle_put(t, h);
    if (e) return (void)(r->error = lerr(-e));
    AttrOut ao = {.attr_valid = VALID_SEC};
    fill_attr(t, r->in.nodeid, &ao.attr, &st);
    reply(r, &ao, sizeof ao);
}

static void setattr_with(struct HvVfsTable *t, Req *r, const SetattrIn *in, int base, const char *path, int fd);

static void do_setattr(struct HvVfsTable *t, Req *r) {
    SetattrIn s;
    if (r->arglen < sizeof s) return (void)(r->error = -22);
    memcpy(&s, r->arg, sizeof s);
    char path[PATH_MAX];
    int base, e = where(t, r->in.nodeid, &base, path, sizeof path);
    if (e) return (void)(r->error = lerr(-e));
    Handle *h = s.valid & FATTR_FH ? handle_get(t, s.fh) : NULL;
    setattr_with(t, r, &s, base, path, h ? handle_fd(t, h) : -1);
    handle_put(t, h);
    close_base(t, base);
}

static void setattr_with(struct HvVfsTable *t, Req *r, const SetattrIn *in, int base, const char *path, int fd) {
    SetattrIn s = *in;
    int e;
    int birth = !t->linux_guest && (s.valid & HV_FATTR_BIRTHTIME);
    if (birth && s.unused5 >= 1000000000) return (void)(r->error = -22);
    if (s.valid & FATTR_MODE) {
        if (fd >= 0 ? fchmod(fd, (mode_t)(s.mode & 07777)) : fchmodat(base, path, (mode_t)(s.mode & 07777), AT_SYMLINK_NOFOLLOW_ANY))
            return (void)(r->error = lerr(errno));
    }
    if (!t->linux_guest && (s.valid & (FATTR_UID | FATTR_GID))) {
        /* An app can't give its files away: a copy that keeps owners would fail here otherwise. */
        uid_t u = s.valid & FATTR_UID ? s.uid : (uid_t)-1;
        gid_t g = s.valid & FATTR_GID ? s.gid : (gid_t)-1;
        if ((fd >= 0 ? fchown(fd, u, g) : fchownat(base, path, u, g, AT_SYMLINK_NOFOLLOW_ANY)) && errno != EPERM)
            return (void)(r->error = lerr(errno));
    }
    if (s.valid & FATTR_SIZE) {
        int k = fd >= 0 ? fd : openat(base, path, O_WRONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
        if (k < 0) return (void)(r->error = lerr(errno));
        e = ftruncate(k, (off_t)s.size) ? errno : 0;
        if (k != fd) close(k);
        if (e) return (void)(r->error = lerr(e));
    }
    if (s.valid & (FATTR_ATIME | FATTR_MTIME | FATTR_ATIME_NOW | FATTR_MTIME_NOW)) {
        struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
        if (s.valid & FATTR_ATIME_NOW) ts[0].tv_nsec = UTIME_NOW;
        else if (s.valid & FATTR_ATIME) ts[0] = (struct timespec){(time_t)s.atime, s.atimensec};
        if (s.valid & FATTR_MTIME_NOW) ts[1].tv_nsec = UTIME_NOW;
        else if (s.valid & FATTR_MTIME) ts[1] = (struct timespec){(time_t)s.mtime, s.mtimensec};
        if (fd >= 0 ? futimens(fd, ts) : utimensat(base, path, ts, AT_SYMLINK_NOFOLLOW_ANY))
            return (void)(r->error = lerr(errno));
    }
    if (birth) {
        /* Set creation last: moving mtime back can also move birthtime. */
        struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec ts = {(time_t)((uint64_t)s.unused4 << 32 | s.padding), s.unused5};
        int k = fd >= 0 ? fd : openat(base, path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW_ANY | O_CLOEXEC);
        if (k < 0) return (void)(r->error = lerr(errno));
        e = fsetattrlist(k, &attrs, &ts, sizeof ts, 0) ? errno : 0;
        if (k != fd) close(k);
        if (e) return (void)(r->error = lerr(e));
    }
    struct stat st;
    e = fd >= 0 ? (fstat(fd, &st) ? -errno : 0) : stat_node(t, r->in.nodeid, &st);
    if (e) return (void)(r->error = lerr(-e));
    AttrOut ao = {.attr_valid = VALID_SEC};
    fill_attr(t, r->in.nodeid, &ao.attr, &st);
    reply(r, &ao, sizeof ao);
}

/* After something was made in a folder: its node, counted, and the entry for the reply. */
static int made(struct HvVfsTable *t, int dfd, uint64_t parent, const char *name, EntryOut *eo) {
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW)) return -errno;
    pthread_mutex_lock(&t->mu);
    Node *n = node_intern(t, parent, name, &st);
    uint64_t id = n ? n->id : 0;
    pthread_mutex_unlock(&t->mu);
    if (!id) return -ENOMEM;
    fill_entry(t, eo, id, &st);
    return 0;
}

static void do_mkdir(struct HvVfsTable *t, Req *r) {
    uint32_t mode = 0, umask_ = 0, off = 8;
    if (r->arglen < 8) return (void)(r->error = -22);
    memcpy(&mode, r->arg, 4), memcpy(&umask_, r->arg + 4, 4);
    const char *name = arg_str(r, &off);
    if (!name || bad_name(name)) return (void)(r->error = -22);
    if (reserved(t, r->in.nodeid, name)) return (void)(r->error = lerr(EEXIST));
    int dfd = open_dir(t, r->in.nodeid);
    if (dfd < 0) return (void)(r->error = lerr(-dfd));
    EntryOut eo;
    int e = mkdirat(dfd, name, (mode_t)(mode & ~umask_ & 07777)) ? -errno : made(t, dfd, r->in.nodeid, name, &eo);
    close_dir(t, dfd);
    if (e) return (void)(r->error = lerr(-e));
    reply(r, &eo, sizeof eo);
}

static void do_symlink(struct HvVfsTable *t, Req *r) {
    /* Linux sends the new entry's name, then what it points to. */
    uint32_t off = 0;
    const char *name = arg_str(r, &off), *target = arg_str(r, &off);
    if (!name || !target || bad_name(name)) return (void)(r->error = -22);
    if (reserved(t, r->in.nodeid, name)) return (void)(r->error = lerr(EEXIST));
    int dfd = open_dir(t, r->in.nodeid);
    if (dfd < 0) return (void)(r->error = lerr(-dfd));
    EntryOut eo;
    int e = symlinkat(target, dfd, name) ? -errno : made(t, dfd, r->in.nodeid, name, &eo);
    close_dir(t, dfd);
    if (e) return (void)(r->error = lerr(-e));
    reply(r, &eo, sizeof eo);
}

static void do_link(struct HvVfsTable *t, Req *r) {
    uint64_t old = 0;
    uint32_t off = 8;
    if (r->arglen < 8) return (void)(r->error = -22);
    memcpy(&old, r->arg, 8);
    const char *name = arg_str(r, &off);
    if (!name || bad_name(name)) return (void)(r->error = -22);
    if (reserved(t, r->in.nodeid, name)) return (void)(r->error = lerr(EEXIST));
    /* The file by its folder and name, so the folders on the way are checked for links as everywhere else. */
    char oname[NAME_MAX + 1] = "";
    pthread_mutex_lock(&t->mu);
    Node *o = node_get(t, old);
    uint64_t oparent = o && o->id != ROOT_ID && !o->extra ? o->parent : 0;
    if (oparent) snprintf(oname, sizeof oname, "%s", o->name);
    pthread_mutex_unlock(&t->mu);
    if (!oparent) return (void)(r->error = lerr(o ? EPERM : ESTALE));
    int sfd = open_dir(t, oparent);
    if (sfd < 0) return (void)(r->error = lerr(-sfd));
    int dfd = open_dir(t, r->in.nodeid);
    if (dfd < 0) {
        close_dir(t, sfd);
        return (void)(r->error = lerr(-dfd));
    }
    EntryOut eo;
    int e = linkat(sfd, oname, dfd, name, 0) ? -errno : made(t, dfd, r->in.nodeid, name, &eo);
    close_dir(t, sfd);
    close_dir(t, dfd);
    if (e) return (void)(r->error = lerr(-e));
    reply(r, &eo, sizeof eo);
}

static void do_remove(struct HvVfsTable *t, Req *r, int dir) {
    uint32_t off = 0;
    const char *name = arg_str(r, &off);
    if (!name || bad_name(name)) return (void)(r->error = -22);
    if (reserved(t, r->in.nodeid, name)) return (void)(r->error = lerr(EPERM)); /* taken away on the device */
    int dfd = open_dir(t, r->in.nodeid);
    if (dfd < 0) return (void)(r->error = lerr(-dfd));
    int e = unlinkat(dfd, name, dir ? AT_REMOVEDIR : 0) ? errno : 0;
    close_dir(t, dfd);
    r->error = lerr(e);
}

static void do_rename(struct HvVfsTable *t, Req *r, int v2) {
    uint64_t newdir = 0;
    uint32_t flags = 0, off = v2 ? 16 : 8;
    if (r->arglen < off) return (void)(r->error = -22);
    memcpy(&newdir, r->arg, 8);
    if (v2) memcpy(&flags, r->arg + 8, 4);
    const char *from = arg_str(r, &off), *to = arg_str(r, &off);
    if (!from || !to || bad_name(from) || bad_name(to)) return (void)(r->error = -22);
    if (flags & ~1u) return (void)(r->error = -22); /* only RENAME_NOREPLACE */
    if (reserved(t, r->in.nodeid, from) || reserved(t, newdir, to)) return (void)(r->error = lerr(EPERM));
    int sfd = open_dir(t, r->in.nodeid);
    if (sfd < 0) return (void)(r->error = lerr(-sfd));
    int dfd = open_dir(t, newdir);
    if (dfd < 0) {
        close_dir(t, sfd);
        return (void)(r->error = lerr(-dfd));
    }
    int e = renameatx_np(sfd, from, dfd, to, flags & 1 ? RENAME_EXCL : 0) ? errno : 0;
    if (!e) {
        /* The node follows its new name now rather than at the guest's next lookup. */
        struct stat st;
        if (!fstatat(dfd, to, &st, AT_SYMLINK_NOFOLLOW)) {
            pthread_mutex_lock(&t->mu);
            Node *n = hash_find(t, (uint64_t)st.st_dev, st.st_ino);
            if (n) node_move(t, n, newdir, to);
            pthread_mutex_unlock(&t->mu);
        }
    }
    close_dir(t, sfd);
    close_dir(t, dfd);
    r->error = lerr(e);
}

static void do_open(struct HvVfsTable *t, Req *r, int dir) {
    uint32_t lflags = 0;
    if (r->arglen >= 4) memcpy(&lflags, r->arg, 4);
    int e;
    Handle *h = calloc(1, sizeof *h);
    if (!h) return (void)(r->error = -12);
    h->node = r->in.nodeid, h->dir = dir, h->fd = -1;
    if (dir) {
        h->flags = O_RDONLY | O_DIRECTORY;
        int dfd = open_dir(t, r->in.nodeid);
        if (dfd < 0) {
            free(h);
            return (void)(r->error = lerr(-dfd));
        }
        close_dir(t, dfd); /* opens: the entries are read when the Mac lists them (readdir_with) */
    } else {
        char path[PATH_MAX];
        int base;
        if ((e = where(t, r->in.nodeid, &base, path, sizeof path))) {
            free(h);
            return (void)(r->error = lerr(-e));
        }
        int f = host_open_flags(lflags) & ~(O_CREAT | O_EXCL);
        /* The guest may write a file's cached pages back through any handle it has on it: read and write when
           allowed. */
        if ((f & O_ACCMODE) == O_RDONLY) {
            h->fd = openat(base, path, (f & ~O_ACCMODE) | O_RDWR | O_NOFOLLOW_ANY | O_CLOEXEC);
            if (h->fd >= 0) f = (f & ~O_ACCMODE) | O_RDWR;
        }
        if (h->fd < 0) h->fd = openat(base, path, f | O_NOFOLLOW_ANY | O_CLOEXEC);
        e = errno;
        file_fd(t, h->fd);
        close_base(t, base);
        if (h->fd < 0) {
            free(h);
            return (void)(r->error = lerr(e));
        }
        h->flags = f & ~O_TRUNC;
    }
    uint64_t fh = handle_add(t, h);
    if (!fh) {
        handle_free(h);
        return (void)(r->error = -12);
    }
    OpenOut oo = {.fh = fh};
    reply(r, &oo, sizeof oo);
}

static void do_create(struct HvVfsTable *t, Req *r) {
    uint32_t lflags = 0, mode = 0, umask_ = 0, off = 16;
    if (r->arglen < 16) return (void)(r->error = -22);
    memcpy(&lflags, r->arg, 4), memcpy(&mode, r->arg + 4, 4), memcpy(&umask_, r->arg + 8, 4);
    const char *name = arg_str(r, &off);
    if (!name || bad_name(name)) return (void)(r->error = -22);
    if (reserved(t, r->in.nodeid, name)) return (void)(r->error = lerr(EEXIST));
    int dfd = open_dir(t, r->in.nodeid);
    if (dfd < 0) return (void)(r->error = lerr(-dfd));
    int f = host_open_flags(lflags) | O_CREAT;
    if ((f & O_ACCMODE) == O_RDONLY) f = (f & ~O_ACCMODE) | O_RDWR;
    int fd = openat(dfd, name, f | O_NOFOLLOW | O_CLOEXEC, (mode_t)(mode & ~umask_ & 07777));
    if (fd < 0 && errno == EACCES && (f & O_ACCMODE) == O_RDWR && !(lflags & L_O_ACCMODE))
        fd = openat(dfd, name, (f & ~O_ACCMODE) | O_NOFOLLOW | O_CLOEXEC, (mode_t)(mode & ~umask_ & 07777));
    if (fd < 0) {
        int e = errno;
        close_dir(t, dfd);
        return (void)(r->error = lerr(e));
    }
    file_fd(t, fd);
    struct {
        EntryOut e;
        OpenOut o;
    } out;
    memset(&out, 0, sizeof out);
    int e = made(t, dfd, r->in.nodeid, name, &out.e);
    close_dir(t, dfd);
    Handle *h = e ? NULL : calloc(1, sizeof *h);
    if (!h) {
        close(fd);
        if (!e) forget(t, out.e.nodeid, 1);
        return (void)(r->error = e ? lerr(-e) : -12);
    }
    h->node = out.e.nodeid, h->fd = fd, h->flags = f & ~(O_CREAT | O_EXCL | O_TRUNC);
    out.o.fh = handle_add(t, h);
    if (!out.o.fh) {
        handle_free(h);
        forget(t, out.e.nodeid, 1);
        return (void)(r->error = -12);
    }
    reply(r, &out, sizeof out);
}

static void do_read(struct HvVfsTable *t, Req *r) {
    ReadIn ri;
    if (r->arglen < sizeof ri) return (void)(r->error = -22);
    memcpy(&ri, r->arg, sizeof ri);
    Handle *h = handle_get(t, ri.fh);
    int fd = !h || h->dir ? -EBADF : handle_fd(t, h);
    uint32_t room = r->writable > sizeof(OutHeader) ? r->writable - (uint32_t)sizeof(OutHeader) : 0;
    uint32_t want = ri.size < room ? ri.size : room;
    struct iovec iov[HV_VIRTQ_MAX_SEGS];
    int n = fd >= 0 && want ? seg_iov(r->v, r->e, 1, sizeof(OutHeader), want, iov, HV_VIRTQ_MAX_SEGS) : 0;
    ssize_t got = fd >= 0 && n > 0 ? preadv(fd, iov, n, (off_t)ri.offset) : 0;
    int e = fd < 0 ? -fd : n < 0 ? EFAULT : got < 0 ? errno : 0;
    handle_put(t, h);
    if (e) return (void)(r->error = lerr(e));
    dma_written(r->v, r->e, sizeof(OutHeader), (uint32_t)got);
    r->direct = (uint32_t)got;
    t->bytes_read += (uint64_t)got;
}

static void do_write(struct HvVfsTable *t, Req *r) {
    ReadIn wi;
    if (r->arglen < sizeof wi) return (void)(r->error = -22);
    memcpy(&wi, r->arg, sizeof wi);
    uint32_t at = (uint32_t)sizeof(InHeader) + (uint32_t)sizeof wi;
    if (r->readable < at || wi.size > r->readable - at) return (void)(r->error = -22);
    Handle *h = handle_get(t, wi.fh);
    int fd = !h || h->dir ? -EBADF : handle_fd(t, h);
    struct iovec iov[HV_VIRTQ_MAX_SEGS];
    int n = fd >= 0 && wi.size ? seg_iov(r->v, r->e, 0, at, wi.size, iov, HV_VIRTQ_MAX_SEGS) : 0;
    ssize_t put = fd >= 0 && n > 0 ? pwritev(fd, iov, n, (off_t)wi.offset) : 0;
    int e = fd < 0 ? -fd : n < 0 ? EFAULT : put < 0 ? errno : 0;
    handle_put(t, h);
    if (e) return (void)(r->error = lerr(e));
    t->bytes_written += (uint64_t)put;
    uint32_t wo[2] = {(uint32_t)put, 0};
    reply(r, wo, sizeof wo);
}

static void readdir_with(struct HvVfsTable *t, Req *r, const ReadIn *in, Handle *h);

static void do_readdir(struct HvVfsTable *t, Req *r) {
    ReadIn ri;
    if (r->arglen < sizeof ri) return (void)(r->error = -22);
    memcpy(&ri, r->arg, sizeof ri);
    Handle *h = handle_get(t, ri.fh);
    if (h && h->dir) readdir_with(t, r, &ri, h);
    else r->error = -9;
    handle_put(t, h);
}

/* A listing from the start reads the folder again: macOS keeps a folder's handle open and lists through it again and
   again, so a reading kept from the open would never show what the iPad added since. The rest of a listing comes from
   the same reading, so its offsets hold. */
static void readdir_with(struct HvVfsTable *t, Req *r, const ReadIn *in, Handle *h) {
    ReadIn ri = *in;
    pthread_mutex_lock(&t->mu);
    int stale = ri.offset == 0 || !h->list;
    pthread_mutex_unlock(&t->mu);
    DirList *l = NULL;
    if (stale) {
        int dfd = open_dir(t, h->node);
        if (dfd < 0) return (void)(r->error = lerr(-dfd));
        l = dirlist_read(dfd, !t->linux_guest && h->node == ROOT_ID);
        close_dir(t, dfd);
        if (!l) return (void)(r->error = -5);
    }
    uint32_t room = r->writable > sizeof(OutHeader) ? r->writable - (uint32_t)sizeof(OutHeader) : 0;
    uint32_t cap = ri.size < room ? ri.size : room, n = 0;
    uint8_t *buf = malloc(cap ? cap : 1);
    if (!buf) {
        dirlist_free(l);
        return (void)(r->error = -12);
    }
    pthread_mutex_lock(&t->mu);
    if (l) {
        DirList *old = h->list;
        h->list = l, l = old; /* the old one is freed below, outside the lock */
    }
    for (uint64_t i = ri.offset; i < h->list->n; i++) {
        const char *name = h->list->names + h->list->e[i].name;
        uint32_t k = (uint32_t)strlen(name);
        uint32_t size = ((uint32_t)sizeof(Dirent) + k + 7) & ~7u;
        if (n + size > cap) break;
        Dirent d = {.ino = guest_ino(t, h->list->e[i].dev, h->list->e[i].ino), .off = i + 1, .namelen = k, .type = h->list->e[i].type};
        memcpy(buf + n, &d, sizeof d);
        memcpy(buf + n + sizeof d, name, k);
        memset(buf + n + sizeof d + k, 0, size - sizeof d - k);
        n += size;
    }
    pthread_mutex_unlock(&t->mu);
    dirlist_free(l);
    free(r->out);
    r->out = buf, r->outlen = n;
}

static void do_release(struct HvVfsTable *t, Req *r) {
    uint64_t fh = 0;
    if (r->arglen >= 8) memcpy(&fh, r->arg, 8);
    handle_put(t, handle_take(t, fh));
}

static void do_fsync(struct HvVfsTable *t, Req *r) {
    uint64_t fh = 0;
    if (r->arglen >= 8) memcpy(&fh, r->arg, 8);
    Handle *h = handle_get(t, fh);
    int fd = !h ? -EBADF : h->dir ? 0 : handle_fd(t, h);
    if (fd < 0) r->error = lerr(-fd);
    else if (h && !h->dir && fsync(fd)) r->error = lerr(errno);
    handle_put(t, h);
}

static void do_statfs(struct HvVfsTable *t, Req *r) {
    struct statfs s;
    char path[PATH_MAX];
    int base = t->root, e = r->in.nodeid == ROOT_ID ? 0 : where(t, r->in.nodeid, &base, path, sizeof path);
    if (e) return (void)(r->error = lerr(-e));
    e = fstatfs(base, &s) ? errno : 0; /* the volume the node is on: an added folder can be on another */
    close_base(t, base);
    if (e) return (void)(r->error = lerr(e));
    /* Apple's driver takes bsize as the volume's I/O size (the most the Mac reads or writes at once: the host's 4 KB
       made it one 16 KB page per request) and frsize as the unit of the block counts.
       Linux file managers also use bsize to convert those counts to bytes. */
    StatfsOut o = {.blocks = s.f_blocks, .bfree = s.f_bfree, .bavail = s.f_bavail, .files = s.f_files, .ffree = s.f_ffree,
                   .bsize = t->linux_guest ? s.f_bsize : MAX_WRITE, .namelen = 255, .frsize = s.f_bsize};
    reply(r, &o, sizeof o);
}

static void do_readlink(struct HvVfsTable *t, Req *r) {
    char path[PATH_MAX], target[PATH_MAX];
    int base, e = where(t, r->in.nodeid, &base, path, sizeof path);
    if (e) return (void)(r->error = lerr(-e));
    /* The link itself is the last part of the path, so the parent folders are checked for links first. */
    char *slash = strrchr(path, '/');
    int dfd = base;
    if (slash) {
        *slash = 0;
        dfd = openat(base, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
        if (dfd < 0) {
            e = errno;
            close_base(t, base);
            return (void)(r->error = lerr(e));
        }
    }
    ssize_t n = readlinkat(dfd, slash ? slash + 1 : path, target, sizeof target);
    e = n < 0 ? errno : 0;
    if (dfd != base) close(dfd);
    close_base(t, base);
    if (e) return (void)(r->error = lerr(e));
    reply(r, target, (uint32_t)n);
}

/* xattrs go through an open file: a path with links in it is refused, and so are xattrs on links themselves. */
static int xattr_fd(struct HvVfsTable *t, uint64_t id) {
    if (id == ROOT_ID) return dup(t->root);
    char path[PATH_MAX];
    int base, e = where(t, id, &base, path, sizeof path);
    if (e) return e;
    int fd = openat(base, path, O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (fd < 0 && errno == EACCES) fd = openat(base, path, O_WRONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    e = fd < 0 ? (errno == ELOOP ? -ENOTSUP : -errno) : fd;
    close_base(t, base);
    return e;
}

static void do_getxattr(struct HvVfsTable *t, Req *r, int list) {
    uint32_t size = 0, off = 8;
    if (r->arglen < 8) return (void)(r->error = -22);
    memcpy(&size, r->arg, 4);
    const char *name = list ? "" : arg_str(r, &off);
    if (!name) return (void)(r->error = -22);
    int fd = xattr_fd(t, r->in.nodeid);
    if (fd < 0) return (void)(r->error = lerr(-fd));
    if (!size) {
        ssize_t n = list ? flistxattr(fd, NULL, 0, 0) : fgetxattr(fd, name, NULL, 0, 0, 0);
        int e = n < 0 ? errno : 0;
        close(fd);
        if (e) return (void)(r->error = lerr(e));
        uint32_t o[2] = {(uint32_t)n, 0};
        reply(r, o, sizeof o);
        return;
    }
    uint32_t room = r->writable > sizeof(OutHeader) ? r->writable - (uint32_t)sizeof(OutHeader) : 0;
    if (size > room) size = room;
    char *buf = malloc(size ? size : 1);
    if (!buf) {
        close(fd);
        return (void)(r->error = -12);
    }
    ssize_t n = list ? flistxattr(fd, buf, size, 0) : fgetxattr(fd, name, buf, size, 0, 0);
    int e = n < 0 ? errno : 0;
    close(fd);
    if (e) {
        free(buf);
        return (void)(r->error = lerr(e));
    }
    free(r->out);
    r->out = (uint8_t *)buf, r->outlen = (uint32_t)n;
}

static void do_setxattr(struct HvVfsTable *t, Req *r) {
    uint32_t size = 0, lflags = 0, off = t->init_flags & INIT_SETXATTR_EXT ? 16 : 8;
    if (r->arglen < off) return (void)(r->error = -22);
    memcpy(&size, r->arg, 4), memcpy(&lflags, r->arg + 4, 4);
    const char *name = arg_str(r, &off);
    if (!name || size > r->arglen - off) return (void)(r->error = -22);
    int fd = xattr_fd(t, r->in.nodeid);
    if (fd < 0) return (void)(r->error = lerr(-fd));
    int flags = (lflags & L_XATTR_CREATE ? XATTR_CREATE : 0) | (lflags & L_XATTR_REPLACE ? XATTR_REPLACE : 0);
    int e = fsetxattr(fd, name, r->arg + off, size, 0, flags) ? errno : 0;
    close(fd);
    r->error = lerr(e);
}

static void do_removexattr(struct HvVfsTable *t, Req *r) {
    uint32_t off = 0;
    const char *name = arg_str(r, &off);
    if (!name) return (void)(r->error = -22);
    int fd = xattr_fd(t, r->in.nodeid);
    if (fd < 0) return (void)(r->error = lerr(-fd));
    int e = fremovexattr(fd, name, 0) ? errno : 0;
    close(fd);
    r->error = lerr(e);
}

static void do_lseek(struct HvVfsTable *t, Req *r) {
    uint64_t fh = 0, offset = 0;
    uint32_t whence = 0;
    if (r->arglen < 20) return (void)(r->error = -22);
    memcpy(&fh, r->arg, 8), memcpy(&offset, r->arg + 8, 8), memcpy(&whence, r->arg + 16, 4);
    Handle *h = handle_get(t, fh);
    int fd = !h || h->dir ? -EBADF : handle_fd(t, h);
    int w = whence == L_SEEK_DATA ? SEEK_DATA : whence == L_SEEK_HOLE ? SEEK_HOLE : (int)whence;
    off_t at = fd >= 0 ? lseek(fd, (off_t)offset, w) : -1;
    int e = fd < 0 ? -fd : at < 0 ? errno : 0;
    handle_put(t, h);
    if (e) return (void)(r->error = lerr(e));
    uint64_t o = (uint64_t)at;
    reply(r, &o, sizeof o);
}

static void table_clear(struct HvVfsTable *t);

static void do_init(struct HvVfsTable *t, Req *r) {
    uint32_t in[4] = {0};
    memcpy(in, r->arg, r->arglen < sizeof in ? r->arglen : sizeof in);
    table_clear(t); /* a new mount: whatever an earlier one held is gone */
    InitOut o;
    memset(&o, 0, sizeof o);
    o.major = 7;
    o.minor = in[0] == 7 && in[1] < 39 ? in[1] : 38;
    /* More than the driver asks for (16 KB): the lab read 1.4x faster with 1 MB (HV_FS_READAHEAD=bytes to try others). */
    o.max_readahead = getenv("HV_FS_READAHEAD") ? (uint32_t)atoi(getenv("HV_FS_READAHEAD")) : MAX_WRITE;
    o.flags = in[3] & (INIT_ASYNC_READ | INIT_BIG_WRITES | INIT_PARALLEL_DIROPS | INIT_MAX_PAGES);
    o.max_background = 64;
    o.congestion_threshold = 48;
    o.max_write = MAX_WRITE;
    o.time_gran = 1;
    o.max_pages = t->linux_guest ? MAX_WRITE / 16384 : MAX_PAGES;
    pthread_mutex_lock(&t->mu);
    t->minor = o.minor, t->init_flags = o.flags;
    pthread_mutex_unlock(&t->mu);
    fprintf(stderr, "virtio-fs: the guest mounted the shared folder (FUSE %u.%u, asked for flags %#x, given %#x, readahead %u)\n",
            in[0], in[1], in[3], o.flags, in[2]);
    reply(r, &o, sizeof o);
}

/* Worker: one request. Returns the bytes written into the guest's buffers. */
static uint32_t serve(HvVirtioFs *f, HvVfsReq *q) {
    struct HvVfsTable *t = f->t;
    uint64_t t0 = t->log ? now_ns() : 0;
    HvVirtio *v = &f->vio;
    Req r = {.v = v, .e = &q->e};
    for (int s = 0; s < q->e.nseg; s++) {
        if (q->e.seg[s].write) r.writable += q->e.seg[s].len;
        else r.readable += q->e.seg[s].len;
    }
    if (r.readable < sizeof r.in || hv_virtq_read(v, &q->e, 0, &r.in, sizeof r.in) != sizeof r.in) return 0;
    uint32_t op = r.in.opcode;
    uint32_t arglen = r.in.len > sizeof r.in && r.in.len <= r.readable ? r.in.len - (uint32_t)sizeof r.in : 0;
    if (op == OP_WRITE && arglen > sizeof(ReadIn)) arglen = sizeof(ReadIn); /* the data is used where it lies */
    if (arglen > (1u << 20) + 4096) arglen = (1u << 20) + 4096;
    r.arg = malloc(arglen + 1);
    if (!r.arg) return 0;
    r.arglen = hv_virtq_read(v, &q->e, sizeof r.in, r.arg, arglen);
    r.arg[r.arglen] = 0;
    t->reqs++;
    switch (op) {
    case OP_INIT: do_init(t, &r); break;
    case OP_DESTROY: table_clear(t); break;
    case OP_LOOKUP: do_lookup(t, &r); break;
    case OP_FORGET: {
        uint64_t n = 0;
        if (r.arglen >= 8) memcpy(&n, r.arg, 8);
        forget(t, r.in.nodeid, n);
        r.no_reply = 1;
        break;
    }
    case OP_BATCH_FORGET: {
        uint32_t count = 0;
        if (r.arglen >= 8) memcpy(&count, r.arg, 4);
        for (uint32_t i = 0; i < count && 8 + 16 * (uint64_t)(i + 1) <= r.arglen; i++) {
            uint64_t one[2];
            memcpy(one, r.arg + 8 + 16 * i, 16);
            forget(t, one[0], one[1]);
        }
        r.no_reply = 1;
        break;
    }
    case OP_INTERRUPT: r.no_reply = 1; break;
    case OP_GETATTR: do_getattr(t, &r); break;
    case OP_SETATTR: do_setattr(t, &r); break;
    case OP_READLINK: do_readlink(t, &r); break;
    case OP_SYMLINK: do_symlink(t, &r); break;
    case OP_MKDIR: do_mkdir(t, &r); break;
    case OP_UNLINK: do_remove(t, &r, 0); break;
    case OP_RMDIR: do_remove(t, &r, 1); break;
    case OP_RENAME: do_rename(t, &r, 0); break;
    case OP_RENAME2: do_rename(t, &r, 1); break;
    case OP_LINK: do_link(t, &r); break;
    case OP_OPEN: do_open(t, &r, 0); break;
    case OP_OPENDIR: do_open(t, &r, 1); break;
    case OP_CREATE: do_create(t, &r); break;
    case OP_READ: do_read(t, &r); break;
    case OP_WRITE: do_write(t, &r); break;
    case OP_READDIR: do_readdir(t, &r); break;
    case OP_RELEASE: case OP_RELEASEDIR: do_release(t, &r); break;
    case OP_FSYNC: do_fsync(t, &r); break;
    case OP_FSYNCDIR: case OP_FLUSH: break;
    case OP_STATFS: do_statfs(t, &r); break;
    case OP_GETXATTR: do_getxattr(t, &r, 0); break;
    case OP_LISTXATTR: do_getxattr(t, &r, 1); break;
    case OP_SETXATTR: do_setxattr(t, &r); break;
    case OP_REMOVEXATTR: do_removexattr(t, &r); break;
    case OP_LSEEK: do_lseek(t, &r); break;
    default: r.error = -38; break; /* ENOSYS */
    }
    if (r.error) t->errors++;
    if (t->log) {
        uint32_t off = op == OP_LOOKUP || op == OP_UNLINK || op == OP_RMDIR || op == OP_REMOVEXATTR || op == OP_SYMLINK ? 0
                       : op == OP_MKDIR || op == OP_GETXATTR || op == OP_RENAME || op == OP_LINK ? 8
                       : op == OP_CREATE ? 16 : op == OP_SETXATTR ? (t->init_flags & INIT_SETXATTR_EXT ? 16 : 8) : UINT32_MAX;
        const char *name = off != UINT32_MAX ? arg_str(&r, &off) : NULL;
        fprintf(stderr, "virtio-fs: %s node %llu%s%s%s -> %d (%u bytes) %.0f us\n", op_name(op), (unsigned long long)r.in.nodeid,
                name ? " '" : "", name ? name : "", name ? "'" : "", r.error, r.direct + r.outlen, (now_ns() - t0) / 1e3);
    }
    uint32_t written = 0;
    if (!r.no_reply) {
        uint32_t body = r.error ? 0 : r.direct + r.outlen;
        if (sizeof(OutHeader) + body > r.writable) {
            r.error = -34; /* ERANGE: the guest's buffer is too small */
            body = 0;
        }
        OutHeader oh = {.len = (uint32_t)sizeof oh + body, .error = r.error, .unique = r.in.unique};
        if (!r.error && r.outlen) hv_virtq_write(v, &q->e, sizeof oh + r.direct, r.out, r.outlen);
        hv_virtq_write(v, &q->e, 0, &oh, sizeof oh);
        written = oh.len;
    }
    free(r.arg);
    free(r.out);
    return written;
}

/* ---- the queues ---- */

static void *worker(void *opaque) {
    HvVirtioFs *f = opaque;
    /* A file kept only in the cloud (iCloud Drive and other providers' folders) is downloaded when the Mac reads it. */
    setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, IOPOL_MATERIALIZE_DATALESS_FILES_ON);
    for (;;) {
        pthread_mutex_lock(&f->mu);
        while (f->claimed == f->submitted) {
            if (f->stopping) {
                pthread_mutex_unlock(&f->mu);
                return NULL;
            }
            pthread_cond_wait(&f->cv, &f->mu);
        }
        HvVfsReq *q = &f->ring[f->claimed++ % HV_VFS_RING];
        f->inflight++;
        pthread_mutex_unlock(&f->mu);
        q->written = serve(f, q);
        if (f->timing) q->t_done = now_ns();
        pthread_mutex_lock(&f->mu);
        __atomic_store_n(&q->done, 1, __ATOMIC_RELEASE);
        f->inflight--;
        pthread_cond_broadcast(&f->cv);
        pthread_mutex_unlock(&f->mu);
        hv_machine_wake(f->vio.m);
    }
}

/* CPU thread: everything the driver made available goes to the workers, while the ring has room. */
static void notify(HvVirtio *v, int qi) {
    HvVirtioFs *f = v->dev;
    int any = 0;
    while (f->submitted - f->published < HV_VFS_RING) {
        HvVfsReq *q = &f->ring[f->submitted % HV_VFS_RING];
        int got = hv_virtq_pop(v, qi, &q->e);
        if (got < 0) {
            fprintf(stderr, "virtio-fs: broken request chain (%d segments seen), returning it empty\n", q->e.nseg);
            hv_virtq_push(v, qi, &q->e, 0);
            hv_virtio_interrupt(v);
            continue;
        }
        if (got == 0) break;
        q->q = qi;
        if (f->timing && f->t_pushed) f->sum_turn += now_ns() - f->t_pushed, f->t_pushed = 0;
        pthread_mutex_lock(&f->mu);
        f->submitted++;
        pthread_mutex_unlock(&f->mu);
        any = 1;
    }
    if (any) pthread_cond_broadcast(&f->cv);
}

void hv_virtio_fs_poll(HvVirtioFs *f) {
    if (!f) return;
    int any = 0;
    for (uint32_t i = f->published; i != f->submitted; i++) {
        HvVfsReq *q = &f->ring[i % HV_VFS_RING];
        if (q->pushed || !__atomic_load_n(&q->done, __ATOMIC_ACQUIRE)) continue;
        hv_virtq_push(&f->vio, q->q, &q->e, q->written);
        q->pushed = 1;
        any = 1;
        if (f->timing) {
            uint64_t now = now_ns();
            f->sum_deliver += now - q->t_done;
            f->t_pushed = now;
            if (++f->n_timed % 1000 == 0) {
                fprintf(stderr, "virtio-fs: last 1000 requests: %.0f us from done to the guest's queue, %.0f us until the guest's next request\n",
                        f->sum_deliver / 1e6, f->sum_turn / 1e6);
                f->sum_deliver = f->sum_turn = 0;
            }
        }
    }
    while (f->published != f->submitted && f->ring[f->published % HV_VFS_RING].pushed) {
        HvVfsReq *q = &f->ring[f->published % HV_VFS_RING];
        q->pushed = 0;
        __atomic_store_n(&q->done, 0, __ATOMIC_RELAXED);
        f->published++;
    }
    if (!any) return;
    hv_virtio_interrupt(&f->vio);
    if (f->vio.status & 4)
        for (int qi = 0; qi < f->vio.nq; qi++)
            if (f->vio.q[qi].enabled) notify(&f->vio, qi); /* requests that waited for room in the ring */
}

void hv_virtio_fs_stop(HvVirtioFs *f) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    f->stopping = 1;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
    for (int i = 0; i < f->workers_started; i++) pthread_join(f->worker[i], NULL);
    f->workers_started = 0;
}

int hv_virtio_fs_start(HvVirtioFs *f) {
    if (!f || f->workers_started) return 0;
    pthread_mutex_lock(&f->mu);
    f->stopping = 0;
    pthread_mutex_unlock(&f->mu);
    for (int i = 0; i < HV_VFS_WORKERS; i++) {
        if (pthread_create(&f->worker[i], NULL, worker, f) != 0) break;
        f->workers_started++;
    }
    return f->workers_started ? 0 : -1;
}

int hv_virtio_fs_idle(HvVirtioFs *f) {
    if (!f) return 1;
    hv_virtio_fs_poll(f);
    return !f->workers_started && f->published == f->submitted && !f->inflight;
}

/* ---- the table ---- */

static void table_clear(struct HvVfsTable *t) {
    pthread_mutex_lock(&t->mu);
    for (uint64_t i = 0; i < t->nhandles; i++) {
        Handle *h = t->handles[i];
        t->handles[i] = NULL;
        if (h && !--h->refs) handle_free(h); /* else the request still using it frees it */
    }
    for (uint64_t i = ROOT_ID + 1; i < t->next_id && i < t->cap; i++) {
        if (t->nodes[i]) {
            free(t->nodes[i]->name);
            free(t->nodes[i]);
            t->nodes[i] = NULL;
        }
    }
    if (t->buckets) memset(t->hash, 0, t->buckets * sizeof *t->hash);
    memset(t->tops, 0, sizeof t->tops);
    t->live = 0;
    Node *root = t->nodes[ROOT_ID];
    root->kids = 0;
    root->nlookup = 1;
    hash_add(t, root);
    pthread_mutex_unlock(&t->mu);
}

static const char *saved_folder;

void hv_virtio_fs_set_folder(const char *folder) {
    char real[PATH_MAX];
    char *copy = folder && realpath(folder, real) ? strdup(real) : NULL;
    free((char *)saved_folder);
    saved_folder = copy;
}

const char *hv_virtio_fs_folder(void) { return saved_folder; }

int hv_virtio_fs_add_folder(const char *name, const char *path) {
    char real[PATH_MAX];
    if (!name || bad_name(name) || strlen(name) > NAME_MAX) return -EINVAL;
    if (!path || !realpath(path, real)) return -errno;
    int fd = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        int e = errno;
        if (fd >= 0) close(fd);
        return -e;
    }
    pthread_mutex_lock(&extra_mu);
    /* The same folder again is nothing to do; the same path on a drive connected anew (another device number) is
       opened afresh. */
    int i = extra_by_name(name), same = i >= 0 && !strcmp(extras[i].path, real) &&
                                        extras[i].dev == (uint64_t)st.st_dev && extras[i].ino == st.st_ino;
    if (!same && i < 0 && nextras == MAX_EXTRA) {
        pthread_mutex_unlock(&extra_mu);
        close(fd);
        return -ENOSPC;
    }
    if (!same) {
        if (i < 0) i = nextras++;
        else close(extras[i].fd);
        extras[i] = (Extra){.serial = ++extra_serial, .fd = fd, .dev = (uint64_t)st.st_dev, .ino = st.st_ino};
        snprintf(extras[i].name, sizeof extras[i].name, "%s", name);
        snprintf(extras[i].path, sizeof extras[i].path, "%s", real);
    }
    pthread_mutex_unlock(&extra_mu);
    if (same) close(fd);
    else fprintf(stderr, "virtio-fs: %s shared as '%s' in the shared folder\n", real, name);
    return 0;
}

void hv_virtio_fs_remove_folder(const char *name) {
    pthread_mutex_lock(&extra_mu);
    int i = name ? extra_by_name(name) : -1;
    if (i >= 0) {
        close(extras[i].fd);
        memmove(extras + i, extras + i + 1, (size_t)(nextras - i - 1) * sizeof *extras);
        nextras--;
    }
    pthread_mutex_unlock(&extra_mu);
    if (i >= 0) fprintf(stderr, "virtio-fs: '%s' no longer shared\n", name);
}

HvVirtioFs *hv_virtio_fs_create(HvMachine *m, struct HvPcie *bus, const char *folder, const char *tag, int linux_guest) {
    int root = folder ? open(folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    struct stat st;
    if (root < 0 || fstat(root, &st)) {
        if (folder) fprintf(stderr, "virtio-fs: can't open %s (%s); no fast shared folder\n", folder, strerror(errno));
        if (root >= 0) close(root);
        return NULL;
    }
    HvVirtioFs *f = calloc(1, sizeof *f);
    struct HvVfsTable *t = calloc(1, sizeof *t);
    Node *n = calloc(1, sizeof *n);
    if (f) f->ring = calloc(HV_VFS_RING, sizeof *f->ring);
    if (!f || !t || !n || !f->ring) {
        if (f) free(f->ring);
        free(f), free(t), free(n);
        close(root);
        return NULL;
    }
    pthread_mutex_init(&t->mu, NULL);
    t->root = root;
    t->root_dev = (uint64_t)st.st_dev;
    t->linux_guest = linux_guest;
    t->log = getenv("HV_FS_LOG") && atoi(getenv("HV_FS_LOG"));
    t->nocache = getenv("HV_FS_CACHE") && !atoi(getenv("HV_FS_CACHE"));
    t->next_id = ROOT_ID;
    n->id = ROOT_ID, n->nlookup = 1, n->dev = (uint64_t)st.st_dev, n->ino = st.st_ino;
    node_put(t, n);
    hash_add(t, n);
    f->t = t;
    f->timing = t->log;
    HvVirtio *v = &f->vio;
    hv_virtio_init(v, m, 26, 0x018000, 2, 0); /* mass storage, other */
    v->dev = f;
    v->notify = notify;
    char tagbuf[36] = {0};
    strncpy(tagbuf, tag, sizeof tagbuf);
    memcpy(v->config, tagbuf, sizeof tagbuf);
    uint32_t queues = 1;
    memcpy(v->config + 36, &queues, 4);
    v->config_len = 40;
    pthread_mutex_init(&f->mu, NULL);
    pthread_cond_init(&f->cv, NULL);
    if (hv_virtio_fs_start(f)) {
        hv_virtio_fs_destroy(f);
        return NULL;
    }
    hv_pcie_attach(bus, &v->pci);
    if (!linux_guest) {
        m->shared_files = t;
        m->shared_birthtime = shared_birthtime;
    }
    fprintf(stderr, "virtio-fs: sharing %s as '%s'%s\n", folder, tagbuf, t->nocache ? " (reads and writes skip the host's cache)" : "");
    return f;
}

void hv_virtio_fs_destroy(HvVirtioFs *f) {
    if (!f) return;
    hv_virtio_fs_stop(f);
    struct HvVfsTable *t = f->t;
    HvMachine *m = f->vio.m;
    if (m && m->shared_files == t) {
        m->shared_birthtime = NULL;
        m->shared_files = NULL;
    }
    if (t) {
        table_clear(t);
        free(t->nodes[ROOT_ID]);
        free(t->nodes);
        free(t->hash);
        free(t->handles);
        close(t->root);
        pthread_mutex_destroy(&t->mu);
        free(t);
    }
    pthread_mutex_destroy(&f->mu);
    pthread_cond_destroy(&f->cv);
    free(f->ring);
    free(f);
}

/* ---- saving ----
   'VFS2', minor, init flags, next id, node count, then each node {id, parent, nlookup, dev, ino, name length, name,
   added folder (1 byte)}, handle count, then each handle {fh, node, flags, dir}. 'VFS1' (build 192) has no added
   folder byte. An added folder's node finds its folder again by name. */

typedef struct { uint8_t *p; size_t n, at; } Buf;

static void put(Buf *b, const void *x, size_t k) {
    if (b->p && b->at + k <= b->n) memcpy(b->p + b->at, x, k);
    b->at += k;
}

static int get(Buf *b, void *x, size_t k) {
    if (b->at + k > b->n) return -1;
    memcpy(x, b->p + b->at, k);
    b->at += k;
    return 0;
}

size_t hv_virtio_fs_state(HvVirtioFs *f, uint8_t *buf, size_t n) {
    if (!f) return 0;
    struct HvVfsTable *t = f->t;
    Buf b = {buf, n, 0};
    pthread_mutex_lock(&t->mu);
    uint64_t count = 0, hcount = 0;
    for (uint64_t i = ROOT_ID + 1; i < t->next_id; i++) count += t->nodes[i] != NULL;
    for (uint64_t i = 0; i < t->nhandles; i++) hcount += t->handles[i] != NULL;
    put(&b, "VFS2", 4);
    put(&b, &t->minor, 4);
    put(&b, &t->init_flags, 4);
    put(&b, &t->next_id, 8);
    put(&b, &count, 8);
    for (uint64_t i = ROOT_ID + 1; i < t->next_id; i++) {
        Node *x = t->nodes[i];
        if (!x) continue;
        uint32_t k = (uint32_t)strlen(x->name);
        put(&b, &x->id, 8), put(&b, &x->parent, 8), put(&b, &x->nlookup, 8), put(&b, &x->dev, 8), put(&b, &x->ino, 8);
        uint8_t top = x->extra != 0;
        put(&b, &k, 4), put(&b, x->name, k), put(&b, &top, 1);
    }
    put(&b, &hcount, 8);
    for (uint64_t i = 0; i < t->nhandles; i++) {
        Handle *h = t->handles[i];
        if (!h) continue;
        uint64_t fh = i + 1;
        int32_t flags = h->flags, dir = h->dir;
        put(&b, &fh, 8), put(&b, &h->node, 8), put(&b, &flags, 4), put(&b, &dir, 4);
    }
    pthread_mutex_unlock(&t->mu);
    return b.at;
}

int hv_virtio_fs_set_state(HvVirtioFs *f, const uint8_t *buf, size_t n) {
    if (!f) return n ? -1 : 0;
    struct HvVfsTable *t = f->t;
    table_clear(t);
    Buf b = {(uint8_t *)buf, n, 0};
    char magic[4];
    uint64_t next = 0, count = 0, hcount = 0;
    uint32_t minor = 0, flags = 0;
    if (get(&b, magic, 4) || (memcmp(magic, "VFS1", 4) && memcmp(magic, "VFS2", 4)) || get(&b, &minor, 4) || get(&b, &flags, 4) || get(&b, &next, 8) ||
        get(&b, &count, 8) || next < ROOT_ID + 1 || count >= next)
        return -1;
    pthread_mutex_lock(&t->mu);
    t->minor = minor, t->init_flags = flags;
    int bad = 0;
    for (uint64_t i = 0; i < count && !bad; i++) {
        Node *x = calloc(1, sizeof *x);
        uint32_t k = 0;
        if (!x || get(&b, &x->id, 8) || get(&b, &x->parent, 8) || get(&b, &x->nlookup, 8) || get(&b, &x->dev, 8) ||
            get(&b, &x->ino, 8) || get(&b, &k, 4) || k > NAME_MAX || b.at + k > b.n || x->id <= ROOT_ID || x->id >= next ||
            !(x->name = calloc(1, k + 1))) {
            if (x) free(x->name);
            free(x);
            bad = 1;
            break;
        }
        get(&b, x->name, k);
        uint8_t top = 0;
        if ((magic[3] == '2' && get(&b, &top, 1)) || node_get(t, x->id) || node_put(t, x)) {
            free(x->name);
            free(x);
            bad = 1;
            break;
        }
        if (!top) {
            hash_add(t, x);
            continue;
        }
        x->extra = extra_named(x->name);
        if (!x->extra) x->extra = EXTRA_GONE; /* not shared now: gone */
        for (int j = 0; j < TOPS && x->extra != EXTRA_GONE; j++)
            if (!t->tops[j].serial) {
                t->tops[j].serial = x->extra, t->tops[j].node = x->id;
                break;
            }
    }
    if (t->next_id < next) {
        Node probe = {.id = next - 1};
        if (node_put(t, &probe)) bad = 1; /* room for every id up to next */
        else t->nodes[next - 1] = NULL, t->next_id = next;
    }
    /* Parents counted, now that all are back (a parent may come after its child). */
    for (uint64_t i = ROOT_ID + 1; !bad && i < t->next_id; i++) {
        Node *x = t->nodes[i], *p = x ? node_get(t, x->parent) : NULL;
        if (x && !p) bad = 1;
        else if (x) p->kids++;
    }
    pthread_mutex_unlock(&t->mu);
    if (bad || get(&b, &hcount, 8)) {
        table_clear(t);
        return -1;
    }
    for (uint64_t i = 0; i < hcount; i++) {
        uint64_t fh = 0, node = 0;
        int32_t hflags = 0, dir = 0;
        if (get(&b, &fh, 8) || get(&b, &node, 8) || get(&b, &hflags, 4) || get(&b, &dir, 4) || !fh || fh > (1u << 24)) {
            table_clear(t);
            return -1;
        }
        Handle *h = calloc(1, sizeof *h);
        if (!h) {
            table_clear(t);
            return -1;
        }
        h->node = node, h->fd = -1, h->flags = hflags, h->dir = dir, h->refs = 1;
        pthread_mutex_lock(&t->mu);
        if (fh > t->nhandles) {
            uint64_t nn = t->nhandles ? t->nhandles : 64;
            while (nn < fh) nn *= 2;
            Handle **a = realloc(t->handles, nn * sizeof *a);
            if (a) {
                memset(a + t->nhandles, 0, (nn - t->nhandles) * sizeof *a);
                t->handles = a, t->nhandles = nn;
            }
        }
        int ok = fh <= t->nhandles && !t->handles[fh - 1];
        if (ok) t->handles[fh - 1] = h;
        pthread_mutex_unlock(&t->mu);
        if (!ok) {
            free(h);
            table_clear(t);
            return -1;
        }
    }
    return b.at == b.n ? 0 : -1;
}
