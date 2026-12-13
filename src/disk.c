/*
 * 磁盘层：把宿主系统的一个普通文件当作虚拟磁盘，负责块读写和资源分配。
 * 文件系统内部使用块号，只有访问镜像时才将块号转换为字节偏移。
 */
#include "minifs.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

int fs_quiet;

/* 同一进程只挂载一个镜像。描述符为 -1 表示未挂载，sb 是超级块的内存副本。 */
static int disk_fd = -1;
static struct minifs_superblock sb;
static char image_path[MFS_PATH_MAX_LEN + 1];

/* 位图中一位代表一个资源。商定位字节，余数定位该字节中从低到高的位。 */
static int bitmap_bit(const uint8_t *map, uint32_t index)
{
    return (map[index / 8] >> (index % 8)) & 1u;
}

/* 按位或只将目标位置为 1，表示资源已占用。 */
static void bitmap_set(uint8_t *map, uint32_t index)
{
    map[index / 8] |= (uint8_t)(1u << (index % 8));
}

/* 将目标位的掩码取反再按位与，只清除对应的占用标记。 */
static void bitmap_clear(uint8_t *map, uint32_t index)
{
    map[index / 8] &= (uint8_t)~(1u << (index % 8));
}

/* 格式化时尚未挂载，直接使用传入的描述符。写入不足一整块也视为失败。 */
static int pwrite_block(int fd, uint32_t blk, const void *buf)
{
    ssize_t n = pwrite(fd, buf, MFS_BLOCK_SIZE, (off_t)blk * MFS_BLOCK_SIZE);
    return n == MFS_BLOCK_SIZE ? FS_OK : FS_ERR_IO;
}

/* 将内存中的超级块写回第 0 块，结构体未覆盖的部分补零。 */
static int write_superblock(void)
{
    uint8_t buf[MFS_BLOCK_SIZE];

    memset(buf, 0, sizeof buf);
    memcpy(buf, &sb, sizeof sb);
    return block_write(MFS_SUPER_BLOCK, buf);
}

/* 每块容纳 16 个索引节点。用节点在表中的字节位置求出块号和块内偏移。 */
static void inode_position(uint32_t ino, uint32_t *blk, uint32_t *off)
{
    uint32_t byte = ino * MFS_INODE_SIZE;

    *blk = MFS_INODE_TABLE_START + byte / MFS_BLOCK_SIZE;
    *off = byte % MFS_BLOCK_SIZE;
}

