#include "disk/partitions.h"
#include "fs/vfs.h"
#include "gconsole.h"
#include "cpu/time.h"
#include "kernel.h"
#include "mm/pmm.h"
#include "scheduler/scheduler.h"
#include "syscall/xorgtrace.h"
#include "sys/mman.h"
#include <scheduler/spinlock.h>
#include <fs/ext4_vfs.h>
#include <fs/lwext4/ext4.h>
#include <fs/lwext4/ext4_blockdev.h>
#include <disk/block.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mm/malloc.h>
#include <errno.h>

typedef struct {
    char dev_name[32];
    char mp_name[16];
    char mount_path[16];
    uint64_t start_lba;
    bool used;
    struct ext4_blockdev bd;
    struct ext4_blockdev_iface iface;
} boldon_ext4_bdev_t;

typedef struct {
    ext4_file file;
    bool is_dir;
    ext4_dir dir;
} ext4_vfs_handle_t;

static boldon_ext4_bdev_t g_ext4_bdevs[4];
static int g_ext4_count = 0;

static vfs_file_ops_t g_ext4_file_ops;
static vfs_node_ops_t g_ext4_node_ops;
static vfs_fs_type_t g_ext4_fs_type;

static spinlock_t ext4_lock_guard = SPINLOCK_INIT;
static spinlock_t ext4_lock_fallback = SPINLOCK_INIT;
static thread_t *ext4_lock_owner;
static uint32_t ext4_lock_depth;
/* Diagnostic only: who owns the lwext4 lock, not proof of why they are stuck. */
static uint64_t ext4_owner_pid;
static uint64_t ext4_owner_tid;
static unsigned ext4_wait_prints;
/* The active block operation is a diagnostic snapshot, never a lock state. */
static uint32_t ext4_io_kind; /* 0=none, 1=read, 2=write */
static uint64_t ext4_io_lba;
static uint32_t ext4_io_sectors;

static void ext4_os_lock(void) {
    thread_t *self = get_current_thread();
    if (!self) {
        spin_lock(&ext4_lock_fallback);
        return;
    }

    uint64_t wait_start = 0;
    bool reported = false;
    for (;;) {
        uint64_t flags;
        spin_lock_irqsave(&ext4_lock_guard, &flags);
        if (ext4_lock_owner == self) {
            ext4_lock_depth++;
            spin_unlock_irqrestore(&ext4_lock_guard, flags);
            return;
        }
        if (!ext4_lock_owner) {
            process_t *p = get_current_process();
            ext4_lock_owner = self;
            ext4_lock_depth = 1;
            ext4_owner_pid = p ? p->pid : 0;
            ext4_owner_tid = self->tid;
            spin_unlock_irqrestore(&ext4_lock_guard, flags);
            return;
        }
        /* Snapshot under the guard; never print or yield while holding it. */
        uint64_t owner_pid = ext4_owner_pid;
        uint64_t owner_tid = ext4_owner_tid;
        uint32_t depth = ext4_lock_depth;
        spin_unlock_irqrestore(&ext4_lock_guard, flags);

        uint64_t now = get_monotonic_ms();
        if (!wait_start) wait_start = now ? now : 1;
        if (!reported && now >= wait_start && now - wait_start >= 2000) {
            reported = true;
            if (__atomic_fetch_add(&ext4_wait_prints, 1, __ATOMIC_RELAXED) < 12) {
                process_t *p = get_current_process();
                console_print_string("[EXT4WAIT] pid=");
                console_print_num(p ? p->pid : 0);
                console_print_string(" tid=");
                console_print_num(self->tid);
                console_print_string(" owner_pid=");
                console_print_num(owner_pid);
                console_print_string(" owner_tid=");
                console_print_num(owner_tid);
                console_print_string(" depth=");
                console_print_num(depth);
                uint32_t io = __atomic_load_n(&ext4_io_kind, __ATOMIC_ACQUIRE);
                console_print_string(" io=");
                console_print_num(io);
                if (io) {
                    console_print_string(" lba=");
                    console_print_num(__atomic_load_n(&ext4_io_lba, __ATOMIC_RELAXED));
                    console_print_string(" sectors=");
                    console_print_num(__atomic_load_n(&ext4_io_sectors, __ATOMIC_RELAXED));
                }
                console_print_string("\n");
            }
        }
        schedule_yield();
    }
}

