#include <fs/vfs.h>
#include <fs/inotify.h>
#include <sys/capability.h>
#include <mm/malloc.h>
#include <memory.h>
#include <gconsole.h>
#include <sys/mman.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <bootloader.h>
#include <scheduler/scheduler.h>
#include <scheduler/spinlock.h>
#include <kernel.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MAX_FS_TYPES 16
#define MAX_SYMLINK_DEPTH 8
#define MAX_MOUNTPOINTS 32

typedef struct {
    char path[256];
    char source_path[256];
    vfs_mount_t *mount;
    bool used;
} mountpoint_t;

static vfs_fs_type_t *fs_types[MAX_FS_TYPES];
static int fs_type_count;
static mountpoint_t mountpoints[MAX_MOUNTPOINTS];
static spinlock_t vfs_topology_lock = SPINLOCK_INIT;

static int canonicalize_path(const char *path, char *out, size_t cap);
static bool mount_route(const char *path, vfs_mount_t **mount,
                        char *source_path, size_t source_cap,
                        uint32_t *prefix_len);

/* Writable executables must not keep file-granted privileges after their
   contents change. Treat xattr I/O failures as a reason to refuse mutation. */
static int vfs_drop_file_caps(vfs_node_t *node) {
    if (!node || node->type != VFS_TYPE_FILE || !node->ops ||
        !node->ops->getxattr) return 0;
    uint8_t value[24];
    int len = node->ops->getxattr(node, "security.capability", value, sizeof(value));
    if (len == -ENODATA) return 0;
    if (len < 0) return len;
    if (!node->ops->removexattr) return -EOPNOTSUPP;
    int result = node->ops->removexattr(node, "security.capability");
    if (!result) inotify_vfs_event(node, IN_ATTRIB, NULL);
    return result == -ENODATA ? 0 : result;
}

void vfs_init(void) {
    memset(fs_types, 0, sizeof(fs_types));
    memset(mountpoints, 0, sizeof(mountpoints));
    fs_type_count = 0;
    vfs_topology_lock.locked = 0;
}

int vfs_register_fs(vfs_fs_type_t *fs) {
    if (!fs || !fs->name || !fs->mount) return -EINVAL;
    if (fs_type_count >= MAX_FS_TYPES) return -ENOSPC;
    fs_types[fs_type_count++] = fs;
    return 0;
}

static int mountpoint_add(const char *path, vfs_mount_t *mnt,
                          const char *source_path, bool replace) {
    char canonical[256];
    if (canonicalize_path(path, canonical, sizeof(canonical)) != 0) return -EINVAL;
    if (!source_path) source_path = "";
    while (*source_path == '/') source_path++;
    if (source_path[0] &&
        (((source_path[0] >= 'A' && source_path[0] <= 'Z') ||
          (source_path[0] >= 'a' && source_path[0] <= 'z')) && source_path[1] == ':'))
        return -EINVAL;
    if (strlen(source_path) >= sizeof(mountpoints[0].source_path)) return -ENAMETOOLONG;

    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    int slot = -1;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (mountpoints[i].used && strcmp(mountpoints[i].path, canonical) == 0) {
            if (!replace) {
                spin_unlock_irqrestore(&vfs_topology_lock, flags);
                return -EBUSY;
            }
            slot = i;
            break;
        }
        if (!mountpoints[i].used && slot < 0) slot = i;
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        return -ENOSPC;
    }
    memset(&mountpoints[slot], 0, sizeof(mountpoints[slot]));
    memcpy(mountpoints[slot].path, canonical, strlen(canonical) + 1);
    memcpy(mountpoints[slot].source_path, source_path, strlen(source_path) + 1);
    mountpoints[slot].mount = mnt;
    mountpoints[slot].used = true;
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return 0;
}

int vfs_mount_fs_at(const char *fs_name, const char *device,
                    const char *target, void *data) {
    if (!fs_name || !target || target[0] != '/') return -EINVAL;
    vfs_fs_type_t *fs = NULL;
    for (int i = 0; i < fs_type_count; i++) {
        if (strcmp(fs_types[i]->name, fs_name) == 0) {
            fs = fs_types[i];
            break;
        }
    }
    if (!fs) return -ENODEV;
    vfs_mount_t *mnt = fs->mount(device, data);
    if (!mnt) return -EIO;
    mnt->dead = false;
    mnt->read_only = false;
    mnt->open_refs = 0;
    mnt->unmount = fs->unmount;
    mnt->start_lba = (uint64_t)data;
    memset(mnt->device, 0, sizeof(mnt->device));
    memset(mnt->fs_name, 0, sizeof(mnt->fs_name));
    if (device) snprintf(mnt->device, sizeof(mnt->device), "%s", device);
    snprintf(mnt->fs_name, sizeof(mnt->fs_name), "%s", fs_name);
    if (canonicalize_path(target, mnt->path, sizeof(mnt->path)) != 0) {
        if (mnt->unmount) mnt->unmount(mnt);
        return -EINVAL;
    }
    if (mnt->root) mnt->root->mount = mnt;
    int rc = mountpoint_add(mnt->path, mnt, "", false);
    if (rc) {
        if (mnt->unmount) mnt->unmount(mnt);
        return rc;
    }
    return 0;
}

int vfs_bind_mountpoint_at(const char *path, vfs_mount_t *mount,
                           const char *source_path) {
    if (!path || !mount || !source_path || mount->dead) return -EINVAL;
    return mountpoint_add(path, mount, source_path, false);
}