/* 格式化会清空同名文件，只能在没有挂载镜像时执行。成功后仍需单独挂载。 */
int fs_format(const char *path)
{
    int fd;
    int result = FS_ERR_IO;
    uint32_t blk;
    uint32_t off;
    uint32_t stamp;
    uint8_t buf[MFS_BLOCK_SIZE];
    struct minifs_superblock fresh;
    struct minifs_inode root;
    struct minifs_dirent entries[2];

    if (disk_fd >= 0) {
        return FS_ERR_BUSY;
    }
    if (path == NULL || strlen(path) > MFS_PATH_MAX_LEN) {
        return FS_ERR_INVAL;
    }
    /* 先截断旧文件，再将镜像长度设为固定的总块数乘以块大小。 */
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return FS_ERR_IO;
    }
    if (ftruncate(fd, (off_t)MFS_TOTAL_BLOCKS * MFS_BLOCK_SIZE) != 0) {
        goto out;
    }

    stamp = (uint32_t)time(NULL);

    memset(&fresh, 0, sizeof fresh);
    fresh.magic = MFS_FS_MAGIC;
    fresh.block_size = MFS_BLOCK_SIZE;
    fresh.total_blocks = MFS_TOTAL_BLOCKS;
    fresh.inode_count = MFS_INODE_COUNT;
    fresh.data_start = MFS_DATA_START;
    fresh.root_ino = MFS_ROOT_INO;
    /* 根目录占用一个数据块；节点表中要扣除保留的 0 号和根目录的 1 号。 */
    fresh.free_blocks = MFS_DATA_BLOCKS - 1;
    fresh.free_inodes = MFS_INODE_COUNT - 2;
    memset(buf, 0, sizeof buf);
    memcpy(buf, &fresh, sizeof fresh);
    if (pwrite_block(fd, MFS_SUPER_BLOCK, buf) != FS_OK) {
        goto out;
    }

    /* 标记 0 号和根目录节点为已用，使目录项可以用编号 0 表示空槽。 */
    memset(buf, 0, sizeof buf);
    bitmap_set(buf, 0);
    bitmap_set(buf, MFS_ROOT_INO);
    if (pwrite_block(fd, MFS_INODE_BITMAP_BLOCK, buf) != FS_OK) {
        goto out;
    }

    /* 块位图从数据区开始计数，第 0 位对应根目录占用的第一个数据块。 */
    memset(buf, 0, sizeof buf);
    bitmap_set(buf, 0);
    if (pwrite_block(fd, MFS_BLOCK_BITMAP_BLOCK, buf) != FS_OK) {
        goto out;
    }

    /* 根目录预留一整块目录空间，首个直接指针指向数据区起始块。 */
    memset(&root, 0, sizeof root);
    root.mode = INODE_MODE(IT_DIR, 0755);
    root.nlink = 2;
    root.size = MFS_BLOCK_SIZE;
    root.atime = root.mtime = root.ctime = stamp;
    root.direct[0] = MFS_DATA_START;
    root.blocks = 1;
    inode_position(MFS_ROOT_INO, &blk, &off);
    memset(buf, 0, sizeof buf);
    memcpy(buf + off, &root, sizeof root);
    if (pwrite_block(fd, blk, buf) != FS_OK) {
        goto out;
    }

    /* 根目录没有更上一级目录，所以“.”和“..”都指向根目录自身。 */
    memset(entries, 0, sizeof entries);
    entries[0].ino = MFS_ROOT_INO;
    entries[0].name[0] = '.';
    entries[1].ino = MFS_ROOT_INO;
    entries[1].name[0] = '.';
    entries[1].name[1] = '.';
    memset(buf, 0, sizeof buf);
    memcpy(buf, entries, sizeof entries);
    if (pwrite_block(fd, MFS_DATA_START, buf) != FS_OK) {
        goto out;
    }

    /* 只有初始化内容同步成功才报告格式化完成，所有退出路径都关闭描述符。 */
    if (fsync(fd) != 0) {
        goto out;
    }
    result = FS_OK;

out:
    close(fd);
    return result;
}

/* 挂载时先尝试读取超级块，校验通过后才更新全局挂载状态。 */
int fs_mount(const char *path)
{
    int fd;
    ssize_t n;
    uint8_t buf[MFS_BLOCK_SIZE];
    struct minifs_superblock probe;

    if (disk_fd >= 0) {
        return FS_ERR_BUSY;
    }
    if (path == NULL || strlen(path) > MFS_PATH_MAX_LEN) {
        return FS_ERR_INVAL;
    }
    fd = open(path, O_RDWR);
    if (fd < 0) {
        return FS_ERR_IO;
    }
    n = pread(fd, buf, sizeof buf, 0);
    if (n != (ssize_t)sizeof buf) {
        close(fd);
        return FS_ERR_BADIMAGE;
    }
    memcpy(&probe, buf, sizeof probe);
    /* 检查魔数和关键布局字段，拒绝与当前块大小或节点表布局不匹配的镜像。 */
    if (probe.magic != MFS_FS_MAGIC || probe.block_size != MFS_BLOCK_SIZE ||
        probe.total_blocks != MFS_TOTAL_BLOCKS || probe.inode_count != MFS_INODE_COUNT ||
        probe.data_start != MFS_DATA_START || probe.root_ino >= MFS_INODE_COUNT) {
        close(fd);
        return FS_ERR_BADIMAGE;
    }
    sb = probe;
    strcpy(image_path, path);
    disk_fd = fd;
    return FS_OK;
}

/* 卸载时先撤销全局描述符，再同步并关闭原文件，即使同步失败也要关闭。 */
int fs_umount(void)
{
    int fd;

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    fd = disk_fd;
    disk_fd = -1;
    if (fsync(fd) != 0) {
        close(fd);
        return FS_ERR_IO;
    }
    close(fd);
    return FS_OK;
}

/* 描述符 0 也可能有效，因此不能用是否大于 0 判断挂载状态。 */
int fs_mounted(void)
{
    return disk_fd >= 0;
}

