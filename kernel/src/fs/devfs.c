#include <fs/devfs.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <scheduler/spinlock.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#define MAX_DEVFS_NODES 256
#define MAX_DEVFS_DIRS  128
#define DEVFS_NAME_MAX  63

typedef struct {
    char name[DEVFS_NAME_MAX + 1];
    vfs_node_t node;
    bool used;
} devfs_node_entry_t;

typedef struct {
    char prefix[DEVFS_NAME_MAX + 1];
    vfs_node_t node;
    bool used;
} devfs_dir_entry_t;

static devfs_node_entry_t dev_nodes[MAX_DEVFS_NODES];
static devfs_dir_entry_t dev_dirs[MAX_DEVFS_DIRS];
static vfs_node_t devfs_root;
static vfs_mount_t *devfs_mount_instance;
static spinlock_t devfs_lock = SPINLOCK_INIT;

vfs_fs_type_t devfs_type;

/* Device registrations use paths relative to the devfs root; POSIX /dev/name
   spellings are accepted and normalized to that root-relative namespace. */
static int normalize_device_name(const char *name, char *out, size_t cap) {
    if (!name || !out || cap < 2) return -EINVAL;
    const char *p = name;
    if (strncmp(p, "/dev/", 5) == 0) p += 5;
    else if (strcmp(p, "/dev") == 0) return -EINVAL;
    while (*p == '/') p++;
    size_t len = strlen(p);
    if (!len || len >= cap) return -ENAMETOOLONG;
    if (p[len - 1] == '/') return -EINVAL;

    size_t component_len = 0;
    for (size_t i = 0; i <= len; i++) {
        char c = p[i];
        if (c == '\\' || (c && (unsigned char)c < 0x20)) return -EINVAL;
        if (c == '/' || c == '\0') {
            if (!component_len) return -EINVAL;
            if ((component_len == 1 && p[i - 1] == '.') ||
                (component_len == 2 && p[i - 2] == '.' && p[i - 1] == '.'))
                return -EINVAL;
            component_len = 0;
        } else {
            component_len++;
        }
    }
    memcpy(out, p, len + 1);
    return 0;
}

static bool path_child(const char *path, const char *prefix,
                       char *child, size_t child_cap, bool *is_dir) {
    size_t prefix_len = prefix ? strlen(prefix) : 0;
    const char *tail = path;
    if (prefix_len) {
        if (strncmp(path, prefix, prefix_len) != 0 || path[prefix_len] != '/')
            return false;
        tail = path + prefix_len + 1;
    }
    if (!*tail) return false;

    size_t len = 0;
    while (tail[len] && tail[len] != '/') len++;
    if (!len || len >= child_cap) return false;
    memcpy(child, tail, len);
    child[len] = 0;
    if (is_dir) *is_dir = tail[len] == '/';
    return true;
}

static uint64_t dir_inode(const char *prefix) {
    /* Deterministic inode numbers for synthetic directories. */
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; prefix[i]; i++) {
        h ^= (uint8_t)prefix[i];
        h *= 1099511628211ULL;
    }
    return (h & 0x3FFFFFFFFFFFFFFFULL) | 0x4000000000000000ULL;
}

static vfs_node_t *get_dir_locked(const char *prefix, const char *name) {
    for (int i = 0; i < MAX_DEVFS_DIRS; i++) {
        if (dev_dirs[i].used && strcmp(dev_dirs[i].prefix, prefix) == 0)
            return &dev_dirs[i].node;
    }
    for (int i = 0; i < MAX_DEVFS_DIRS; i++) {
        if (dev_dirs[i].used) continue;
        dev_dirs[i].used = true;
        strncpy(dev_dirs[i].prefix, prefix, sizeof(dev_dirs[i].prefix) - 1);
        vfs_node_t *node = &dev_dirs[i].node;
        memset(node, 0, sizeof(*node));
        strncpy(node->name, name, sizeof(node->name) - 1);
        node->type = VFS_TYPE_DIR;
        node->mode = 0755;
        node->inode_num = dir_inode(prefix);
        node->refcount = 1;
        node->mount = devfs_mount_instance;
        node->fs_data = dev_dirs[i].prefix;
        node->ops = devfs_root.ops;
        node->file_ops = devfs_root.file_ops;
        return node;
    }
    return NULL;
}