vfs_mount_t *vfs_get_mount_at(const char *target) {
    if (!target) return NULL;
    char *normalized = normalize_path(target);
    if (!normalized || strlen(normalized) >= 256) {
        malloc_free(normalized);
        return NULL;
    }
    char canonical[256];
    memcpy(canonical, normalized, strlen(normalized) + 1);
    malloc_free(normalized);
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    vfs_mount_t *mount = NULL;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (mountpoints[i].used && strcmp(mountpoints[i].path, canonical) == 0) {
            mount = mountpoints[i].mount;
            break;
        }
    }
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return mount;
}

bool vfs_root_mounted(void) {
    return vfs_get_mount_at("/") != NULL;
}

int vfs_umount_at(const char *target) {
    if (!target) return -EINVAL;
    char *normalized = normalize_path(target);
    if (!normalized || strlen(normalized) >= 256) {
        malloc_free(normalized);
        return -EINVAL;
    }
    char canonical[256];
    memcpy(canonical, normalized, strlen(normalized) + 1);
    malloc_free(normalized);
    if (strcmp(canonical, "/") == 0) return -EBUSY;
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    vfs_mount_t *mnt = NULL;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (mountpoints[i].used && strcmp(mountpoints[i].path, canonical) == 0) {
            mnt = mountpoints[i].mount;
            break;
        }
    }
    if (!mnt) {
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        return -EINVAL;
    }
    bool primary = strcmp(mnt->path, canonical) == 0;
    if (!primary) {
        for (int i = 0; i < MAX_MOUNTPOINTS; i++)
            if (mountpoints[i].used && mountpoints[i].mount == mnt &&
                strcmp(mountpoints[i].path, canonical) == 0)
                memset(&mountpoints[i], 0, sizeof(mountpoints[i]));
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        return 0;
    }
    if (mnt->open_refs) {
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        return -EBUSY;
    }
    size_t parent_len = strlen(canonical);
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (!mountpoints[i].used || mountpoints[i].mount == mnt) continue;
        if (strncmp(mountpoints[i].path, canonical, parent_len) == 0 &&
            mountpoints[i].path[parent_len] == '/') {
            spin_unlock_irqrestore(&vfs_topology_lock, flags);
            return -EBUSY;
        }
    }
    __atomic_store_n(&mnt->dead, true, __ATOMIC_RELEASE);
    for (int i = 0; i < MAX_MOUNTPOINTS; i++)
        if (mountpoints[i].used && mountpoints[i].mount == mnt)
            memset(&mountpoints[i], 0, sizeof(mountpoints[i]));
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    inotify_vfs_unmount(mnt);
    if (mnt->unmount) mnt->unmount(mnt);
    return 0;
}

bool vfs_device_partition_mounted(const char *device, uint64_t start_lba) {
    if (!device) return false;
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    bool found = false;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        vfs_mount_t *mnt = mountpoints[i].mount;
        if (!mountpoints[i].used || !mnt || mnt->dead || strcmp(mnt->device, device)) continue;
        if (mnt->start_lba == start_lba) { found = true; break; }
    }
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return found;
}

int vfs_umount_device(const char *device) {
    if (!device) return -EINVAL;
    for (;;) {
        char target[256] = {0};
        size_t target_len = 0;
        bool root_match = false;
        uint64_t flags;
        spin_lock_irqsave(&vfs_topology_lock, &flags);
        for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
            vfs_mount_t *mnt = mountpoints[i].mount;
            if (!mountpoints[i].used || !mnt || strcmp(mnt->device, device) != 0) continue;
            if (strcmp(mountpoints[i].path, "/") == 0) {
                root_match = true;
                continue;
            }
            size_t len = strlen(mountpoints[i].path);
            if (len > target_len) {
                memcpy(target, mountpoints[i].path, len + 1);
                target_len = len;
            }
        }
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        if (!target[0]) return root_match ? -EBUSY : 0;
        int rc = vfs_umount_at(target);
        if (rc) return rc;
    }
}

uint32_t vfs_mount_count(void) {
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    uint32_t count = 0;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) if (mountpoints[i].used) count++;
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return count;
}

int vfs_mount_snapshot(uint32_t index, char *target, uint32_t target_cap,
                       char *device, uint32_t device_cap,
                       char *fs_name, uint32_t fs_cap, uint64_t *start_lba) {
    if (!target || !target_cap || !device || !device_cap || !fs_name || !fs_cap) return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    uint32_t seen = 0;
    mountpoint_t *mp = NULL;
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (mountpoints[i].used && seen++ == index) { mp = &mountpoints[i]; break; }
    }
    if (!mp || !mp->mount || mp->mount->dead) {
        spin_unlock_irqrestore(&vfs_topology_lock, flags);
        return -ENOENT;
    }
    snprintf(target, target_cap, "%s", mp->path);
    snprintf(device, device_cap, "%s", mp->mount->device);
    snprintf(fs_name, fs_cap, "%s", mp->mount->fs_name);
    if (start_lba) *start_lba = mp->mount->start_lba;
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return 0;
}

static bool mount_route(const char *path, vfs_mount_t **mount,
                        char *source_path, size_t source_cap,
                        uint32_t *prefix_len) {
    if (mount) *mount = NULL;
    if (source_path && source_cap) source_path[0] = 0;
    if (prefix_len) *prefix_len = 0;
    if (!path) return false;
    uint64_t flags;
    spin_lock_irqsave(&vfs_topology_lock, &flags);
    size_t best = 0;
    mountpoint_t *route = NULL;
    size_t path_len = strlen(path);
    for (int i = 0; i < MAX_MOUNTPOINTS; i++) {
        if (!mountpoints[i].used || !mountpoints[i].mount || mountpoints[i].mount->dead) continue;
        size_t len = strlen(mountpoints[i].path);
        bool match = len == 1 && mountpoints[i].path[0] == '/' ?
                     path[0] == '/' :
                     (len <= path_len && strncmp(path, mountpoints[i].path, len) == 0 &&
                      (path[len] == '/' || path[len] == '\0'));
        if (match && len >= best) { best = len; route = &mountpoints[i]; }
    }
    if (route) {
        if (mount) *mount = route->mount;
        if (source_path && source_cap)
            snprintf(source_path, source_cap, "%s", route->source_path);
        if (prefix_len) *prefix_len = (uint32_t)best;
    }
    spin_unlock_irqrestore(&vfs_topology_lock, flags);
    return route != NULL;
}

