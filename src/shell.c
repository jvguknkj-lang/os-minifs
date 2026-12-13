/* 镜像与文件命令：检查用户参数，调用目录层定位对象，再通过文件层或磁盘层操作。 */
#include "minifs.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* 将底层的错误码与用户输入的命令名、目标路径一起显示。 */
static void report(const char *cmd, const char *target, int err)
{
    printf("%s: %s: %s\n", cmd, target, fs_strerror(err));
}

/* 格式化的是宿主系统中的镜像文件。同名文件会被清空，成功后不会自动挂载。 */
int cmd_format(int argc, char **argv)
{
    int r;

    if (!args_ok(argv[0], "<image>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = fs_format(argv[1]);
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    printf("format: created image '%s' (%d MiB, %d blocks of %d bytes)\n", argv[1],
           MFS_TOTAL_BLOCKS * MFS_BLOCK_SIZE / (1024 * 1024), MFS_TOTAL_BLOCKS,
           MFS_BLOCK_SIZE);
    return FS_OK;
}

/* 挂载成功后从虚拟根目录开始，不能沿用上一个镜像的工作路径。 */
int cmd_mount(int argc, char **argv)
{
    int r;

    if (!args_ok(argv[0], "<image>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = fs_mount(argv[1]);
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    strcpy(cwd, "/");
    printf("mount: '%s' mounted\n", argv[1]);
    return FS_OK;
}

/* 卸载只关闭镜像，命令解释器仍在运行，可以继续挂载其他镜像。 */
int cmd_umount(int argc, char **argv)
{
    int r;

    (void)argc;
    (void)argv;
    r = fs_umount();
    if (r != FS_OK) {
        report("umount", fs_image_path(), r);
        return r;
    }
    printf("umount: '%s' unmounted\n", fs_image_path());
    return FS_OK;
}

/* 分别统计数据块和索引节点。一种资源用尽时，另一种仍可能有剩余。 */
int cmd_df(int argc, char **argv)
{
    uint32_t total;
    uint32_t free_blocks;
    uint32_t total_inodes;
    uint32_t free_inodes;
    uint32_t used;

    (void)argc;
    (void)argv;
    if (!fs_mounted()) {
        report("df", "-", FS_ERR_NO_MOUNT);
        return FS_ERR_NO_MOUNT;
    }
    fs_stats(&total, &free_blocks, &total_inodes, &free_inodes);
    used = total - free_blocks;
    printf("Filesystem     1K-blocks      Used    Avail Use%%\n");
    printf("%-16s %8u %8u %8u %4u%%\n", fs_image_path(), total, used, free_blocks,
           used * 100 / total);
    printf("Inodes: total %u, used %u, free %u\n", total_inodes, total_inodes - free_inodes,
           free_inodes);
    printf("Block size: %d bytes, data area starts at block %d\n", MFS_BLOCK_SIZE,
           MFS_DATA_START);
    return FS_OK;
}

/* 查看路径本身的元数据。与读取文件不同，遇到符号链接时显示链接及其目标路径。 */
int cmd_stat(int argc, char **argv)
{
    int r;
    uint32_t ino;
    const char *type;
    char mode[12];
    char when[20];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<file>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup(argv[1], &ino);
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    switch (INODE_TYPE(node.mode)) {
    case IT_DIR:
        type = "directory";
        break;
    case IT_SYMLINK:
        type = "symbolic link";
        break;
    default:
        type = "regular file";
        break;
    }
    dir_format_mode(node.mode, mode);
    printf("  File: %s\n", argv[1]);
    printf("  Type: %s\n", type);
    printf(" Inode: %u\tLinks: %u\n", ino, node.nlink);
    fs_format_time(node.atime, when, sizeof when);
    printf("Access: %s\n", when);
    fs_format_time(node.mtime, when, sizeof when);
    printf("Modify: %s\n", when);
    fs_format_time(node.ctime, when, sizeof when);
    printf("Change: %s\n", when);
    printf("  Size: %u\tBlocks: %u\n", node.size, node.blocks);
    printf("Owner: %s (uid %u)\tMode: %s\n", node.uid == 0 ? "root" : "user", node.uid, mode);
    /* 链接文件中存的是路径字节，在实际读到的内容末尾补零后再按字符串打印。 */
    if (INODE_TYPE(node.mode) == IT_SYMLINK) {
        char target[MFS_PATH_MAX_LEN + 1];
        int n = file_read(ino, 0, (uint8_t *)target, sizeof target - 1);

        if (n >= 0) {
            target[n] = '\0';
            printf("  Target: %s\n", target);
        }
    }
    return FS_OK;
}

/* 覆盖和追加共用路径查找、文件创建与类型检查，区别在于是否截断及写入起点。 */
static int write_or_append(int argc, char **argv, int append)
{
    int r;
    int n;
    uint32_t parent;
    uint32_t ino = 0;
    uint32_t off;
    const char *content;
    char leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<file> [text]", argc, 1, 2)) {
        return FS_ERR_INVAL;
    }
    content = argc > 2 ? argv[2] : "";

    /* 父目录查找和末级名称查找都可能返回“不存在”；只有前者成功后，parent 和 leaf 才有效。 */
    r = dir_lookup_parent(argv[1], &parent, leaf);
    if (r == FS_OK) {
        r = dir_find(parent, leaf, &ino);
    }
    if (r == FS_OK) {
        /* 已有名字可能是符号链接，写入时需要定位它最终指向的文件。 */
        r = dir_open(argv[1], &ino);
    } else if (r == FS_ERR_NOENT) {
        r = file_create(IT_FILE, 0644, &ino);
        if (r == FS_OK) {
            r = dir_add(parent, leaf, ino);
        }
        if (r != FS_OK) {
            file_unlink(ino);
        }
    }
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) == IT_DIR) {
        r = FS_ERR_ISDIR;
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }

    /* 追加从原文件末尾开始；覆盖要先截断，防止新内容较短时留下旧文件的尾部。 */
    off = append ? node.size : 0;
    if (!append && node.size > 0) {
        r = file_truncate(ino, 0);
        if (r != FS_OK) {
            report(argv[0], argv[1], r);
            return r;
        }
    }
    n = file_write(ino, off, (const uint8_t *)content, (uint32_t)strlen(content));
    if (n < 0) {
        report(argv[0], argv[1], n);
        return n;
    }
    printf("%s: %d bytes %s '%s'\n", argv[0], n, append ? "appended to" : "written to", argv[1]);
    return FS_OK;
}

/* 覆盖模式：未提供正文时，已有文件会被清空。 */
int cmd_write(int argc, char **argv)
{
    return write_or_append(argc, argv, 0);
}

/* 追加模式：保留原内容，不自动插入空格或换行。 */
int cmd_append(int argc, char **argv)
{
    return write_or_append(argc, argv, 1);
}

/* 跟随末级符号链接打开文件，用一个块大小的缓冲区分批输出内容。 */
int cmd_read(int argc, char **argv)
{
    int r;
    uint32_t ino;
    uint32_t off = 0;
    uint8_t buf[MFS_BLOCK_SIZE];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<file>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_open(argv[1], &ino);
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) == IT_DIR) {
        r = FS_ERR_ISDIR;
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    if (node.size == 0) {
        printf("(empty file '%s')\n", argv[1]);
        return FS_OK;
    }
    int last = '\n';

    while (off < node.size) {
        uint32_t want = node.size - off;

        if (want > sizeof buf) {
            want = sizeof buf;
        }
        r = file_read(ino, off, buf, want);
        if (r <= 0) {
            break;
        }
        /* 按实际字节数输出，不要求文件内容以字符串结束符结尾。 */
        fwrite(buf, 1, (size_t)r, stdout);
        last = buf[r - 1];
        off += (uint32_t)r;
    }
    /* 仅为终端显示补换行，不改变磁盘上的文件内容。 */
    if (last != '\n') {
        putchar('\n');
    }
    return FS_OK;
}

/* 第一个参数是目标路径，第二个参数是链接名；链接的创建交给目录层。 */
int cmd_ln(int argc, char **argv)
{
    int r;

    if (!args_ok(argv[0], "<target> <link>", argc, 2, 2)) {
        return FS_ERR_INVAL;
    }
    r = dir_symlink(argv[1], argv[2]);
    if (r != FS_OK) {
        report(argv[0], argv[2], r);
        return r;
    }
    printf("ln: symbolic link '%s' -> '%s'\n", argv[2], argv[1]);
    return FS_OK;
}