static vfs_node_t *devfs_vfs_lookup(vfs_node_t *dir_node, const char *name) {
    if (!dir_node || !name || !name[0] || strchr(name, '/')) return NULL;
    const char *prefix = dir_node->fs_data ? (const char *)dir_node->fs_data : "";
    size_t name_len = strlen(name);
    if (name_len > DEVFS_NAME_MAX || strchr(name, '\\')) return NULL;

    uint64_t flags;
    spin_lock_irqsave(&devfs_lock, &flags);

    /* Exact device leaf. A path whose remainder contains '/' is a directory,
       even if another registered node has the same leading component. */
    for (int i = 0; i < MAX_DEVFS_NODES; i++) {
        if (!dev_nodes[i].used) continue;
        char child[DEVFS_NAME_MAX + 1];
        bool is_dir;
        if (path_child(dev_nodes[i].name, prefix, child, sizeof(child), &is_dir) &&
            !is_dir && strcmp(child, name) == 0) {
            vfs_node_t *result = &dev_nodes[i].node;
            spin_unlock_irqrestore(&devfs_lock, flags);
            return result;
        }
    }

    /* Return an intermediate directory only when a registered descendant
       exists. Directories are stable cache objects, not stack temporaries. */
    char child_prefix[DEVFS_NAME_MAX + 1];
    int written = prefix[0]
        ? snprintf(child_prefix, sizeof(child_prefix), "%s/%s", prefix, name)
        : snprintf(child_prefix, sizeof(child_prefix), "%s", name);
    if (written < 0 || written > DEVFS_NAME_MAX) {
        spin_unlock_irqrestore(&devfs_lock, flags);
        return NULL;
    }
    bool found = false;
    for (int i = 0; i < MAX_DEVFS_NODES; i++) {
        if (dev_nodes[i].used && strncmp(dev_nodes[i].name, child_prefix, written) == 0 &&
            dev_nodes[i].name[written] == '/') {
            found = true;
            break;
        }
    }
    vfs_node_t *result = found ? get_dir_locked(child_prefix, name) : NULL;
    spin_unlock_irqrestore(&devfs_lock, flags);
    return result;
}

/* Readdir uses a stable ordinal cookie and derives the unique immediate-child
   set from registrations. It has no fixed-size "seen dirs" array and cannot
   emit the same synthesized directory repeatedly after that array fills. */