static void ext4_os_unlock(void) {
    thread_t *self = get_current_thread();
    if (!self) {
        spin_unlock(&ext4_lock_fallback);
        return;
    }

    uint64_t flags;
    spin_lock_irqsave(&ext4_lock_guard, &flags);
    if (ext4_lock_owner == self) {
        if (ext4_lock_depth > 1) {
            ext4_lock_depth--;
        } else {
            ext4_lock_depth = 0;
            ext4_lock_owner = NULL;
        }
    }
    spin_unlock_irqrestore(&ext4_lock_guard, flags);
}

static const struct ext4_lock ext4_os_locks = {
    ext4_os_lock,
    ext4_os_unlock
};

static int boldon_ext4_open(struct ext4_blockdev *bdev) {
    (void)bdev;
    return EOK;
}

static int boldon_ext4_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt) {
    boldon_ext4_bdev_t *dev = (boldon_ext4_bdev_t *)bdev->bdif->p_user;

    uint32_t sectors_per_block = bdev->bdif->ph_bsize / 512;
    if (sectors_per_block == 0) sectors_per_block = 1;

    uint64_t lba = dev->start_lba + (blk_id * sectors_per_block);
    uint32_t sectors = blk_cnt * sectors_per_block;

    __atomic_store_n(&ext4_io_lba, lba, __ATOMIC_RELAXED);
    __atomic_store_n(&ext4_io_sectors, sectors, __ATOMIC_RELAXED);
    __atomic_store_n(&ext4_io_kind, 1, __ATOMIC_RELEASE);
    int rc = block_read(dev->dev_name, lba, sectors, buf);
    __atomic_store_n(&ext4_io_kind, 0, __ATOMIC_RELEASE);
    return rc == 0 ? EOK : EIO;
}

static int boldon_ext4_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt) {
    boldon_ext4_bdev_t *dev = (boldon_ext4_bdev_t *)bdev->bdif->p_user;

    uint32_t sectors_per_block = bdev->bdif->ph_bsize / 512;
    if (sectors_per_block == 0) sectors_per_block = 1;

    uint64_t lba = dev->start_lba + (blk_id * sectors_per_block);
    uint32_t sectors = blk_cnt * sectors_per_block;

    __atomic_store_n(&ext4_io_lba, lba, __ATOMIC_RELAXED);
    __atomic_store_n(&ext4_io_sectors, sectors, __ATOMIC_RELAXED);
    __atomic_store_n(&ext4_io_kind, 2, __ATOMIC_RELEASE);
    int rc = block_write(dev->dev_name, lba, sectors, (void *)buf);
    __atomic_store_n(&ext4_io_kind, 0, __ATOMIC_RELEASE);
    return rc == 0 ? EOK : EIO;
}

static int boldon_ext4_close(struct ext4_blockdev *bdev) {
    (void)bdev;
    return EOK;
}

bool is_ext4_sector(const uint8_t *sb_buf) {
    uint16_t magic = *(uint16_t *)(sb_buf + 0x38);
    if (magic != 0xEF53) {
        return false;
    }
    return true;
}

static void get_lwext4_path(vfs_node_t *node, char *buf, size_t max_len) {
    if (!buf || max_len == 0) return;
    buf[0] = 0;
    if (!node) return;
    boldon_ext4_bdev_t *dev = node->mount ? node->mount->fs_data : NULL;
    const char *relative = node->name;
    if (!relative[0] || strcmp(relative, "/") == 0) relative = "";
    while (*relative == '/') relative++;

    const char *mount_path = dev && dev->mount_path[0] ? dev->mount_path : "/";
    size_t mount_len = strlen(mount_path);
    size_t relative_len = strlen(relative);
    if (mount_len + relative_len >= max_len) return;
    memcpy(buf, mount_path, mount_len);
    memcpy(buf + mount_len, relative, relative_len + 1);
}