static int canonicalize_path(const char *path, char *out, size_t cap) {
    if (!path || !out || cap < 2 || path[0] != '/') return -EINVAL;
    size_t out_len = 1;
    out[0] = '/';
    out[1] = 0;
    const char *p = path;
    while (*p == '/') p++;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        while (*p == '/') p++;
        if (!len || (len == 1 && start[0] == '.')) continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (out_len > 1) {
                while (out_len > 1 && out[out_len - 1] != '/') out_len--;
                if (out_len > 1) out_len--;
                out[out_len] = 0;
            }
            continue;
        }
        if (out_len > 1) {
            if (out_len + 1 >= cap) return -ENAMETOOLONG;
            out[out_len++] = '/';
        }
        if (out_len + len >= cap) return -ENAMETOOLONG;
        memcpy(out + out_len, start, len);
        out_len += len;
        out[out_len] = 0;
    }
    return 0;
}

char *normalize_path(const char *path) {
    if (!path || !path[0]) return NULL;
    char absolute[512];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(absolute)) return NULL;
        memcpy(absolute, path, strlen(path) + 1);
    } else {
        process_t *p = get_current_process();
        const char *cwd = (p && p->cwd[0] == '/') ? p->cwd : "/";
        size_t cwd_len = strlen(cwd), path_len = strlen(path);
        if (cwd_len + path_len + 2 >= sizeof(absolute)) return NULL;
        memcpy(absolute, cwd, cwd_len);
        size_t at = cwd_len;
        if (!at || absolute[at - 1] != '/') absolute[at++] = '/';
        memcpy(absolute + at, path, path_len + 1);
    }
    char canonical[512];
    if (canonicalize_path(absolute, canonical, sizeof(canonical)) != 0) return NULL;
    char *norm = malloc_alloc(strlen(canonical) + 1);
    if (norm) memcpy(norm, canonical, strlen(canonical) + 1);
    return norm;
}

static bool compose_backing_path(const char *source, const char *visible,
                                 uint32_t prefix_len, char *out, size_t cap) {
    size_t source_len = strlen(source);
    const char *rest = visible + prefix_len;
    while (*rest == '/') rest++;
    if (source_len + (*rest ? 1 : 0) + strlen(rest) >= cap) return false;
    memcpy(out, source, source_len);
    size_t at = source_len;
    if (at && *rest) out[at++] = '/';
    memcpy(out + at, rest, strlen(rest) + 1);
    return true;
}

static vfs_node_t *vfs_resolve_path_options(const char *path, bool parent_only,
                                            char *last_component, bool nofollow_last) {
    if (!path) return NULL;
    char *norm = normalize_path(path);
    if (!norm) return NULL;

    vfs_mount_t *mnt = NULL;
    char source[256] = {0};
    uint32_t prefix_len = 0;
    if (!mount_route(norm, &mnt, source, sizeof(source), &prefix_len) ||
        !mnt || !mnt->root) {
        malloc_free(norm);
        return NULL;
    }
    char work[512];
    if (!compose_backing_path(source, norm, prefix_len, work, sizeof(work))) {
        malloc_free(norm);
        return NULL;
    }

    vfs_node_t *current = mnt->root;
    vfs_node_t *parents[256];
    uint32_t parent_count = 0;
    uint32_t symlink_count = 0;
    char *p = work;

    while (*p && current) {
        while (*p == '/') p++;
        if (!*p) break;
        char token[256];
        size_t t = 0;
        while (*p && *p != '/') {
            if (t == sizeof(token) - 1) { current = NULL; break; }
            token[t++] = *p++;
        }
        if (!current) break;
        token[t] = '\0';
        while (*p == '/') p++;

        process_t *caller = get_current_process();
        if (caller && !caller->is_kernel_process &&
            (current->type != VFS_TYPE_DIR ||
             vfs_check_access(current, caller->fsuid, caller->fsgid,
                              VFS_PERM_EXEC))) {
            current = NULL;
            break;
        }
        if (t == 1 && token[0] == '.') continue;
        if (t == 2 && token[0] == '.' && token[1] == '.') {
            if (parent_count) current = parents[--parent_count];
            continue;
        }
        if (parent_only && !*p) {
            if (last_component) memcpy(last_component, token, t + 1);
            malloc_free(norm);
            return current;
        }
        if (current->type != VFS_TYPE_DIR || !current->ops || !current->ops->lookup) {
            current = NULL;
            break;
        }
        vfs_node_t *next = current->ops->lookup(current, token);
        if (!next) { current = NULL; break; }
        if (next->type == VFS_TYPE_SYMLINK && !(nofollow_last && !*p)) {
            if (++symlink_count > MAX_SYMLINK_DEPTH || !next->ops || !next->ops->readlink) {
                current = NULL;
                break;
            }
            char target[512] = {0};
            int len = next->ops->readlink(next, target, sizeof(target) - 1);
            if (len <= 0 || len >= (int)sizeof(target) || target[0] == '\0') {
                current = NULL;
                break;
            }
            target[len] = '\0';
            if (target[0] == '/') {
                char *absolute = normalize_path(target);
                char abs_source[256] = {0};
                uint32_t abs_prefix = 0;
                vfs_mount_t *abs_mount = NULL;
                char replacement[512];
                if (!absolute ||
                    !mount_route(absolute, &abs_mount, abs_source, sizeof(abs_source), &abs_prefix) ||
                    !abs_mount || !abs_mount->root ||
                    !compose_backing_path(abs_source, absolute, abs_prefix,
                                          replacement, sizeof(replacement))) {
                    malloc_free(absolute);
                    current = NULL;
                    break;
                }
                mnt = abs_mount;
                current = mnt->root;
                parent_count = 0;
                size_t base = strlen(replacement), tail = strlen(p);
                char expanded[512];
                if (base + (base && tail ? 1 : 0) + tail >= sizeof(expanded)) {
                    malloc_free(absolute);
                    current = NULL;
                    break;
                }
                memcpy(expanded, replacement, base);
                if (base && tail) expanded[base++] = '/';
                memcpy(expanded + base, p, tail + 1);
                memcpy(work, expanded, base + tail + 1);
                p = work;
                malloc_free(absolute);
                continue;
            }
            size_t prefix = strlen(target), tail = strlen(p);
            char expanded[512];
            if (prefix + (prefix && tail ? 1 : 0) + tail >= sizeof(expanded)) {
                current = NULL;
                break;
            }
            memcpy(expanded, target, prefix);
            if (prefix && tail) expanded[prefix++] = '/';
            memcpy(expanded + prefix, p, tail + 1);
            memcpy(work, expanded, prefix + tail + 1);
            p = work;
            continue;
        }
        if (parent_count == sizeof(parents) / sizeof(parents[0])) {
            current = NULL;
            break;
        }
        parents[parent_count++] = current;
        current = next;
    }

    malloc_free(norm);
    return current;
}