static int devfs_vfs_readdir(vfs_file_t *file, vfs_dirent_t *dent) {
    if (!file || !file->node || !dent) return -EINVAL;
    const char *prefix = file->node->fs_data ? (const char *)file->node->fs_data : "";
    uint64_t flags;
    spin_lock_irqsave(&devfs_lock, &flags);

    if (file->offset < 2) {
        memset(dent, 0, sizeof(*dent));
        bool parent_entry = file->offset == 1;
        strcpy(dent->name, parent_entry ? ".." : ".");
        const char *inode_path = prefix;
        char parent[DEVFS_NAME_MAX + 1];
        if (parent_entry) {
            size_t len = strlen(prefix);
            if (len) {
                while (len && prefix[len - 1] != '/') len--;
                if (len) len--;
                memcpy(parent, prefix, len);
                parent[len] = 0;
                inode_path = parent;
            } else {
                inode_path = "";
            }
        }
        dent->type = VFS_TYPE_DIR;
        dent->inode_num = inode_path[0] ? dir_inode(inode_path) : 1;
        file->offset++;
        spin_unlock_irqrestore(&devfs_lock, flags);
        return 0;
    }

    uint64_t ordinal = 0;
    uint64_t target_ordinal = file->offset - 2;
    for (int i = 0; i < MAX_DEVFS_NODES; i++) {
        if (!dev_nodes[i].used) continue;
        char child[DEVFS_NAME_MAX + 1];
        bool is_dir;
        if (!path_child(dev_nodes[i].name, prefix, child, sizeof(child), &is_dir)) continue;

        bool duplicate = false;
        for (int j = 0; j < i; j++) {
            if (!dev_nodes[j].used) continue;
            char earlier[DEVFS_NAME_MAX + 1];
            bool ignored;
            if (path_child(dev_nodes[j].name, prefix, earlier, sizeof(earlier), &ignored) &&
                strcmp(earlier, child) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        if (ordinal++ != target_ordinal) continue;

        memset(dent, 0, sizeof(*dent));
        strncpy(dent->name, child, sizeof(dent->name) - 1);
        dent->type = is_dir ? VFS_TYPE_DIR : dev_nodes[i].node.type;
        dent->inode_num = is_dir ? 0 : dev_nodes[i].node.inode_num;
        if (is_dir) {
            char full[DEVFS_NAME_MAX + 1];
            int n = prefix[0]
                ? snprintf(full, sizeof(full), "%s/%s", prefix, child)
                : snprintf(full, sizeof(full), "%s", child);
            dent->inode_num = (n >= 0 && n <= DEVFS_NAME_MAX)
                ? dir_inode(full) : 0;
        }
        dent->size = 0;
        file->offset++;
        spin_unlock_irqrestore(&devfs_lock, flags);
        return 0;
    }

    spin_unlock_irqrestore(&devfs_lock, flags);
    return -ENOENT;
}

static int devfs_readlink(vfs_node_t *node, char *buf, uint64_t size) {
    const char *target = node ? (const char *)node->fs_data : NULL;
    if (!target || !buf) return -EINVAL;
    size_t len = strlen(target);
    if (len > size) len = size;
    memcpy(buf, target, len);
    return (int)len;
}

static vfs_node_ops_t devfs_link_ops = { .readlink = devfs_readlink };
static vfs_node_ops_t devfs_dir_ops = { .lookup = devfs_vfs_lookup };
static vfs_file_ops_t devfs_dir_file_ops = { .readdir = devfs_vfs_readdir };

static vfs_mount_t *devfs_mount(const char *device, void *data) {
    (void)device;
    (void)data;
    vfs_mount_t *mnt = malloc_alloc(sizeof(vfs_mount_t));
    if (!mnt) return NULL;
    memset(mnt, 0, sizeof(*mnt));
    mnt->root = &devfs_root;
    devfs_mount_instance = mnt;
    devfs_root.mount = mnt;
    return mnt;
}

vfs_fs_type_t devfs_type = {
    .name = "devfs",
    .mount = devfs_mount
};

void devfs_vfs_init(void) {
    memset(dev_nodes, 0, sizeof(dev_nodes));
    memset(dev_dirs, 0, sizeof(dev_dirs));
    memset(&devfs_root, 0, sizeof(devfs_root));
    devfs_mount_instance = NULL;

    strcpy(devfs_root.name, "dev");
    devfs_root.type = VFS_TYPE_DIR;
    devfs_root.mode = 0755;
    devfs_root.refcount = 1;
    devfs_root.fs_data = "";
    devfs_root.ops = &devfs_dir_ops;
    devfs_root.file_ops = &devfs_dir_file_ops;

    vfs_register_fs(&devfs_type);
}

static int register_node(const char *name, vfs_node_type_t type,
                         vfs_file_ops_t *ops, void *private_data,
                         const char *link_target) {
    char normalized[DEVFS_NAME_MAX + 1];
    int rc = normalize_device_name(name, normalized, sizeof(normalized));
    if (rc) return rc;

    uint64_t flags;
    spin_lock_irqsave(&devfs_lock, &flags);
    int slot = -1;
    for (int i = 0; i < MAX_DEVFS_NODES; i++) {
        if (dev_nodes[i].used) {
            size_t old_len = strlen(dev_nodes[i].name);
            size_t new_len = strlen(normalized);
            bool old_is_parent = old_len < new_len &&
                strncmp(dev_nodes[i].name, normalized, old_len) == 0 &&
                normalized[old_len] == '/';
            bool new_is_parent = new_len < old_len &&
                strncmp(normalized, dev_nodes[i].name, new_len) == 0 &&
                dev_nodes[i].name[new_len] == '/';
            if (strcmp(dev_nodes[i].name, normalized) == 0 || old_is_parent || new_is_parent) {
                spin_unlock_irqrestore(&devfs_lock, flags);
                return -EEXIST;
            }
        }
        /* Never recycle a published vnode: a resolver may hold its pointer
           briefly between lookup and open. Tombstones keep that pointer from
           ever being rebound to a different device. */
        if (!dev_nodes[i].used && dev_nodes[i].node.name[0] == '\0' && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&devfs_lock, flags);
        return -ENOSPC;
    }

    devfs_node_entry_t *entry = &dev_nodes[slot];
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->name, normalized, strlen(normalized) + 1);
    memcpy(entry->node.name, normalized, strlen(normalized) + 1);
    entry->node.type = type;
    entry->node.file_ops = ops;
    entry->node.fs_data = link_target ? (void *)link_target : private_data;
    entry->node.mode = type == VFS_TYPE_FILE ? 0444 :
                       type == VFS_TYPE_SYMLINK ? 0777 : 0666;
    entry->node.inode_num = (type == VFS_TYPE_BLOCK_DEV ? 0x0800u : 0x0100u) + (uint32_t)slot;
    entry->node.refcount = 1;
    entry->node.mount = devfs_mount_instance;
    entry->node.ops = link_target ? &devfs_link_ops : NULL;
    entry->used = true;
    spin_unlock_irqrestore(&devfs_lock, flags);
    return 0;
}

int devfs_register_device(const char *name, vfs_node_type_t type,
                          vfs_file_ops_t *ops, void *private_data) {
    if (type == VFS_TYPE_DIR || type == VFS_TYPE_SYMLINK) return -EINVAL;
    return register_node(name, type, ops, private_data, NULL);
}

int devfs_register_symlink(const char *name, const char *target) {
    if (!target || !target[0]) return -EINVAL;
    return register_node(name, VFS_TYPE_SYMLINK, NULL, NULL, target);
}

int devfs_unregister_device(const char *name) {
    char normalized[DEVFS_NAME_MAX + 1];
    int rc = normalize_device_name(name, normalized, sizeof(normalized));
    if (rc) return rc;

    uint64_t flags;
    spin_lock_irqsave(&devfs_lock, &flags);
    for (int i = 0; i < MAX_DEVFS_NODES; i++) {
        if (dev_nodes[i].used && strcmp(dev_nodes[i].name, normalized) == 0) {
            dev_nodes[i].used = false;
            dev_nodes[i].node.dead = true;
            spin_unlock_irqrestore(&devfs_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&devfs_lock, flags);
    return -ENOENT;
}