/* 保留最近一次挂载的路径，卸载成功后仍可用它显示提示。 */
const char *fs_image_path(void)
{
    return image_path;
}

/* 统计只包含数据区和可用编号范围，不计元数据区和保留的 0 号节点。 */
void fs_stats(uint32_t *total_blocks, uint32_t *free_blocks, uint32_t *total_inodes,
              uint32_t *free_inodes)
{
    *total_blocks = MFS_DATA_BLOCKS;
    *free_blocks = sb.free_blocks;
    *total_inodes = MFS_INODE_COUNT - 1;
    *free_inodes = sb.free_inodes;
}

/* 把各层共用的负错误码转换为命令行提示，长度上限取自公共头文件。 */
const char *fs_strerror(int err)
{
    switch (err) {
    case FS_OK:
        return "success";
    case FS_ERR_IO:
        return "input/output error on the image file";
    case FS_ERR_NO_MOUNT:
        return "filesystem is not mounted";
    case FS_ERR_BADIMAGE:
        return "not a MiniFS image";
    case FS_ERR_BUSY:
        return "a filesystem is already mounted";
    case FS_ERR_INVAL:
        return "invalid argument";
    case FS_ERR_NAMETOOLONG:
        return "file name too long (max 27 characters)";
    case FS_ERR_NOENT:
        return "no such file or directory";
    case FS_ERR_EXISTS:
        return "file exists";
    case FS_ERR_NOTDIR:
        return "not a directory";
    case FS_ERR_ISDIR:
        return "is a directory";
    case FS_ERR_NOTEMPTY:
        return "directory not empty";
    case FS_ERR_NOSPC:
        return "no space left on device";
    case FS_ERR_TOOBIG: {
        static char msg[48];

        snprintf(msg, sizeof msg, "file too big (max %d KiB)", (int)(MFS_MAX_FILE_SIZE / 1024));
        return msg;
    }
    case FS_ERR_LOOP:
        return "too many levels of symbolic links";
    default:
        return "unknown error";
    }
}

/* 按本地时间显示到分钟；格式化失败时改为输出原始时间戳。 */
void fs_format_time(uint32_t stamp, char *buf, size_t size)
{
    time_t t = (time_t)stamp;

    if (strftime(buf, size, "%Y-%m-%d %H:%M", localtime(&t)) == 0) {
        snprintf(buf, size, "%u", stamp);
    }
}

/* 按绝对块号读取一整块。带偏移的读取不依赖文件描述符的当前位置。 */
int block_read(uint32_t blk, void *buf)
{
    ssize_t n;

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (blk >= MFS_TOTAL_BLOCKS) {
        return FS_ERR_INVAL;
    }
    n = pread(disk_fd, buf, MFS_BLOCK_SIZE, (off_t)blk * MFS_BLOCK_SIZE);
    return n == MFS_BLOCK_SIZE ? FS_OK : FS_ERR_IO;
}

/* 检查挂载状态和块号范围后，复用格式化阶段的整块写入逻辑。 */
int block_write(uint32_t blk, const void *buf)
{
    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (blk >= MFS_TOTAL_BLOCKS) {
        return FS_ERR_INVAL;
    }
    return pwrite_block(disk_fd, blk, buf);
}

/* 新分配的块可能含有旧内容，使用前将整块清零。 */
int block_zero(uint32_t blk)
{
    uint8_t buf[MFS_BLOCK_SIZE];

    memset(buf, 0, sizeof buf);
    return block_write(blk, buf);
}

/*
 * 两张位图共用首次适配策略：从 first 开始找第一个空闲位。
 * 只有位图写回成功，才通过 index 返回已分配的下标。
 */
static int bitmap_alloc(uint32_t map_block, uint32_t count, uint32_t first, uint32_t *index)
{
    int r;
    uint32_t i;
    uint8_t map[MFS_BLOCK_SIZE];

    r = block_read(map_block, map);
    if (r != FS_OK) {
        return r;
    }
    for (i = first; i < count; i++) {
        if (!bitmap_bit(map, i)) {
            bitmap_set(map, i);
            return block_write(map_block, map) == FS_OK ? (*index = i, FS_OK) : FS_ERR_IO;
        }
    }
    return FS_ERR_NOSPC;
}

