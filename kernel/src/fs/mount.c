#include <fs/mount.h>
#include <fs/vfs.h>
#include <disk/partitions.h>
#include <disk/bcache.h>
#include <mm/malloc.h>
#include <errno.h>
#include <memory.h>
#include <string.h>
#include <stdio.h>

int vfs_mount(const char *source, const char *target, const char *fstype,
              uint32_t flags, const void *data) {
    (void)flags;
    (void)data;
    if (!source || !target) return -EINVAL;

    char dev[32];
    uint64_t lba = 0;
    const char *detected = NULL;
    memset(dev, 0, sizeof(dev));

    int res = partitions_resolve_source(source, dev, &lba, &detected);
    if (res) return res;

    const char *fs = fstype;
    if (!fs || !fs[0] || strcmp(fs, "auto") == 0) fs = detected;
    if (!fs || !fs[0]) return -EINVAL;
    if (strcmp(fs, "vfat") == 0 || strcmp(fs, "msdos") == 0 ||
        strcmp(fs, "fat") == 0 || strcmp(fs, "fat32") == 0) fs = "fat32";
    else if (strcmp(fs, "ext4") == 0) fs = "ext4";
    else return -EINVAL;

    char *mount_target = normalize_path(target);
    if (!mount_target) return -EINVAL;
    vfs_node_t *mountpoint = vfs_resolve_path(mount_target);
    if (!mountpoint || mountpoint->type != VFS_TYPE_DIR) {
        malloc_free(mount_target);
        return -EINVAL;
    }
    res = vfs_mount_fs_at(fs, dev, mount_target, (void *)lba);
    malloc_free(mount_target);
    return res;
}

int vfs_umount(const char *target, uint32_t flags) {
    (void)flags;
    if (!target) return -EINVAL;

    vfs_mount_t *mnt = vfs_get_mount_at(target);
    if (!mnt) return -EINVAL;
    if (mnt->device[0]) bcache_flush(mnt->device);
    return vfs_umount_at(target);
}

static void append(char *buf, uint32_t cap, uint32_t *pos, const char *text) {
    while (*text && *pos + 1 < cap) {
        buf[(*pos)++] = *text++;
    }
    buf[*pos] = 0;
}

int vfs_proc_mounts(char *buf, uint32_t len) {
    if (!buf || len < 8) return 0;
    memset(buf, 0, len);
    uint32_t pos = 0;
    char line[256];

    uint32_t count = vfs_mount_count();
    for (uint32_t i = 0; i < count; i++) {
        char target[256], device[32], fs_name[16];
        uint64_t lba = 0;
        if (vfs_mount_snapshot(i, target, sizeof(target), device, sizeof(device),
                               fs_name, sizeof(fs_name), &lba) != 0) continue;
        char source[64];
        if (partitions_node_for(device, lba, source, sizeof(source)) != 0)
            snprintf(source, sizeof(source), "/dev/%s", device[0] ? device : "none");
        snprintf(line, sizeof(line), "%s %s %s rw 0 0\n",
                 source, target, fs_name[0] ? fs_name : "none");
        append(buf, len, &pos, line);
    }
    return (int)pos;
}

int vfs_proc_mountinfo(char *buf, uint32_t len) {
    if (!buf || len < 16) return 0;
    char tmp[2048];
    int n = vfs_proc_mounts(tmp, sizeof(tmp));
    (void)n;

    memset(buf, 0, len);
    uint32_t pos = 0;
    uint32_t id = 1;
    char *line = tmp;
    while (*line && pos + 1 < len) {
        char *end = (char *)strchr(line, '\n');
        if (end) *end = 0;
        char out[256];
        snprintf(out, sizeof(out), "%u 1 0:1 / %s - - rw\n", id++, line);
        append(buf, len, &pos, out);
        if (!end) break;
        line = end + 1;
    }
    return (int)pos;
}