vfs_node_t *vfs_resolve_path_ext(const char *path, bool parent_only, char *last_component) {
    return vfs_resolve_path_options(path, parent_only, last_component, false);
}

vfs_node_t *vfs_resolve_path(const char *path) {
    return vfs_resolve_path_options(path, false, NULL, false);
}

vfs_node_t *vfs_resolve_path_nofollow(const char *path) {
    return vfs_resolve_path_options(path, false, NULL, true);
}

vfs_node_t *vfs_resolve_path_ext_r(const char *path, bool parent_only, char *last_component, int depth) {
    (void)depth;
    return vfs_resolve_path_ext(path, parent_only, last_component);
}

int vfs_check_access(vfs_node_t *node, uint32_t uid, uint32_t gid, int req_perms) {
    process_t *p = get_current_process();
    if ((!p && uid == 0) ||
        (p && p->fsuid == uid &&
         (p->cap_effective & BOLDON_CAP_DAC_OVERRIDE))) {
        /* CAP_DAC_OVERRIDE does not execute a file without any x bit. */
        if (!(req_perms & VFS_PERM_EXEC) || (node->mode & 0111)) return 0;
    }
    int perms = 0;
    if (node->uid == uid) {
        perms = (node->mode >> 6) & 7;
    } else if (node->gid == gid) {
        perms = (node->mode >> 3) & 7;
    } else {
        perms = node->mode & 7;
    }
    if ((perms & req_perms) == req_perms) return 0;
    return -1;
}

