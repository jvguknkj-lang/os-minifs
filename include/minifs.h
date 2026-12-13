/* MiniFS 公共接口。磁盘层和文件层直接读写下面的结构体，字段布局也是镜像格式的一部分。 */
#ifndef MINIFS_H
#define MINIFS_H

#include <stddef.h>
#include <stdint.h>

/* 一个镜像有 4096 个块，每块 1024 字节，共 4 MiB。魔数用于识别镜像格式。 */
#define MFS_BLOCK_SIZE 1024
#define MFS_TOTAL_BLOCKS 4096
#define MFS_INODE_COUNT 256
#define MFS_INODE_SIZE 64
#define MFS_FS_MAGIC 0x4D465331u

/*
 * 块号从 0 开始：超级块占第 0 块，两张位图占第 1、2 块。
 * 索引节点表占第 3 至 18 块；从第 19 块起存放文件内容、目录项和间接索引。
 */
#define MFS_SUPER_BLOCK 0
#define MFS_INODE_BITMAP_BLOCK 1
#define MFS_BLOCK_BITMAP_BLOCK 2
#define MFS_INODE_TABLE_START 3
#define MFS_INODE_TABLE_BLOCKS (MFS_INODE_COUNT * MFS_INODE_SIZE / MFS_BLOCK_SIZE)
#define MFS_DATA_START (MFS_INODE_TABLE_START + MFS_INODE_TABLE_BLOCKS)
#define MFS_DATA_BLOCKS (MFS_TOTAL_BLOCKS - MFS_DATA_START)
#define MFS_ROOT_INO 1

/*
 * 每个块号占 4 字节，一级间接块可保存 256 个块号。
 * 加上 6 个直接块，单个文件最多容纳 262 KiB 数据。
 */
#define MFS_DIRECT_BLOCKS 6
#define MFS_PTRS_PER_BLOCK (MFS_BLOCK_SIZE / 4)
#define MFS_MAX_FILE_BLOCKS (MFS_DIRECT_BLOCKS + MFS_PTRS_PER_BLOCK)
#define MFS_MAX_FILE_SIZE ((uint32_t)MFS_MAX_FILE_BLOCKS * MFS_BLOCK_SIZE)

/* 名称和路径长度按字节计算，不含字符串结束符。路径层数与目录树的显示深度分别限制。 */
#define MFS_DIRENT_SIZE 32
#define MFS_NAME_MAX_LEN 27
#define MFS_PATH_MAX_LEN 255
#define MFS_MAX_PATH_DEPTH 32
#define MFS_TREE_MAX_DEPTH 16
#define MFS_SYMLINK_MAX_DEPTH 8
#define MFS_LINE_MAX_LEN 600

/* 同一种索引节点结构可表示空闲项、普通文件、目录和符号链接。 */
enum inode_type { IT_FREE = 0, IT_FILE = 1, IT_DIR = 2, IT_SYMLINK = 3 };

/* mode 的低 16 位表示类型，第 16 至 24 位保存三组读、写、执行权限。 */
#define INODE_TYPE(mode) ((mode) & 0xFFFFu)
#define INODE_PERM(mode) (((mode) >> 16) & 0777u)
#define INODE_MODE(type, perm) ((uint32_t)(type) | ((uint32_t)(perm) << 16))

/* 一般操作成功返回 0，失败返回负数；文件读写成功时返回实际字节数。 */
enum {
    FS_OK = 0,
    FS_ERR_IO = -1,
    FS_ERR_NO_MOUNT = -2,
    FS_ERR_BADIMAGE = -3,
    FS_ERR_BUSY = -4,
    FS_ERR_INVAL = -5,
    FS_ERR_NAMETOOLONG = -6,
    FS_ERR_NOENT = -7,
    FS_ERR_EXISTS = -8,
    FS_ERR_NOTDIR = -9,
    FS_ERR_ISDIR = -10,
    FS_ERR_NOTEMPTY = -11,
    FS_ERR_NOSPC = -12,
    FS_ERR_TOOBIG = -13,
    FS_ERR_LOOP = -14
};

/* 超级块记录磁盘布局和剩余资源，挂载时读入内存，分配与释放时更新计数。 */
struct minifs_superblock {
    uint32_t magic;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t data_start;
    uint32_t root_ino;
    uint32_t free_blocks;
    uint32_t free_inodes;
};

/* 每个索引节点占 64 字节，记录元数据和块地址；文件名保存在父目录中。 */
struct minifs_inode {
    uint32_t mode;
    /* 指向该节点的链接数量，删除最后一个链接后才可回收节点。 */
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    /* 文件的逻辑长度以字节计，目录的长度包括特殊目录项和空槽。 */
    uint32_t size;
    /* 依次为访问时间、内容修改时间和状态变更时间，单位为秒。 */
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;
    /* 直接指针指向内容块，间接指针指向存放块号的索引块，0 表示未分配。 */
    uint32_t direct[MFS_DIRECT_BLOCKS];
    uint32_t indirect;
    /* 实际占用的块数，包含间接索引块，不一定等于文件长度除以块大小。 */
    uint32_t blocks;
};

