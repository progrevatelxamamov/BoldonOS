"""Exercise the actual VFS and devfs path/listing code for /proc."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
vfs = (root / 'kernel/src/fs/vfs.c').read_text()
start = vfs.index('static int canonicalize_path(', vfs.index('static bool mount_route(', vfs.index('int vfs_mount_snapshot(')))
end = vfs.index('static bool compose_backing_path(', start)
normalization = vfs[start:end]
route_start = vfs.index('static bool mount_route(', vfs.index('int vfs_mount_snapshot('))
route_end = vfs.index('\nint vfs_umount_device(', route_start) if False else vfs.index('\n}', route_start) + 2
mount_route = vfs[route_start:route_end]
devfs = (root / 'kernel/src/fs/devfs.c').read_text()
start = devfs.index('static bool path_child(')
end = devfs.index('static int devfs_readlink(', start)
lookup = devfs[start:end]

prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { char cwd[256]; } process_t;
static process_t proc;
static process_t *get_current_process(void) { return &proc; }
typedef struct { volatile int locked; } spinlock_t;
static spinlock_t vfs_topology_lock;
static spinlock_t devfs_lock;
static void spin_lock_irqsave(spinlock_t *l, uint64_t *f) { (void)l; *f = 0; }
static void spin_unlock_irqrestore(spinlock_t *l, uint64_t f) { (void)l; (void)f; }
static void *malloc_alloc(size_t n) { return calloc(1, n); }
static void malloc_free(void *p) { free(p); }
#define MAX_MOUNTPOINTS 16
typedef struct vfs_mount { bool dead; } vfs_mount_t;
typedef struct { char path[256], source_path[256]; vfs_mount_t *mount; bool used; } mountpoint_t;
static mountpoint_t mountpoints[MAX_MOUNTPOINTS];
#define MAX_DEVFS_NODES 256
#define MAX_DEVFS_DIRS 128
#define DEVFS_NAME_MAX 63
typedef enum { VFS_TYPE_DIR, VFS_TYPE_FILE, VFS_TYPE_CHAR_DEV, VFS_TYPE_SYMLINK } vfs_node_type_t;
typedef struct vfs_node vfs_node_t;
typedef struct vfs_mount vfs_mount_t;
typedef struct { int unused; } vfs_node_ops_t;
typedef struct { int unused; } vfs_file_ops_t;
struct vfs_node {
    char name[256]; vfs_node_type_t type; int mode;
    vfs_node_ops_t *ops; vfs_file_ops_t *file_ops;
    void *fs_data; unsigned long inode_num; uint32_t refcount, open_refs; bool dead; vfs_mount_t *mount;
};
typedef struct { vfs_node_t *node; uint64_t offset; } vfs_file_t;
typedef struct { char name[256]; uint64_t inode_num, size; vfs_node_type_t type; } vfs_dirent_t;
typedef struct { char name[DEVFS_NAME_MAX + 1]; vfs_node_t node; bool used; } devfs_node_entry_t;
typedef struct { char prefix[DEVFS_NAME_MAX + 1]; vfs_node_t node; bool used; } devfs_dir_entry_t;
static devfs_node_entry_t dev_nodes[MAX_DEVFS_NODES];
static devfs_dir_entry_t dev_dirs[MAX_DEVFS_DIRS];
static vfs_node_t devfs_root;
static vfs_mount_t *devfs_mount_instance;
static vfs_node_ops_t devfs_dir_ops;
static vfs_file_ops_t devfs_dir_file_ops;
'''
suffix = r'''
static void check(const char *path, const char *expected) {
    char *norm = normalize_path(path);
    assert(norm && strcmp(norm, expected) == 0);
    malloc_free(norm);
}
int main(void) {
    vfs_mount_t dev_mount = {0};
    strcpy(mountpoints[0].path, "/dev");
    strcpy(mountpoints[0].source_path, "");
    mountpoints[0].mount = &dev_mount; mountpoints[0].used = true;
    strcpy(mountpoints[1].path, "/proc");
    strcpy(mountpoints[1].source_path, "proc");
    mountpoints[1].mount = &dev_mount; mountpoints[1].used = true;
    strcpy(mountpoints[2].path, "/sys");
    strcpy(mountpoints[2].source_path, "sys");
    mountpoints[2].mount = &dev_mount; mountpoints[2].used = true;
    strcpy(proc.cwd, "/");
    check("/proc", "/proc");
    check("/proc/partitions", "/proc/partitions");
    check("/proc/mounts", "/proc/mounts");
    check("/proc/self/mountinfo", "/proc/self/mountinfo");
    check("/sys/block/sda/dev", "/sys/block/sda/dev");
    check("/sys/dev/block/8:1", "/sys/dev/block/8:1");
    check("/dev", "/dev");
    check("/dev/null", "/dev/null");
    check("/dev/input/usbtrace", "/dev/input/usbtrace");
    check("proc", "/proc");
    check("proc/partitions", "/proc/partitions");
    check("dev/null", "/dev/null");
    uint32_t prefix_len = 0; vfs_mount_t *routed = NULL; char source[64];
    assert(mount_route("/proc/mounts", &routed, source, sizeof(source), &prefix_len));
    assert(routed == &dev_mount && prefix_len == 5 && strcmp(source, "proc") == 0);
    assert(mount_route("/sys/block/sda", &routed, source, sizeof(source), &prefix_len));
    assert(routed == &dev_mount && strcmp(source, "sys") == 0);
    assert(!mount_route("/procx", &routed, source, sizeof(source), &prefix_len));
    strcpy(proc.cwd, "/proc");
    check("partitions", "/proc/partitions");
    strcpy(proc.cwd, "/dev");
    check("null", "/dev/null");
    strcpy(proc.cwd, "/etc");
    check("hosts", "/etc/hosts");

    vfs_node_t root = { .type = VFS_TYPE_DIR, .fs_data = "" };
    devfs_root = root; devfs_root.ops = &devfs_dir_ops; devfs_root.file_ops = &devfs_dir_file_ops;
    dev_nodes[0].used = true;
    strcpy(dev_nodes[0].name, "proc/partitions");
    dev_nodes[0].node.type = VFS_TYPE_FILE;
    dev_nodes[1].used = true;
    strcpy(dev_nodes[1].name, "proc/mounts");
    dev_nodes[1].node.type = VFS_TYPE_FILE;
    dev_nodes[2].used = true;
    strcpy(dev_nodes[2].name, "null");
    dev_nodes[2].node.type = VFS_TYPE_CHAR_DEV;
    dev_nodes[3].used = true;
    strcpy(dev_nodes[3].name, "sys/block/sda/dev");
    dev_nodes[3].node.type = VFS_TYPE_FILE;
    dev_nodes[4].used = true;
    strcpy(dev_nodes[4].name, "sys/dev/block/8:1");
    dev_nodes[4].node.type = VFS_TYPE_SYMLINK;
    dev_nodes[5].used = true;
    strcpy(dev_nodes[5].name, "input/mousediag");
    dev_nodes[5].node.type = VFS_TYPE_FILE;
    dev_nodes[6].used = true;
    strcpy(dev_nodes[6].name, "input/usbtrace");
    dev_nodes[6].node.type = VFS_TYPE_FILE;
    vfs_node_t *dir = devfs_vfs_lookup(&root, "proc");
    assert(dir && dir->type == VFS_TYPE_DIR);
    assert(devfs_vfs_lookup(dir, "partitions") == &dev_nodes[0].node);
    assert(devfs_vfs_lookup(dir, "null") == NULL);
    vfs_file_t file = { .node = dir };
    vfs_dirent_t ent = {0};
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, ".") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, "..") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "partitions") == 0 && ent.type == VFS_TYPE_FILE);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "mounts") == 0);
    assert(devfs_vfs_readdir(&file, &ent) < 0);
    file.node = &root; file.offset = 0;
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, ".") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, "..") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "proc") == 0);
    vfs_node_t *sys = devfs_vfs_lookup(&root, "sys");
    vfs_node_t *block = devfs_vfs_lookup(sys, "block");
    vfs_node_t *disk = devfs_vfs_lookup(block, "sda");
    assert(sys && block && disk && disk->type == VFS_TYPE_DIR);
    file.node = sys; file.offset = 0;
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, ".") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, "..") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "block") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "dev") == 0);
    assert(devfs_vfs_lookup(disk, "dev") == &dev_nodes[3].node);
    file.node = disk; file.offset = 0;
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, ".") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0 && strcmp(ent.name, "..") == 0);
    assert(devfs_vfs_readdir(&file, &ent) == 0);
    assert(strcmp(ent.name, "dev") == 0);
    assert(devfs_vfs_readdir(&file, &ent) < 0);
    vfs_node_t *dev = devfs_vfs_lookup(sys, "dev");
    vfs_node_t *devblock = devfs_vfs_lookup(dev, "block");
    assert(dev && devblock);
    assert(devfs_vfs_lookup(devblock, "8:1") == &dev_nodes[4].node);
    vfs_node_t *input = devfs_vfs_lookup(&root, "input");
    assert(input && input->type == VFS_TYPE_DIR);
    assert(devfs_vfs_lookup(input, "mousediag") == &dev_nodes[5].node);
    assert(devfs_vfs_lookup(input, "usbtrace") == &dev_nodes[6].node);

    /* No 16-entry hidden limit: every distinct nested directory is visible. */
    for (int i = 7; i < 47; i++) {
        snprintf(dev_nodes[i].name, sizeof(dev_nodes[i].name), "group%02d/item", i);
        dev_nodes[i].used = true;
        dev_nodes[i].node.type = VFS_TYPE_FILE;
        dev_nodes[i].node.inode_num = 1000 + i;
    }
    file.node = &root; file.offset = 0;
    bool seen[40] = {0}; int count = 0;
    while (devfs_vfs_readdir(&file, &ent) == 0) {
        count++;
        if (strncmp(ent.name, "group", 5) == 0) {
            int n = (ent.name[5] - '0') * 10 + (ent.name[6] - '0');
            assert(n >= 7 && n < 47 && ent.type == VFS_TYPE_DIR);
            assert(!seen[n - 7]); seen[n - 7] = true;
        }
    }
    assert(count == 46);
    for (int i = 0; i < 40; i++) assert(seen[i]);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / 'proc.c'
    binary = Path(directory) / 'proc'
    src.write_text(prefix + normalization + mount_route + lookup + suffix)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('Absolute/relative /proc routing and virtual directory listing passed')