vfs_file_t *vfs_open_node(vfs_node_t *node, uint32_t flags) {
    if (!node || __atomic_load_n(&node->dead, __ATOMIC_ACQUIRE)) return NULL;
    if ((flags & VFS_O_TRUNC) && vfs_drop_file_caps(node)) return NULL;

    /* Pin the vnode while the open file description exists. Device removal
       can hide it from lookup immediately, but cannot recycle its slot while
       a descriptor still refers to it. Recheck after pinning to close the
       lookup/unregister race. */
    __atomic_add_fetch(&node->open_refs, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&node->dead, __ATOMIC_ACQUIRE)) {
        __atomic_sub_fetch(&node->open_refs, 1, __ATOMIC_RELEASE);
        return NULL;
    }

    /* Serialize mount pinning with detach/unmount: a dead mount may be freed
       immediately after it is removed from the topology. */
    uint64_t mount_flags;
    spin_lock_irqsave(&vfs_topology_lock, &mount_flags);
    vfs_mount_t *mount = node->mount;
    if (mount && __atomic_load_n(&mount->dead, __ATOMIC_ACQUIRE)) {
        spin_unlock_irqrestore(&vfs_topology_lock, mount_flags);
        __atomic_sub_fetch(&node->open_refs, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    if (mount) __atomic_add_fetch(&mount->open_refs, 1, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&vfs_topology_lock, mount_flags);

    vfs_file_t *file = malloc_alloc(sizeof(vfs_file_t));
    if (!file) {
        if (mount) __atomic_sub_fetch(&mount->open_refs, 1, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&node->open_refs, 1, __ATOMIC_RELEASE);
        return NULL;
    }

    memset(file, 0, sizeof(vfs_file_t));
    file->node = node;
    file->flags = flags;
    file->offset = (flags & VFS_O_APPEND) ? node->size : 0;
    file->refcount = 1;
    file->node_pinned = true;
    file->mount_pinned = mount != NULL;
    file->mount = mount;

    if (file->node->file_ops && file->node->file_ops->open) {
        if (file->node->file_ops->open(file) < 0) {
            if (file->mount_pinned)
                __atomic_sub_fetch(&file->mount->open_refs, 1, __ATOMIC_RELEASE);
            __atomic_sub_fetch(&node->open_refs, 1, __ATOMIC_RELEASE);
            malloc_free(file);
            return NULL;
        }
    }

    if ((flags & VFS_O_TRUNC) && node->size > 0 && node->file_ops && node->file_ops->write) {
        node->size = 0;
        inotify_vfs_event(node, IN_MODIFY, NULL);
    }
    inotify_vfs_event(node, IN_OPEN, NULL);
    return file;
}

vfs_file_t *vfs_open(const char *path, uint32_t flags) {
    vfs_node_t *node = vfs_resolve_path(path);
    if (!node && (flags & VFS_O_CREAT)) {
        char filename[256];
        process_t *p = get_current_process();
        uint32_t mode = 0644 & ~((p && p->umask) ? p->umask : 0u);
        vfs_node_t *parent = vfs_resolve_path_ext(path, true, filename);
        if (parent && parent->ops && parent->ops->create) {
            if (parent->ops->create(parent, filename, (uint16_t)mode, &node) == 0 && node) {
                inotify_vfs_event(parent, IN_CREATE, filename);
            }
        }
    }

    return vfs_open_node(node, flags);
}

int vfs_fd_install(process_fd_table_t *table, vfs_file_t *file, int min_fd,
                   uint8_t flags) {
    if (!table || !file) return -EINVAL;
    if (min_fd < 0) min_fd = 0;
    if (min_fd >= VFS_MAX_FD) return -EMFILE;
    for (int fd = min_fd; fd < VFS_MAX_FD; fd++) {
        if (table->fds[fd]) continue;
        table->fds[fd] = file;
        table->fd_flags[fd] = (uint8_t)(flags & VFS_FD_CLOEXEC);
        file->refcount++;
        return fd;
    }
    return -EMFILE;
}

int vfs_fd_install_at(process_fd_table_t *table, int fd, vfs_file_t *file,
                      uint8_t flags) {
    if (!table || !file) return -EINVAL;
    if (fd < 0 || fd >= VFS_MAX_FD) return -EBADF;
    /* Replacing a slot drops the previous open file description. */
    if (table->fds[fd]) vfs_fd_release(table, fd);
    table->fds[fd] = file;
    table->fd_flags[fd] = (uint8_t)(flags & VFS_FD_CLOEXEC);
    file->refcount++;
    return fd;
}

int vfs_fd_release(process_fd_table_t *table, int fd) {
    if (!table) return -EINVAL;
    if (fd < 0 || fd >= VFS_MAX_FD) return -EBADF;
    vfs_file_t *file = table->fds[fd];
    if (!file) return -EBADF;
    table->fds[fd] = NULL;
    table->fd_flags[fd] = 0;
    return vfs_close(file);
}

int vfs_read(vfs_file_t *file, void *buf, uint64_t count) {
    if (!file || !file->node) return -EBADF;
    if (__atomic_load_n(&file->node->dead, __ATOMIC_ACQUIRE)) return -ENODEV;
    if (!file->node->file_ops || !file->node->file_ops->read)
        return -1;
    if (!(file->flags & VFS_O_READ)) return -EBADF;
    int result = file->node->file_ops->read(file, buf, count);
    if (result > 0) inotify_vfs_event(file->node, IN_ACCESS, NULL);
    return result;
}

int vfs_write(vfs_file_t *file, const void *buf, uint64_t count) {
    if (!file || !file->node) return -EBADF;
    if (__atomic_load_n(&file->node->dead, __ATOMIC_ACQUIRE)) return -ENODEV;
    if (!file->node->file_ops || !file->node->file_ops->write) return -EINVAL;
    vfs_node_t *node = file->node;
    if (!(file->flags & VFS_O_WRITE)) return -EBADF;
    if (count) {
        int drop = vfs_drop_file_caps(node);
        if (drop) return drop;
    }
    /* Dropping file capabilities may perform filesystem I/O and yield. Do
       not dispatch a write through a node that changed or disappeared while
       that work was in progress. Full concurrent-close safety also needs
       descriptor lifetime synchronization. */
    if (file->node != node || !node->file_ops || !node->file_ops->write)
        return -EBADF;
    int result = node->file_ops->write(file, buf, count);
    if (result > 0) inotify_vfs_event(node, IN_MODIFY, NULL);
    return result;
}

int vfs_readdir(vfs_file_t *file, vfs_dirent_t *dirent) {
    if (!file || !file->node || !dirent) return -EINVAL;
    if (__atomic_load_n(&file->node->dead, __ATOMIC_ACQUIRE)) return -ENODEV;
    if (file->has_pending_dirent) {
        *dirent = file->pending_dirent;
        file->has_pending_dirent = false;
        return 0;
    }
    if (!file->node->file_ops || !file->node->file_ops->readdir) return -1;
    return file->node->file_ops->readdir(file, dirent);
}

/* Put a record back so the next readdir() returns it again. Only one entry
   can be pending: callers push back at most the record they just consumed. */
void vfs_readdir_pushback(vfs_file_t *file, const vfs_dirent_t *dirent) {
    if (!file || !dirent) return;
    file->pending_dirent = *dirent;
    file->has_pending_dirent = true;
}

int vfs_close(vfs_file_t *file) {
    if (!file) return -1;

    if (file->refcount > 1) {
        file->refcount--;
        return 0;
    }

    if (file->node && file->node->type == VFS_TYPE_FILE)
        inotify_vfs_event(file->node,
            (file->flags & VFS_O_WRITE) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE, NULL);
    int res = 0;
    if (file->node && file->node->file_ops && file->node->file_ops->close) {
        res = file->node->file_ops->close(file);
    }
    if (file->mount_pinned && file->mount)
        __atomic_sub_fetch(&file->mount->open_refs, 1, __ATOMIC_RELEASE);
    if (file->node_pinned && file->node)
        __atomic_sub_fetch(&file->node->open_refs, 1, __ATOMIC_RELEASE);

    malloc_free(file);
    return res;
}

/* Linux SEEK_* values; SEEK_DATA/SEEK_HOLE only exist from 3.1 on. */
#ifndef SEEK_DATA
#define SEEK_DATA 3
#endif
#ifndef SEEK_HOLE
#define SEEK_HOLE 4
#endif

int64_t vfs_lseek(vfs_file_t *file, int64_t offset, int whence) {
    if (!file || !file->node) return -EBADF;

    /* Pipes, sockets and terminals have no seek offset. The Linux ABI
       reports ESPIPE instead of silently moving a byte counter. */
    if (file->node->type == VFS_TYPE_FIFO ||
        file->node->type == VFS_TYPE_SOCKET || file->node->type == VFS_TYPE_CHAR_DEV)
        return -ESPIPE;

    /* SEEK_DATA / SEEK_HOLE: this VFS allocates files densely, so every
       byte of an existing file is data and the only hole starts at EOF. */
    if (whence == 3 /* SEEK_DATA */) {
        if (offset < 0) return -ENXIO;
        if ((uint64_t)offset >= file->node->size) return -ENXIO;
        file->offset = (uint64_t)offset;
        return offset;
    }
    if (whence == 4 /* SEEK_HOLE */) {
        if (offset < 0) return -ENXIO;
        if ((uint64_t)offset > file->node->size) return -ENXIO;
        file->offset = file->node->size;
        return (int64_t)file->node->size;
    }
    if (whence < VFS_SEEK_SET || whence > VFS_SEEK_END) return -EINVAL;

    if (file->node->file_ops && file->node->file_ops->lseek) {
        return (int64_t)file->node->file_ops->lseek(file, offset, whence);
    }

    int64_t new_offset = (int64_t)file->offset;
    if (whence == VFS_SEEK_SET) new_offset = offset;
    else if (whence == VFS_SEEK_CUR) new_offset += offset;
    else if (whence == VFS_SEEK_END) new_offset = (int64_t)file->node->size + offset;

    if (new_offset < 0) return -EINVAL;

    file->offset = (uint64_t)new_offset;
    return new_offset;
}

int vfs_stat(const char *path, vfs_stat_t *st) {
    vfs_node_t *node = vfs_resolve_path(path);
    if (!node || !st) return -1;

    if (node->ops && node->ops->stat) {
        return node->ops->stat(node, st);
    }

    st->inode_num = node->inode_num;
    st->size = node->size;
    st->mode = node->mode;
    st->type = node->type;
    st->uid = node->uid;
    st->gid = node->gid;
    return 0;
}

int vfs_chmod(const char *path, uint32_t mode) {
    vfs_node_t *node = vfs_resolve_path(path);
    if (!node) return -1;
    int result = 0;
    if (node->ops && node->ops->chmod) result = node->ops->chmod(node, mode);
    else node->mode = mode;
    if (!result) inotify_vfs_event(node, IN_ATTRIB, NULL);
    return result;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid) {
    vfs_node_t *node = vfs_resolve_path(path);
    if (!node) return -1;
    int result = 0;
    if (node->ops && node->ops->chown) result = node->ops->chown(node, uid, gid);
    else { node->uid = uid; node->gid = gid; }
    if (!result) inotify_vfs_event(node, IN_ATTRIB, NULL);
    return result;
}

int vfs_copy_file(const char *src_path, const char *dst_path) {
    vfs_file_t *src = vfs_open(src_path, VFS_O_READ);
    if (!src) return -1;

    vfs_file_t *dst = vfs_open(dst_path, VFS_O_WRITE | VFS_O_CREAT | VFS_O_TRUNC);
    if (!dst) {
        vfs_close(src);
        return -2;
    }

    uint8_t *buffer = malloc_alloc(8192);
    if (!buffer) {
        vfs_close(src);
        vfs_close(dst);
        return -3;
    }

    int bytes = 0;
    while ((bytes = vfs_read(src, buffer, 8192)) > 0) {
        vfs_write(dst, buffer, bytes);
    }

    malloc_free(buffer);
    vfs_close(src);
    vfs_close(dst);
    return 0;
}

int vfs_mkdir(const char *path, uint32_t mode) {
    if (!path) return -EINVAL;

    vfs_node_t *existing = vfs_resolve_path(path);
    if (existing) return -EEXIST;

    char dirname[256] = {0};
    vfs_node_t *parent = vfs_resolve_path_ext(path, true, dirname);
    if (!parent) return -ENOENT;
    if (parent->type != VFS_TYPE_DIR) return -ENOTDIR;

    if (parent->ops && parent->ops->mkdir) {
        int result = parent->ops->mkdir(parent, dirname, mode);
        if (!result) inotify_vfs_event(parent, IN_CREATE | IN_ISDIR, dirname);
        return result;
    }

    return -EROFS;
}

int vfs_unlink(const char *path) {
    if (!path) return -EINVAL;

    vfs_node_t *node = vfs_resolve_path(path);
    if (!node) return -ENOENT;

    if (node->type == VFS_TYPE_DIR) return -EISDIR;

    char filename[256] = {0};
    vfs_node_t *parent = vfs_resolve_path_ext(path, true, filename);
    if (!parent) return -ENOENT;
    if (parent->type != VFS_TYPE_DIR) return -ENOTDIR;

    if (parent->ops && parent->ops->unlink) {
        int result = parent->ops->unlink(parent, filename);
        if (!result) {
            inotify_vfs_event(parent, IN_DELETE, filename);
            inotify_vfs_event(node, IN_DELETE_SELF, NULL);
        }
        return result;
    }

    return -EROFS;
}

int vfs_rmdir(const char *path) {
    if (!path) return -EINVAL;

    vfs_node_t *node = vfs_resolve_path(path);
    if (!node) return -ENOENT;
    if (node->type != VFS_TYPE_DIR) return -ENOTDIR;

    char filename[256] = {0};
    vfs_node_t *parent = vfs_resolve_path_ext(path, true, filename);
    if (!parent) return -ENOENT;

    if (parent->ops && parent->ops->rmdir) {
        int result = parent->ops->rmdir(parent, filename);
        if (!result) {
            inotify_vfs_event(parent, IN_DELETE | IN_ISDIR, filename);
            inotify_vfs_event(node, IN_DELETE_SELF, NULL);
        }
        return result;
    }

    return -EROFS;
}

int sys_open(process_fd_table_t *table, const char *path, uint32_t flags) {
    if (!table) return -EINVAL;
    /* Do not truncate through a read-only descriptor or with read-only DAC. */
    if ((flags & VFS_O_TRUNC) && !(flags & VFS_O_WRITE)) return -EACCES;
    
    int req_perms = 0;
    if (flags & VFS_O_READ) req_perms |= VFS_PERM_READ;
    if (flags & VFS_O_WRITE) req_perms |= VFS_PERM_WRITE;

    vfs_node_t *node = vfs_resolve_path(path);
    int created = 0;
    if (node && vfs_check_access(node, table->uid, table->gid, req_perms) != 0)
        return -EACCES;
    if (node && (flags & VFS_O_CREAT) && (flags & VFS_O_EXCL))
        return -EEXIST;
    if (!node && (flags & VFS_O_CREAT)) {
        char name[256];
        vfs_node_t *parent = vfs_resolve_path_ext(path, true, name);
        if (!parent) return -ENOENT;
        if (vfs_check_access(parent, table->uid, table->gid,
                             VFS_PERM_WRITE | VFS_PERM_EXEC) != 0)
            return -EACCES;
        created = 1;
    }

    vfs_file_t *file = vfs_open(path, flags);
    if (!file) return -ENOENT;
    if (created && file->node && file->node->mount && file->node->mount->read_only) {
        vfs_close(file);
        return -EROFS;
    }
    if (node && (flags & VFS_O_DIRECTORY) && node->type != VFS_TYPE_DIR) {
        vfs_close(file);
        return -ENOTDIR;
    }
    if (node && (flags & VFS_O_WRITE) && node->type == VFS_TYPE_DIR) {
        vfs_close(file);
        return -EISDIR;
    }

    int fd = vfs_fd_install(table, file, 0,
                            (flags & VFS_O_CLOEXEC) ? VFS_FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(file);
        return fd;
    }
    return fd;
}

int sys_read(process_fd_table_t *table, int fd, void *buf, uint64_t count) {
    if (!table || fd < 0 || fd >= VFS_MAX_FD || !table->fds[fd]) return -EBADF;
    return vfs_read(table->fds[fd], buf, count);
}

int sys_write(process_fd_table_t *table, int fd, const void *buf, uint64_t count) {
    if (!table || fd < 0 || fd >= VFS_MAX_FD || !table->fds[fd]) return -EBADF;
    return vfs_write(table->fds[fd], buf, count);
}

int sys_close(process_fd_table_t *table, int fd) {
    if (!table || fd < 0 || fd >= VFS_MAX_FD || !table->fds[fd]) return -EBADF;
    return vfs_fd_release(table, fd);
}

int vfs_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath || !target[0]) return -ENOENT;
    if (vfs_resolve_path_nofollow(linkpath)) return -EEXIST;

    char linkname[256] = {0};
    vfs_node_t *parent = vfs_resolve_path_ext(linkpath, true, linkname);
    if (!parent) return -ENOENT;
    if (parent->type != VFS_TYPE_DIR) return -ENOTDIR;
    if (!parent->ops || !parent->ops->symlink) return -EROFS;

    int result = parent->ops->symlink(parent, linkname, target);
    if (!result) inotify_vfs_event(parent, IN_CREATE, linkname);
    return result;
}

