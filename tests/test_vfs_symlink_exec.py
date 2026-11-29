"""Run the production VFS path resolver on Arch-style /bin and ELF interpreter links."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
vfs = (root / 'kernel/src/fs/vfs.c').read_text()
resolver = vfs[vfs.index('static bool compose_backing_path('):
               vfs.index('int vfs_check_access(', vfs.index('static bool compose_backing_path('))]
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define MAX_SYMLINK_DEPTH 8
#define VFS_PERM_EXEC 1
typedef enum { VFS_TYPE_DIR, VFS_TYPE_FILE, VFS_TYPE_SYMLINK } vfs_node_type_t;
typedef struct vfs_node vfs_node_t;
typedef struct {
    vfs_node_t *(*lookup)(vfs_node_t *, const char *);
    int (*readlink)(vfs_node_t *, char *, uint64_t);
} vfs_node_ops_t;
struct vfs_node {
    vfs_node_type_t type;
    vfs_node_ops_t *ops;
    const char *path, *target;
};
typedef struct { vfs_node_t *root; bool dead; } vfs_mount_t;
static vfs_node_t nodes[32];
static unsigned count;
static vfs_mount_t cmount, dmount;
static bool mount_route(const char *path, vfs_mount_t **mount,
                        char *source, size_t cap, uint32_t *prefix_len) {
    if (mount) *mount = NULL;
    if (source && cap) source[0] = 0;
    if (prefix_len) *prefix_len = 0;
    if (!path || path[0] != '/') return false;
    if (strncmp(path, "/dev", 4) == 0 && (path[4] == '/' || !path[4])) {
        if (mount) *mount = &dmount;
        if (prefix_len) *prefix_len = 4;
    } else {
        if (mount) *mount = &cmount;
        if (prefix_len) *prefix_len = 1;
    }
    return true;
}
typedef struct { bool is_kernel_process; uint32_t fsuid, fsgid; } process_t;
static process_t caller;
static bool deny_usr;
static process_t *get_current_process(void) { return &caller; }
static int vfs_check_access(vfs_node_t *node, uint32_t uid, uint32_t gid, int perms) {
    (void)uid; (void)gid; (void)perms;
    return deny_usr && !strcmp(node->path, "/usr") ? -1 : 0;
}
static void malloc_free(void *p) { free(p); }
static vfs_node_t *lookup(vfs_node_t *dir, const char *name) {
    char path[512];
    size_t n = strlen(dir->path);
    assert(n + strlen(name) + 2 < sizeof(path));
    strcpy(path, dir->path);
    if (n && path[n-1] != '/') strcat(path, "/");
    strcat(path, name);
    for (unsigned i = 0; i < count; i++)
        if (!strcmp(nodes[i].path, path)) return &nodes[i];
    return NULL;
}
static int readlink_node(vfs_node_t *node, char *buf, uint64_t cap) {
    size_t n = strlen(node->target);
    if (n > cap) return -1;
    memcpy(buf, node->target, n);
    return (int)n;
}
static vfs_node_ops_t ops = { lookup, readlink_node };
static vfs_node_t *add(const char *path, vfs_node_type_t type, const char *target) {
    assert(count < sizeof(nodes)/sizeof(nodes[0]));
    nodes[count] = (vfs_node_t){ .type=type, .ops=&ops, .path=path, .target=target };
    return &nodes[count++];
}
static char *normalize_path(const char *raw) {
    if (!raw) return NULL;
    size_t n = strlen(raw);
    char *norm = malloc(n + 2);
    assert(norm);
    if (raw[0] == '/') strcpy(norm, raw);
    else { norm[0] = '/'; memcpy(norm + 1, raw, n + 1); }
    return norm;
}
''' + resolver + r'''
int main(void) {
    cmount.root = add("/", VFS_TYPE_DIR, NULL);
    dmount.root = add("/dev", VFS_TYPE_DIR, NULL);
    add("/bin", VFS_TYPE_SYMLINK, "usr/bin");
    add("/usr", VFS_TYPE_DIR, NULL);
    add("/usr/bin", VFS_TYPE_DIR, NULL);
    vfs_node_t *shlink = add("/usr/bin/sh", VFS_TYPE_SYMLINK, "bash");
    vfs_node_t *bash = add("/usr/bin/bash", VFS_TYPE_FILE, NULL);
    add("/lib64", VFS_TYPE_SYMLINK, "usr/lib");
    add("/usr/lib", VFS_TYPE_DIR, NULL);
    vfs_node_t *ld = add("/usr/lib/ld-linux-x86-64.so.2", VFS_TYPE_FILE, NULL);
    add("/usr/lib/ld.so", VFS_TYPE_SYMLINK, "/lib64/ld-linux-x86-64.so.2");
    add("/etc", VFS_TYPE_DIR, NULL);
    add("/etc/shell", VFS_TYPE_SYMLINK, "../usr/bin/bash");
    add("/loop-a", VFS_TYPE_SYMLINK, "/loop-b");
    add("/loop-b", VFS_TYPE_SYMLINK, "/loop-a");
    vfs_node_t *devnull = add("/dev/null", VFS_TYPE_FILE, NULL);
    add("/devlink", VFS_TYPE_SYMLINK, "/dev/null");
    assert(vfs_resolve_path("/bin/sh") == bash);
    assert(vfs_resolve_path_nofollow("/bin/sh") == shlink);
    assert(vfs_resolve_path_nofollow("/usr/bin/bash") == bash);
    assert(vfs_resolve_path("C:/bin/sh") == NULL);
    assert(vfs_resolve_path("/etc/shell") == bash);
    assert(vfs_resolve_path("/bin/../../lib64/ld-linux-x86-64.so.2") == ld);
    assert(vfs_resolve_path("/usr/lib/ld.so") == ld);
    assert(vfs_resolve_path("/devlink") == devnull);
    assert(vfs_resolve_path("/loop-a") == NULL);
    assert(vfs_resolve_path("/missing") == NULL);
    char name[256] = {0};
    assert(vfs_resolve_path_ext("/bin/new", true, name) == &nodes[4]);
    assert(!strcmp(name, "new"));
    deny_usr = true;
    assert(vfs_resolve_path("/usr/bin/bash") == NULL);
    assert(vfs_resolve_path_ext("/usr/bin/new", true, name) == NULL);
    caller.is_kernel_process = true;
    assert(vfs_resolve_path("/usr/bin/bash") == bash);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / 'test.c'
    exe = Path(directory) / 'test'
    src.write_text(code)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('Arch /bin/sh, ELF interpreter, relative/absolute symlinks and loops passed')