static int ext4_join_path(const char *parent, const char *name,
                          char *out, size_t out_cap) {
    if (!parent || !name || !out || !out_cap) return -EINVAL;
    size_t parent_len = strlen(parent);
    while (parent_len > 1 && parent[parent_len - 1] == '/') parent_len--;
    bool root = parent_len == 1 && parent[0] == '/';
    int n;
    if (root) n = snprintf(out, out_cap, "/%s", name);
    else n = snprintf(out, out_cap, "%.*s/%s", (int)parent_len, parent, name);
    if (n < 0 || (size_t)n >= out_cap) return -ENAMETOOLONG;
    return 0;
}

static int ext4_store_relative_path(vfs_mount_t *mount, const char *path,
                                    char *out, size_t out_cap) {
    if (!path || !out || !out_cap) return -EINVAL;
    out[0] = 0;

    const char *mount_path = "/";
    if (mount && mount->fs_data) {
        boldon_ext4_bdev_t *dev = (boldon_ext4_bdev_t *)mount->fs_data;
        if (dev->mount_path[0]) mount_path = dev->mount_path;
    }
    size_t prefix_len = strlen(mount_path);
    if (strncmp(path, mount_path, prefix_len) != 0) return -EINVAL;

    const char *relative = path + prefix_len;
    while (*relative == '/') relative++;
    if (!*relative) return 0;

    size_t relative_len = strlen(relative);
    if (relative_len + 2 > out_cap) return -ENAMETOOLONG;
    out[0] = '/';
    memcpy(out + 1, relative, relative_len + 1);
    return 0;
}

static ext4_vfs_handle_t *ext4_ensure_handle(vfs_file_t *file) {
    if (!file || !file->node) return NULL;
    if (file->private_data) return (ext4_vfs_handle_t *)file->private_data;

    ext4_vfs_handle_t *h = malloc_alloc(sizeof(ext4_vfs_handle_t));
    if (!h) return NULL;
    memset(h, 0, sizeof(ext4_vfs_handle_t));

    char path[512];
    get_lwext4_path(file->node, path, sizeof(path));

    if (file->node->type == VFS_TYPE_DIR) {
        h->is_dir = true;
        int r = ext4_dir_open(&h->dir, path);
        if (r != EOK) {
            malloc_free(h);
            return NULL;
        }
    } else {
        h->is_dir = false;
        /* O_CREAT is not O_TRUNC. The VFS has already created missing
           files; opening an existing file must never discard its contents. */
        const char *mode = (file->flags & VFS_O_TRUNC) ? "w+" :
                           ((file->flags & (VFS_O_APPEND | VFS_O_WRITE)) ==
                            (VFS_O_APPEND | VFS_O_WRITE)) ? "a+" :
                           (file->flags & VFS_O_WRITE) ? "r+" : "r";
        int r = ext4_fopen(&h->file, path, mode);
        if (r != EOK) {
            /* Never disguise a failed write open as a successful read open. */
            malloc_free(h);
            return NULL;
        }
    }

    file->private_data = h;
    return h;
}

static int ext4_vfs_op_open(vfs_file_t *file) {
    /* Make truncation and open errors visible at open(2), not at the first
       later read/write, which might never happen. */
    return ext4_ensure_handle(file) ? 0 : -EIO;
}

static int ext4_vfs_op_read(vfs_file_t *file, void *buf, uint64_t count) {
    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h || h->is_dir) return -1;

    size_t bytes_read = 0;
    int r = ext4_fread(&h->file, buf, count, &bytes_read);
    if (r != EOK) return -1;

    file->offset = ext4_ftell(&h->file);
    return (int)bytes_read;
}

static int ext4_vfs_op_write(vfs_file_t *file, const void *buf, uint64_t count) {
    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h || h->is_dir) return -1;

    size_t bytes_written = 0;
    int r = ext4_fwrite(&h->file, buf, count, &bytes_written);
    if (r != EOK) return -1;

    char path[512];
    get_lwext4_path(file->node, path, sizeof(path));
    r = ext4_cache_flush(path);
    if (r != EOK) return -1;

    file->offset = ext4_ftell(&h->file);
    return (int)bytes_written;
}

static int ext4_vfs_op_close(vfs_file_t *file) {
    if (!file || !file->private_data) return 0;
    ext4_vfs_handle_t *h = (ext4_vfs_handle_t *)file->private_data;

    if (h->is_dir) {
        ext4_dir_close(&h->dir);
    } else {
        ext4_fclose(&h->file);
    }

    malloc_free(h);
    file->private_data = NULL;
    return 0;
}