int vfs_readlink(const char *path, char *buf, uint64_t size) {
    if (!path || !buf) return -EINVAL;
    if (size == 0) return -EINVAL;

    vfs_node_t *node = vfs_resolve_path_nofollow(path);
    if (!node) return -ENOENT;
    if (node->type != VFS_TYPE_SYMLINK) return -EINVAL;
    if (!node->ops || !node->ops->readlink) return -EINVAL;

    int result = node->ops->readlink(node, buf, size);
    if (result < 0) return -EINVAL;
    return result;
}

/* Truncate through an open file description. The VFS only owns the cached
   length; the filesystem must perform the real allocation change. */
int vfs_truncate_node(vfs_node_t *node, uint64_t length) {
    if (!node) return -EBADF;
    if (node->type == VFS_TYPE_DIR) return -EISDIR;
    if (node->mount && node->mount->read_only) return -EROFS;
    if (!node->file_ops || !node->file_ops->truncate) return -EINVAL;

    int result = vfs_drop_file_caps(node);
    if (result) return result;
    result = node->file_ops->truncate(node, length);
    if (!result) inotify_vfs_event(node, IN_MODIFY, NULL);
    return result;
}

int vfs_link(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return -EINVAL;

    vfs_node_t *old_node = vfs_resolve_path(oldpath);
    if (!old_node) return -ENOENT;

    if (old_node->type == VFS_TYPE_DIR) return -EPERM;

    vfs_node_t *existing = vfs_resolve_path(newpath);
    if (existing) return -EEXIST;

    char filename[256] = {0};
    vfs_node_t *parent = vfs_resolve_path_ext(newpath, true, filename);
    if (!parent) return -ENOENT;
    if (parent->type != VFS_TYPE_DIR) return -ENOTDIR;

    if (parent->ops && parent->ops->link) {
        int result = parent->ops->link(parent, old_node, filename);
        if (!result) {
            inotify_vfs_event(parent, IN_CREATE, filename);
            inotify_vfs_event(old_node, IN_ATTRIB, NULL);
        }
        return result;
    }

    return -EROFS;
}