/* 目录项占 32 字节：4 字节节点编号，加 27 字节名称和一个结束符。编号 0 表示空槽。 */
struct minifs_dirent {
    uint32_t ino;
    char name[MFS_NAME_MAX_LEN + 1];
};

/* 遍历回调接收节点编号、名称和调用方的上下文；返回非零值可提前停止。 */
typedef int (*dirent_visitor)(uint32_t ino, const char *name, void *arg);

/* 测试时可关闭通过 status 输出的常规提示，不影响错误信息。 */
extern int fs_quiet;

#define status(...)             \
    do {                        \
        if (!fs_quiet)          \
            printf(__VA_ARGS__); \
    } while (0)

/* 镜像管理：这里的路径属于宿主系统，与镜像内部的目录路径不同。 */
int fs_format(const char *path);
int fs_mount(const char *path);
int fs_umount(void);
int fs_mounted(void);
const char *fs_image_path(void);
void fs_stats(uint32_t *total_blocks, uint32_t *free_blocks, uint32_t *total_inodes,
              uint32_t *free_inodes);
const char *fs_strerror(int err);
void fs_format_time(uint32_t stamp, char *buf, size_t size);

/* 块操作使用镜像中的绝对块号，读写缓冲区应至少容纳一个完整的块。 */
int block_read(uint32_t blk, void *buf);
int block_write(uint32_t blk, const void *buf);
int block_zero(uint32_t blk);
int block_alloc(uint32_t *blk);
int block_free(uint32_t blk);

/* 节点编号直接对应节点表下标，分配和释放由独立的节点位图管理。 */
int inode_read(uint32_t ino, struct minifs_inode *node);
int inode_write(uint32_t ino, const struct minifs_inode *node);
int inode_alloc(uint32_t *ino);
int inode_free(uint32_t ino);

/* 文件层按节点编号操作，偏移量和长度以字节为单位，不负责解析路径。 */
int file_create(uint32_t type, uint32_t perm, uint32_t *ino);
int file_unlink(uint32_t ino);
int file_block(uint32_t ino, uint32_t index, int alloc, uint32_t *blk);
int file_read(uint32_t ino, uint32_t off, uint8_t *buf, uint32_t len);
int file_write(uint32_t ino, uint32_t off, const uint8_t *buf, uint32_t len);
int file_truncate(uint32_t ino, uint32_t size);

/* 当前工作目录使用虚拟磁盘内的绝对路径，挂载后从根目录开始。 */
extern char cwd[MFS_PATH_MAX_LEN + 1];

/* 目录层分别提供路径定位、父目录定位和跟随末级符号链接的打开操作。 */
int dir_lookup(const char *path, uint32_t *ino);
int dir_lookup_parent(const char *path, uint32_t *parent_ino, char leaf[MFS_NAME_MAX_LEN + 1]);
int dir_open(const char *path, uint32_t *ino);
/* 单层目录操作使用父目录编号和单个名称，不需要再次解析完整路径。 */
int dir_find(uint32_t dir, const char *name, uint32_t *ino);
int dir_add(uint32_t dir, const char *name, uint32_t ino);
int dir_remove(uint32_t dir, const char *name);
int dir_symlink(const char *target, const char *link);
int dir_foreach(uint32_t dir, dirent_visitor visit, void *arg);
void dir_format_mode(uint32_t mode, char *out);

/* 命令入口共用同一参数格式：argv[0] 是命令名，后面依次是用户参数。 */
int args_ok(const char *cmd, const char *usage, int argc, int min, int max);
int cmd_mkdir(int argc, char **argv);
int cmd_rmdir(int argc, char **argv);
int cmd_touch(int argc, char **argv);
int cmd_rm(int argc, char **argv);
int cmd_mv(int argc, char **argv);
int cmd_ls(int argc, char **argv);
int cmd_cd(int argc, char **argv);
int cmd_pwd(int argc, char **argv);
int cmd_tree(int argc, char **argv);
/* 镜像管理、文件内容和状态查询命令由命令解释层接收并转交给相应模块。 */
int cmd_format(int argc, char **argv);
int cmd_mount(int argc, char **argv);
int cmd_umount(int argc, char **argv);
int cmd_write(int argc, char **argv);
int cmd_append(int argc, char **argv);
int cmd_read(int argc, char **argv);
int cmd_ln(int argc, char **argv);
int cmd_stat(int argc, char **argv);
int cmd_df(int argc, char **argv);

#endif