static uint64_t ext4_vfs_op_lseek(vfs_file_t *file, int64_t offset, int whence) {
    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h || h->is_dir) return 0;

    int origin = SEEK_SET;
    if (whence == VFS_SEEK_CUR) origin = SEEK_CUR;
    if (whence == VFS_SEEK_END) origin = SEEK_END;

    ext4_fseek(&h->file, offset, origin);
    file->offset = ext4_ftell(&h->file);
    return file->offset;
}

static int ext4_vfs_op_readdir(vfs_file_t *file, vfs_dirent_t *dirent) {
    if (!file || !dirent) return -1;

    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h || !h->is_dir) return -1;

    const ext4_direntry *d = ext4_dir_entry_next(&h->dir);
    if (!d) return -1;

    strncpy(dirent->name, (const char *)d->name, d->name_length);
    dirent->name[d->name_length] = '\0';
    dirent->inode_num = d->inode;

    if (d->inode_type == EXT4_DE_DIR) {
        dirent->type = VFS_TYPE_DIR;
    } else if (d->inode_type == EXT4_DE_SYMLINK) {
        dirent->type = VFS_TYPE_SYMLINK;
    } else {
        dirent->type = VFS_TYPE_FILE;
    }

    dirent->size = 0;
    return 0;
}

static vfs_node_t *ext4_vfs_op_lookup(vfs_node_t *dir, const char *name) {
    if (!dir || !name) return NULL;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char target_path[512];
    if (ext4_join_path(parent_path, name, target_path, sizeof(target_path)) != 0)
        return NULL;

    uint32_t mode = 0;
    const char *p_path = target_path;
    int r = ext4_mode_get(p_path, &mode);

    if (r != EOK) return NULL;

    uint32_t ino = 0;
    uint64_t size = 0;
    struct ext4_inode stat_buf;
    if (ext4_raw_inode_fill(p_path, &ino, &stat_buf) == EOK) {
        size = ((uint64_t)stat_buf.size_hi << 32) | stat_buf.size_lo;
    }

    vfs_node_t *node = malloc_alloc(sizeof(vfs_node_t));
    if (!node) return NULL;
    memset(node, 0, sizeof(vfs_node_t));

    if (ext4_store_relative_path(dir->mount, target_path,
                                 node->name, sizeof(node->name)) != 0) {
        malloc_free(node);
        return NULL;
    }
    node->inode_num = ino;
    node->size = size;
    node->mode = mode;
    if (ext4_owner_get(p_path, &node->uid, &node->gid) != EOK) {
        malloc_free(node);
        return NULL;
    }
    node->refcount = 1;
    node->mount = dir->mount;
    node->ops = &g_ext4_node_ops;
    node->file_ops = &g_ext4_file_ops;

    uint16_t fmt = mode & 0xF000;
    if (fmt == 0x4000) node->type = VFS_TYPE_DIR;
    else if (fmt == 0xA000) node->type = VFS_TYPE_SYMLINK;
    else node->type = VFS_TYPE_FILE;

    return node;
}

/* truncate(2)/ftruncate(2) backend. lwext4 has no path based truncate, so
   open the target, resize the inode and refresh the cached VFS length. */
static int ext4_vfs_op_truncate(vfs_node_t *node, uint64_t length) {
    if (!node) return -EINVAL;
    if (node->type == VFS_TYPE_DIR) return -EISDIR;
    if (node->type != VFS_TYPE_FILE) return -EINVAL;

    char path[512];
    get_lwext4_path(node, path, sizeof(path));
    if (!path[0]) return -ENOENT;

    ext4_file f;
    int r = ext4_fopen(&f, path, "r+");
    if (r != EOK) return -EIO;

    r = ext4_ftruncate(&f, length);
    if (r != EOK) {
        ext4_fclose(&f);
        return -EIO;
    }

    /* ftruncate moves the current position to the new length when it was
       past EOF; report the on-disk size instead of guessing. */
    ext4_fclose(&f);

    node->size = length;
    ext4_cache_flush(path);
    return 0;
}