int vfs_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return -EINVAL;
    vfs_node_t *moved = vfs_resolve_path_nofollow(oldpath);
    if (strcmp(oldpath, newpath) == 0) return moved ? 0 : -ENOENT;
    if (!moved) return -ENOENT;
    char old_name[256] = {0}, new_name[256] = {0};
    vfs_node_t *from = vfs_resolve_path_ext(oldpath, true, old_name);
    vfs_node_t *to = vfs_resolve_path_ext(newpath, true, new_name);
    if (!from || !to) return -ENOENT;
    if (!old_name[0] || !new_name[0]) return -EINVAL;
    if (from->mount != to->mount) return -EXDEV;
    if (from->type != VFS_TYPE_DIR || to->type != VFS_TYPE_DIR)
        return -ENOTDIR;
    if (from == to && strcmp(old_name, new_name) == 0) return 0;
    /* Renaming a hardlink over another name of the same inode is a no-op.
       Never substitute unlink+rename for an atomic replacement. */
    vfs_node_t *existing = vfs_resolve_path_nofollow(newpath);
    if (existing) {
        if (existing->mount == moved->mount && existing->inode_num &&
            existing->inode_num == moved->inode_num) return 0;
        if (existing->type == VFS_TYPE_DIR && moved->type != VFS_TYPE_DIR)
            return -EISDIR;
        if (existing->type != VFS_TYPE_DIR && moved->type == VFS_TYPE_DIR)
            return -ENOTDIR;
    }
    if (!from->ops || !from->ops->rename) return -ENOSYS;
    int result = from->ops->rename(from, old_name, to, new_name);
    if (!result) {
        if (existing) inotify_vfs_event(existing, IN_DELETE_SELF, NULL);
        inotify_vfs_move(from, old_name, to, new_name, moved);
    }
    return result;
}