/* 资源计数变化后，将超级块的内存副本写回镜像。 */
static int update_superblock(void)
{
    return write_superblock();
}

/* 分配数据块：位图下标相对于数据区，返回给文件层时需加上数据区起始块号。 */
int block_alloc(uint32_t *blk)
{
    int r;
    uint32_t index = 0;

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (sb.free_blocks == 0) {
        return FS_ERR_NOSPC;
    }
    r = bitmap_alloc(MFS_BLOCK_BITMAP_BLOCK, MFS_DATA_BLOCKS, 0, &index);
    if (r != FS_OK) {
        return r;
    }
    sb.free_blocks--;
    update_superblock();
    *blk = MFS_DATA_START + index;
    return FS_OK;
}

/* 释放时做相反的换算，拒绝释放超级块、位图和节点表所在的块。 */
int block_free(uint32_t blk)
{
    int r;
    uint32_t index;
    uint8_t map[MFS_BLOCK_SIZE];

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (blk < MFS_DATA_START || blk >= MFS_TOTAL_BLOCKS) {
        return FS_ERR_INVAL;
    }
    index = blk - MFS_DATA_START;
    r = block_read(MFS_BLOCK_BITMAP_BLOCK, map);
    if (r != FS_OK) {
        return r;
    }
    bitmap_clear(map, index);
    r = block_write(MFS_BLOCK_BITMAP_BLOCK, map);
    if (r != FS_OK) {
        return r;
    }
    sb.free_blocks++;
    return update_superblock();
}

/* 读取节点所在的整块，再从块内偏移处复制出目标节点。 */
int inode_read(uint32_t ino, struct minifs_inode *node)
{
    int r;
    uint32_t blk;
    uint32_t off;
    uint8_t buf[MFS_BLOCK_SIZE];

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (ino == 0 || ino >= MFS_INODE_COUNT) {
        return FS_ERR_INVAL;
    }
    inode_position(ino, &blk, &off);
    r = block_read(blk, buf);
    if (r != FS_OK) {
        return r;
    }
    memcpy(node, buf + off, sizeof *node);
    return FS_OK;
}

/* 多个节点共用一块，必须先读取整块再替换目标记录，以免破坏其他节点。 */
int inode_write(uint32_t ino, const struct minifs_inode *node)
{
    int r;
    uint32_t blk;
    uint32_t off;
    uint8_t buf[MFS_BLOCK_SIZE];

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (ino == 0 || ino >= MFS_INODE_COUNT) {
        return FS_ERR_INVAL;
    }
    inode_position(ino, &blk, &off);
    r = block_read(blk, buf);
    if (r != FS_OK) {
        return r;
    }
    memcpy(buf + off, node, sizeof *node);
    return block_write(blk, buf);
}

/* 节点位图下标就是节点编号，从 1 开始扫描，跳过保留的 0 号。 */
int inode_alloc(uint32_t *ino)
{
    int r;
    uint32_t index = 0;

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (sb.free_inodes == 0) {
        return FS_ERR_NOSPC;
    }
    r = bitmap_alloc(MFS_INODE_BITMAP_BLOCK, MFS_INODE_COUNT, 1, &index);
    if (r != FS_OK) {
        return r;
    }
    sb.free_inodes--;
    update_superblock();
    *ino = index;
    return FS_OK;
}

/* 调用方先释放文件占用的块。这里清空节点记录，再清除其位图标记。 */
int inode_free(uint32_t ino)
{
    int r;
    uint8_t map[MFS_BLOCK_SIZE];
    struct minifs_inode empty;

    if (disk_fd < 0) {
        return FS_ERR_NO_MOUNT;
    }
    if (ino == 0 || ino >= MFS_INODE_COUNT) {
        return FS_ERR_INVAL;
    }
    memset(&empty, 0, sizeof empty);
    r = inode_write(ino, &empty);
    if (r != FS_OK) {
        return r;
    }
    r = block_read(MFS_INODE_BITMAP_BLOCK, map);
    if (r != FS_OK) {
        return r;
    }
    bitmap_clear(map, ino);
    r = block_write(MFS_INODE_BITMAP_BLOCK, map);
    if (r != FS_OK) {
        return r;
    }
    sb.free_inodes++;
    return update_superblock();
}