static int ext4_vfs_op_readlink(vfs_node_t *node, char *buf, uint64_t size) {
    if (!node || !buf) return -1;
    char path[512];
    get_lwext4_path(node, path, sizeof(path));

    size_t rsize = 0;
    int r = ext4_readlink(path, buf, size, &rsize);
    if (r != EOK) return -1;

    buf[rsize] = '\0';
    return (int)rsize;
}

static int ext4_vfs_op_stat(vfs_node_t *node, vfs_stat_t *st) {
    if (!node || !st) return -1;
    st->inode_num = node->inode_num;
    st->size = node->size;
    st->mode = node->mode;
    st->type = node->type;
    st->uid = node->uid;
    st->gid = node->gid;
    return 0;
}

static void trace_xorg_ext4_create(const char *stage, uint64_t detail,
                                   const char *path) {
    process_t *p = get_current_process();
    /* Ordinary Xorg open(O_CREAT) calls happen before the socket bind and
       used up the console budget. Only trace creation of the X11 socket path. */
    if (p && p->name && strcmp(p->name, "Xorg") == 0 &&
        path && strstr(path, "/.X11-unix/"))
        xorgtrace_stage(stage, p->pid, detail);
}

static int ext4_vfs_op_create(vfs_node_t *dir, const char *name, uint16_t mode, vfs_node_t **out_node) {
    if (!dir || !name || !out_node) return -1;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char target_path[512];
    if (ext4_join_path(parent_path, name, target_path, sizeof(target_path)) != 0)
        return -ENAMETOOLONG;

    ext4_file f;
    trace_xorg_ext4_create("bind.ext4.fopen", 0, target_path);
    /* A second process may create the name after VFS lookup. a+ avoids
       truncating that file; the old w+ silently destroyed its contents. */
    int r = ext4_fopen(&f, target_path, "a+");
    trace_xorg_ext4_create("bind.ext4.fopen.done", (uint64_t)(uint32_t)r, target_path);
    if (r != EOK) return -1;
    ext4_fclose(&f);

    trace_xorg_ext4_create("bind.ext4.mode", 0, target_path);
    r = ext4_mode_set(target_path, mode);
    trace_xorg_ext4_create("bind.ext4.mode.done", (uint64_t)(uint32_t)r, target_path);

    struct ext4_inode stat_buf;
    uint32_t ino = 0;
    trace_xorg_ext4_create("bind.ext4.inode", 0, target_path);
    r = ext4_raw_inode_fill(target_path, &ino, &stat_buf);
    trace_xorg_ext4_create("bind.ext4.inode.done", (uint64_t)(uint32_t)r, target_path);
    if (r != EOK) return -1;

    vfs_node_t *node = malloc_alloc(sizeof(vfs_node_t));
    if (!node) return -1;
    memset(node, 0, sizeof(vfs_node_t));

    if (ext4_store_relative_path(dir->mount, target_path,
                                 node->name, sizeof(node->name)) != 0) {
        malloc_free(node);
        return -ENAMETOOLONG;
    }
    node->inode_num = ino;
    node->size = 0;
    node->mode = mode;
    node->uid = stat_buf.uid;
    node->gid = stat_buf.gid;
    node->refcount = 1;
    node->type = VFS_TYPE_FILE;
    node->mount = dir->mount;
    node->ops = &g_ext4_node_ops;
    node->file_ops = &g_ext4_file_ops;

    *out_node = node;
    return 0;
}

static int ext4_vfs_op_mkdir(vfs_node_t *dir, const char *name, uint16_t mode) {
    if (!dir || !name) return -1;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char target_path[512];
    if (ext4_join_path(parent_path, name, target_path, sizeof(target_path)) != 0)
        return -ENAMETOOLONG;

    int r = ext4_dir_mk(target_path);
    if (r != EOK) return -1;

    ext4_mode_set(target_path, mode | 0x4000);
    return 0;
}

static int ext4_vfs_op_unlink(vfs_node_t *dir, const char *name) {
    if (!dir || !name) return -1;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char target_path[512];
    if (ext4_join_path(parent_path, name, target_path, sizeof(target_path)) != 0)
        return -ENAMETOOLONG;

    int r = ext4_fremove(target_path);
    return (r == EOK) ? 0 : -1;
}