int vfs_fchmod(vfs_file_t *file, uint32_t mode) {
    if (!file || !file->node) return -EBADF;

    int result = 0;
    if (file->node->ops && file->node->ops->chmod)
        result = file->node->ops->chmod(file->node, mode);
    else file->node->mode = mode;
    if (!result) inotify_vfs_event(file->node, IN_ATTRIB, NULL);
    return result;
}

int vfs_setxattr(vfs_node_t *node, const char *name, const void *value, uint64_t size) {
    if (!node || !node->ops || !node->ops->setxattr) return -EOPNOTSUPP;
    if (node->mount && node->mount->read_only) return -EROFS;
    int result = node->ops->setxattr(node, name, value, size);
    if (!result) inotify_vfs_event(node, IN_ATTRIB, NULL);
    return result;
}

int vfs_removexattr(vfs_node_t *node, const char *name) {
    if (!node || !node->ops || !node->ops->removexattr) return -EOPNOTSUPP;
    if (node->mount && node->mount->read_only) return -EROFS;
    int result = node->ops->removexattr(node, name);
    if (!result) inotify_vfs_event(node, IN_ATTRIB, NULL);
    return result;
}


int sys_ioctl(process_fd_table_t *table, int fd, uint64_t request, void *arg) {
    if (!table || fd < 0 || fd >= VFS_MAX_FD || !table->fds[fd]) return -1;
    vfs_file_t *file = table->fds[fd];
    if (file->node && file->node->file_ops && file->node->file_ops->ioctl) {
        return file->node->file_ops->ioctl(file, request, arg);
    }
    return -1;
}

void *sys_mmap(process_fd_table_t *table, void *addr, uint64_t length,
               int prot, int flags, int fd, uint64_t offset) {
    process_t *proc = get_current_process();
    if (!proc || !proc->pml4 || length == 0) return MAP_FAILED;

    if (!(flags & MAP_ANONYMOUS) && fd >= 0 && fd < VFS_MAX_FD
        && table && table->fds[fd]) {
        vfs_file_t *file = table->fds[fd];
        if (file->node && file->node->file_ops && file->node->file_ops->mmap) {
            return file->node->file_ops->mmap(file, addr, length, prot, flags, offset);
        }
    }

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

    uint64_t vmm_flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE;

    void *phys = pmm_alloc_pages(pages);
    if (!phys) return MAP_FAILED;
    
    uint64_t phys_addr = (uint64_t)phys;
    uint64_t hhdm = get_bootinfo().hhdm->offset;
    memset((void *)(phys_addr + hhdm), 0, pages * 4096);

    for (uint64_t i = 0; i < pages; i++) {
        vmm_map_page(proc->pml4, phys_addr + i * 4096, virt + i * 4096, vmm_flags);
    }

    if (!(flags & MAP_ANONYMOUS) && fd >= 0 && fd < VFS_MAX_FD && table && table->fds[fd]) {
        vfs_file_t *file = table->fds[fd];
        vfs_lseek(file, offset, VFS_SEEK_SET);
        vfs_read(file, (void *)(phys_addr + hhdm), length);
    }

    return (void *)virt;
}