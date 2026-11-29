"""Verify each lwext4 instance has an isolated internal path namespace."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "kernel/src/fs/ext4_vfs.c").read_text()
start = source.index("static void get_lwext4_path(")
end = source.index("static ext4_vfs_handle_t *ext4_ensure_handle(", start)
helpers = source[start:end]
lwext4 = (root / "kernel/src/fs/lwext4/ext4.c").read_text()
mount_start = lwext4.index("static struct ext4_mountpoint *ext4_get_mount(")
mount_end = lwext4.index("\n__unused", mount_start)
mount_lookup = lwext4[mount_start:mount_end]
assert 'snprintf(dev->mount_path, sizeof(dev->mount_path), "/.vfs_ext4_%d/"' in source
assert 'ext4_mode_get("/", &root->mode)' not in source
assert 'ext4_cache_flush("/")' not in source

code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
typedef struct { char mount_path[16]; } boldon_ext4_bdev_t;
typedef struct vfs_mount { void *fs_data; } vfs_mount_t;
typedef struct { char name[256]; vfs_mount_t *mount; } vfs_node_t;
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 4
struct ext4_mountpoint { bool mounted; char name[64]; };
static struct ext4_mountpoint s_mp[CONFIG_EXT4_MOUNTPOINTS_COUNT];
''' + helpers + mount_lookup + r'''
int main(void) {
    boldon_ext4_bdev_t d1 = {"/.vfs_ext4_1/"}, d2 = {"/.vfs_ext4_2/"};
    vfs_mount_t m1 = {&d1}, m2 = {&d2};
    vfs_node_t root1 = {{0}, &m1}, file1 = {{0}, &m1}, file2 = {{0}, &m2};
    strcpy(file1.name, "/bin/ls");
    strcpy(file2.name, "/etc/passwd");
    char path[512], relative[256], joined[512];
    s_mp[0].mounted = true;
    strcpy(s_mp[0].name, d1.mount_path);
    s_mp[1].mounted = true;
    strcpy(s_mp[1].name, d2.mount_path);
    assert(ext4_get_mount("/.vfs_ext4_1/bin/ls") == &s_mp[0]);
    assert(ext4_get_mount("/.vfs_ext4_2/etc/passwd") == &s_mp[1]);
    assert(ext4_get_mount("/bin/ls") == NULL);

    get_lwext4_path(&root1, path, sizeof(path));
    assert(strcmp(path, "/.vfs_ext4_1/") == 0);
    get_lwext4_path(&file1, path, sizeof(path));
    assert(strcmp(path, "/.vfs_ext4_1/bin/ls") == 0);
    get_lwext4_path(&file2, path, sizeof(path));
    assert(strcmp(path, "/.vfs_ext4_2/etc/passwd") == 0);

    assert(ext4_store_relative_path(&m1, "/.vfs_ext4_1/bin/ls", relative, sizeof(relative)) == 0);
    assert(strcmp(relative, "/bin/ls") == 0);
    assert(ext4_store_relative_path(&m2, "/.vfs_ext4_2/etc/passwd", relative, sizeof(relative)) == 0);
    assert(strcmp(relative, "/etc/passwd") == 0);
    assert(ext4_store_relative_path(&m1, "/.vfs_ext4_2/etc/passwd", relative, sizeof(relative)) == -EINVAL);
    assert(ext4_store_relative_path(&m1, "/.vfs_ext4_1/bin/ls", relative, 4) == -ENAMETOOLONG);
    assert(relative[0] == 0);

    assert(ext4_join_path("/.vfs_ext4_1/", "bin", joined, sizeof(joined)) == 0);
    assert(strcmp(joined, "/.vfs_ext4_1/bin") == 0);
    assert(ext4_join_path("/.vfs_ext4_1/etc", "init.sh", joined, sizeof(joined)) == 0);
    assert(strcmp(joined, "/.vfs_ext4_1/etc/init.sh") == 0);
    assert(ext4_join_path("/", "bin", joined, sizeof(joined)) == 0);
    assert(strcmp(joined, "/bin") == 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    c_file = Path(tmp) / "mount_paths.c"
    binary = Path(tmp) / "mount_paths"
    c_file.write_text(code)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(c_file), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("lwext4 mounts use isolated internal prefixes and VFS-relative vnode paths")