static int ext4_vfs_op_rmdir(vfs_node_t *dir, const char *name) {
    if (!dir || !name) return -1;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char target_path[512];
    if (ext4_join_path(parent_path, name, target_path, sizeof(target_path)) != 0)
        return -ENAMETOOLONG;

    int r = ext4_dir_rm(target_path);
    return (r == EOK) ? 0 : -1;
}

static int ext4_vfs_op_symlink(vfs_node_t *dir, const char *name, const char *target) {
    if (!dir || !name || !target) return -1;

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char link_path[512];
    if (ext4_join_path(parent_path, name, link_path, sizeof(link_path)) != 0)
        return -ENAMETOOLONG;

    int r = ext4_fsymlink(target, link_path);
    return (r == EOK) ? 0 : -1;
}

static int ext4_vfs_op_link(vfs_node_t *dir, vfs_node_t *old_node, const char *name) {
    if (!dir || !old_node || !name) return -1;

    char old_path[512];
    get_lwext4_path(old_node, old_path, sizeof(old_path));

    char parent_path[512];
    get_lwext4_path(dir, parent_path, sizeof(parent_path));

    char new_path[512];
    if (ext4_join_path(parent_path, name, new_path, sizeof(new_path)) != 0)
        return -ENAMETOOLONG;

    int r = ext4_flink(old_path, new_path);
    return (r == EOK) ? 0 : -1;
}

static int ext4_vfs_op_rename(vfs_node_t *old_dir, const char *old_name,
                              vfs_node_t *new_dir, const char *new_name) {
    char from_parent[512], to_parent[512], from[512], to[512];
    get_lwext4_path(old_dir, from_parent, sizeof(from_parent));
    get_lwext4_path(new_dir, to_parent, sizeof(to_parent));
    if (ext4_join_path(from_parent, old_name, from, sizeof(from)) != 0 ||
        ext4_join_path(to_parent, new_name, to, sizeof(to)) != 0)
        return -ENAMETOOLONG;
    int r = ext4_frename(from, to);
    return r == EOK ? 0 : -r;
}

static int ext4_vfs_op_chmod(vfs_node_t *node, uint32_t mode) {
    if (!node) return -1;

    char path[512];
    get_lwext4_path(node, path, sizeof(path));

    int r = ext4_mode_set(path, mode);
    if (r != EOK) return -1;

    node->mode = mode;
    return 0;
}

static int ext4_vfs_op_getxattr(vfs_node_t *node, const char *name,
                                 void *buf, uint64_t size) {
    if (!node || !name || !buf || size > 0x7fffffffULL) return -EINVAL;
    char path[512];
    get_lwext4_path(node, path, sizeof(path));
    size_t actual = 0;
    int r = ext4_getxattr(path, name, strlen(name), buf, (size_t)size, &actual);
    if (r != EOK) return -r;
    return actual <= (size_t)size ? (int)actual : -ERANGE;
}

static int ext4_vfs_op_setxattr(vfs_node_t *node, const char *name,
                                const void *buf, uint64_t size) {
    if (!node || !name || !buf || size > 24) return -EINVAL;
    char path[512];
    get_lwext4_path(node, path, sizeof(path));
    int r = ext4_setxattr(path, name, strlen(name), buf, (size_t)size);
    return r == EOK ? 0 : -r;
}

static int ext4_vfs_op_removexattr(vfs_node_t *node, const char *name) {
    if (!node || !name) return -EINVAL;
    char path[512];
    get_lwext4_path(node, path, sizeof(path));
    int r = ext4_removexattr(path, name, strlen(name));
    return r == EOK ? 0 : -r;
}

static int ext4_vfs_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
    if (!node) return -1;

    char path[512];
    get_lwext4_path(node, path, sizeof(path));

    int r = ext4_owner_set(path, uid, gid);
    if (r != EOK) return -1;

    node->uid = uid;
    node->gid = gid;
    return 0;
}

static int ext4_vfs_op_ioctl(vfs_file_t *file, uint64_t request, void *arg) {
    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h) return -1;

    switch (request) {
        case 0x5413:
            if (arg) *(uint64_t *)arg = file->node->size;
            return 0;
        default:
            return -ENOTTY;
    }
}

static void *ext4_vfs_op_mmap(vfs_file_t *file, void *addr, uint64_t length, int prot, int flags, uint64_t offset) {
    ext4_vfs_handle_t *h = ext4_ensure_handle(file);
    if (!h || h->is_dir || length == 0) return MAP_FAILED;

    process_t *proc = get_current_process();
    if (!proc || !proc->pml4) return MAP_FAILED;

    uint64_t pages = (length + 4095) / 4096;
    uint64_t virt;

    if (!proc->mmap_base) proc->mmap_base = 0x5000000000ULL;

    if (addr && (flags & MAP_FIXED)) {
        virt = (uint64_t)addr;
        if (virt + pages * 4096 > proc->mmap_base) {
            proc->mmap_base = (virt + pages * 4096 + 0xFFF) & ~0xFFFULL;
        }
    } else if (addr) {
        virt = (uint64_t)addr;
    } else {
        virt = proc->mmap_base;
        proc->mmap_base += pages * 4096;
    }

    void *phys = pmm_alloc_pages(pages);
    if (!phys) return MAP_FAILED;

    uint64_t phys_addr = (uint64_t)phys;
    uint64_t hhdm = get_bootinfo().hhdm->offset;
    memset((void *)(phys_addr + hhdm), 0, pages * 4096);

    uint64_t vmm_flags = PTE_PRESENT | PTE_USER;
    if (prot & PROT_WRITE) vmm_flags |= PTE_WRITABLE;

    for (uint64_t i = 0; i < pages; i++) {
        vmm_map_page(proc->pml4, phys_addr + i * 4096, virt + i * 4096, vmm_flags);
    }

    ext4_fseek(&h->file, offset, SEEK_SET);
    size_t read_bytes = 0;
    ext4_fread(&h->file, (void *)(phys_addr + hhdm), length, &read_bytes);

    return (void *)virt;
}

vfs_mount_t *ext4_vfs_mount(const char *device, void *data) {
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (!g_ext4_bdevs[i].used) { slot = i; break; }
    }
    if (slot < 0) return NULL;

    uint64_t start_lba = (uint64_t)data;

    struct partition_table *part = get_partition_struct(device);
    if (!part) return NULL;

    int part_index = -1;
    for (uint32_t i = 0; i < part->count; i++) {
        if (part->parts[i].start_lba == start_lba) {
            part_index = i;
            break;
        }
    }

    if (part_index < 0) return NULL;

    boldon_ext4_bdev_t *dev = &g_ext4_bdevs[slot];
    memset(dev, 0, sizeof(*dev));
    dev->used = true;
    g_ext4_count++;

    strncpy(dev->dev_name, device, 31);
    dev->start_lba = start_lba;

    uint64_t blocks_count = part->parts[part_index].sector_count;

    dev->iface.open = boldon_ext4_open;
    dev->iface.bread = boldon_ext4_bread;
    dev->iface.bwrite = boldon_ext4_bwrite;
    dev->iface.close = boldon_ext4_close;
    dev->iface.ph_bsize = 512;
    dev->iface.ph_bcnt = blocks_count;
    dev->iface.p_user = dev;
    dev->iface.ph_bbuf = malloc_alloc(65536);

    dev->bd.bdif = &dev->iface;
    dev->bd.part_offset = 0;
    dev->bd.part_size = blocks_count * 512;

    snprintf(dev->mp_name, sizeof(dev->mp_name), "ext4_%d", slot + 1);
    snprintf(dev->mount_path, sizeof(dev->mount_path), "/.vfs_ext4_%d/", slot + 1);

    int r = ext4_device_register(&dev->bd, dev->mp_name);
    if (r != EOK) {
        dev->used = false;
        g_ext4_count--;
        return NULL;
    }

    r = ext4_mount(dev->mp_name, dev->mount_path, false);
    if (r != EOK) {
        ext4_device_unregister(dev->mp_name);
        dev->used = false;
        g_ext4_count--;
        return NULL;
    }
    (void)ext4_mount_setup_locks(dev->mount_path, &ext4_os_locks);
    /* Enable the on-disk journal so multi-metadata operations such as
       replace-rename can commit as one transaction. */
    r = ext4_journal_start(dev->mount_path);
    if (r != EOK) {
        ext4_umount(dev->mount_path);
        ext4_device_unregister(dev->mp_name);
        dev->used = false;
        g_ext4_count--;
        return NULL;
    }

    vfs_mount_t *mnt = malloc_alloc(sizeof(vfs_mount_t));
    if (!mnt) return NULL;

    vfs_node_t *root = malloc_alloc(sizeof(vfs_node_t));
    if (!root) {
        malloc_free(mnt);
        return NULL;
    }

    memset(root, 0, sizeof(vfs_node_t));
    strncpy(root->name, "", 255);
    root->inode_num = 2;
    root->type = VFS_TYPE_DIR;
    /* Path traversal checks search permission on the mount root before
       looking up its first component. Populate its on-disk credentials. */
    if (ext4_mode_get(dev->mount_path, &root->mode) != EOK ||
        ext4_owner_get(dev->mount_path, &root->uid, &root->gid) != EOK) {
        malloc_free(root);
        malloc_free(mnt);
        return NULL;
    }
    root->refcount = 1;
    root->mount = mnt;
    root->ops = &g_ext4_node_ops;
    root->file_ops = &g_ext4_file_ops;

    mnt->root = root;
    mnt->fs_data = dev;

    return mnt;
}

void ext4_vfs_init(void) {
    g_ext4_file_ops.open = ext4_vfs_op_open;
    g_ext4_file_ops.read = ext4_vfs_op_read;
    g_ext4_file_ops.write = ext4_vfs_op_write;
    g_ext4_file_ops.close = ext4_vfs_op_close;
    g_ext4_file_ops.lseek = ext4_vfs_op_lseek;
    g_ext4_file_ops.ioctl = ext4_vfs_op_ioctl;
    g_ext4_file_ops.readdir = ext4_vfs_op_readdir;
    g_ext4_file_ops.mmap = ext4_vfs_op_mmap;
    g_ext4_file_ops.truncate = ext4_vfs_op_truncate;

    g_ext4_node_ops.lookup = ext4_vfs_op_lookup;
    g_ext4_node_ops.create = ext4_vfs_op_create;
    g_ext4_node_ops.mkdir = ext4_vfs_op_mkdir;
    g_ext4_node_ops.unlink = ext4_vfs_op_unlink;
    g_ext4_node_ops.rmdir = ext4_vfs_op_rmdir;
    g_ext4_node_ops.symlink = ext4_vfs_op_symlink;
    g_ext4_node_ops.link = ext4_vfs_op_link;
    g_ext4_node_ops.rename = ext4_vfs_op_rename;
    g_ext4_node_ops.readlink = ext4_vfs_op_readlink;
    g_ext4_node_ops.stat = ext4_vfs_op_stat;
    g_ext4_node_ops.chmod = ext4_vfs_op_chmod;
    g_ext4_node_ops.chown = ext4_vfs_op_chown;
    g_ext4_node_ops.getxattr = ext4_vfs_op_getxattr;
    g_ext4_node_ops.setxattr = ext4_vfs_op_setxattr;
    g_ext4_node_ops.removexattr = ext4_vfs_op_removexattr;

    g_ext4_fs_type.mount = ext4_vfs_mount;
    g_ext4_fs_type.unmount = ext4_vfs_unmount;
    g_ext4_fs_type.name = "ext4";

    vfs_register_fs(&g_ext4_fs_type);
}

int ext4_vfs_unmount(vfs_mount_t *mnt) {
    if (!mnt || !mnt->fs_data) return 0;
    boldon_ext4_bdev_t *dev = (boldon_ext4_bdev_t *)mnt->fs_data;
    if (!dev->used) return 0;

    ext4_cache_flush(dev->mount_path);
    ext4_journal_stop(dev->mount_path);
    ext4_umount(dev->mount_path);
    ext4_device_unregister(dev->mp_name);

    if (dev->iface.ph_bbuf) {
        malloc_free(dev->iface.ph_bbuf);
        dev->iface.ph_bbuf = NULL;
    }
    dev->used = false;
    if (g_ext4_count > 0) g_ext4_count--;
    return 0;
}
