/*
 * 自动化测试直接调用文件系统接口和目录命令。测试会格式化并删除测试镜像，
 * 不要把需要保留数据的镜像路径作为参数传给测试程序。
 */
#include "minifs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

/* 每次检查都计数。失败时输出源文件、行号和条件，继续执行以便汇总结果。 */
#define CHECK(cond)                                                \
    do {                                                           \
        checks++;                                                  \
        if (!(cond)) {                                             \
            failures++;                                            \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                          \
    } while (0)

/* 记录操作前后的可用数据块数，检查分配和回收是否配对。 */
static int free_blocks(void)
{
    uint32_t total;
    uint32_t free;
    uint32_t inodes;
    uint32_t free_ino;

    fs_stats(&total, &free, &inodes, &free_ino);
    return (int)free;
}

/* 空文件也要占用索引节点，因此节点数需要与块数分开核对。 */
static int free_inodes(void)
{
    uint32_t total;
    uint32_t free;
    uint32_t inodes;
    uint32_t free_ino;

    fs_stats(&total, &free, &inodes, &free_ino);
    return (int)free_ino;
}

/* 目录查找失败时保留初值 0，它不会与有效节点编号冲突。 */
static uint32_t lookup(const char *path)
{
    uint32_t ino = 0;

    dir_lookup(path, &ino);
    return ino;
}

/* 需要区分路径不存在、类型错误等情况时，直接检查目录层的返回码。 */
static int lookup_err(const char *path)
{
    uint32_t ino = 0;

    return dir_lookup(path, &ino);
}

/* 模拟命令行调用。第二个参数为空指针时只传一个操作数，不经过输入解析器。 */
static int run2(int (*run)(int argc, char **argv), const char *first, const char *second)
{
    char *args[3];

    args[0] = (char *)"cmd";
    args[1] = (char *)first;
    args[2] = (char *)second;
    return run(second == NULL ? 2 : 3, args);
}

/* 生成可重复的字节序列，用于检测跨块读写时的偏移错误。 */
static void fill(uint8_t *buf, uint32_t size, int seed)
{
    uint32_t i;

    for (i = 0; i < size; i++) {
        buf[i] = (uint8_t)(i * 7 + seed);
    }
}

/* 测试清理分两步：先删除父目录里的名称，再释放该名称对应的文件引用。 */
static int remove_file(const char *path)
{
    uint32_t parent = 0;
    uint32_t ino = 0;
    char leaf[MFS_NAME_MAX_LEN + 1];
    int r = dir_lookup_parent(path, &parent, leaf);

    if (r != FS_OK) {
        return r;
    }
    r = dir_find(parent, leaf, &ino);
    if (r != FS_OK) {
        return r;
    }
    r = dir_remove(parent, leaf);
    if (r != FS_OK) {
        return r;
    }
    return file_unlink(ino);
}

/* 创建指定长度的文件，写入测试数据，校验占用块数和读回内容，最后检查空间回收。 */
static void check_file_roundtrip(uint8_t *buf, uint8_t *cmp, const char *path, uint32_t size)
{
    int baseline;
    uint32_t data_blocks;
    uint32_t expected_blocks;
    uint32_t ino;
    struct minifs_inode node;

    CHECK(run2(cmd_touch, path, NULL) == FS_OK);
    ino = lookup(path);
    CHECK(ino != 0);
    baseline = free_blocks();
    fill(buf, size, 3);
    CHECK(file_write(ino, 0, buf, size) == (int)size);
    /* 超过六个直接块后要额外占用一个间接索引块，它只存放地址，不存放正文。 */
    data_blocks = (size + MFS_BLOCK_SIZE - 1) / MFS_BLOCK_SIZE;
    expected_blocks = data_blocks + (size > MFS_DIRECT_BLOCKS * MFS_BLOCK_SIZE ? 1u : 0u);
    CHECK(inode_read(ino, &node) == FS_OK);
    CHECK(node.size == size);
    CHECK(node.blocks == expected_blocks);
    CHECK(free_blocks() == baseline - (int)expected_blocks);
    CHECK((node.indirect != 0) == (size > MFS_DIRECT_BLOCKS * MFS_BLOCK_SIZE));

    memset(cmp, 0, size);
    CHECK(file_read(ino, 0, cmp, size) == (int)size);
    CHECK(size == 0 || memcmp(buf, cmp, size) == 0);
    /* 从文件末尾读应返回零；从末尾前五字节开始读，最多只能得到五字节。 */
    CHECK(file_read(ino, size, cmp, 16) == 0);
    if (size >= 5) {
        CHECK(file_read(ino, size - 5, cmp, 100) == 5);
    }
    CHECK(remove_file(path) == FS_OK);
    CHECK(free_blocks() == baseline);
}

/* 各组检查依次使用同一测试镜像，卸载后重新挂载可验证数据是否持久化。 */
int main(int argc, char **argv)
{
    /* 6144 字节刚好用完六个直接块，前后各取一个字节测试寻址方式切换的边界。 */
    static const uint32_t sizes[] = {0, 1, 100, 6143, 6144, 6145, 100000, MFS_MAX_FILE_SIZE};
    const char *image = argc > 1 ? argv[1] : "/tmp/minifs_test.img";
    const char *junk = "/tmp/minifs_junk.img";
    uint8_t *buf;
    uint8_t *cmp;
    struct minifs_inode node;
    uint32_t ino;
    uint32_t parent;
    char leaf[MFS_NAME_MAX_LEN + 1];
    char path[64];
    char name[40];
    int baseline;
    int base_inodes;
    int n;
    int i;
    int failed = 0;
    FILE *jf;
    size_t k;

    fs_quiet = 1;
    buf = malloc(MFS_MAX_FILE_SIZE + 1);
    cmp = malloc(MFS_MAX_FILE_SIZE + 1);
    if (buf == NULL || cmp == NULL) {
        printf("out of memory\n");
        return 1;
    }

    /* 根目录占一个数据块，节点位图还额外保留了编号 0。 */
    printf("== format and mount\n");
    CHECK(fs_format(image) == FS_OK);
    CHECK(fs_mount(image) == FS_OK);
    CHECK(fs_mount(image) == FS_ERR_BUSY);
    CHECK(fs_format(image) == FS_ERR_BUSY);
    CHECK(free_blocks() == MFS_DATA_BLOCKS - 1);
    CHECK(free_inodes() == MFS_INODE_COUNT - 2);
    CHECK(lookup("/") == MFS_ROOT_INO);

    /* 检查多级目录、名称冲突和父目录不存在时的行为。 */
    printf("== directories\n");
    CHECK(run2(cmd_mkdir, "/a", NULL) == FS_OK);
    CHECK(run2(cmd_mkdir, "/a/b", NULL) == FS_OK);
    CHECK(run2(cmd_mkdir, "/a", NULL) == FS_ERR_EXISTS);
    CHECK(run2(cmd_mkdir, "/nope/x", NULL) == FS_ERR_NOENT);
    CHECK(run2(cmd_touch, "/a/f.txt", NULL) == FS_OK);
    CHECK(lookup("/a/b") != 0);
    CHECK(lookup("/a/f.txt") != 0);
    CHECK(lookup("/a/c") == 0);
    CHECK(inode_read(lookup("/a"), &node) == FS_OK);
    /* /a 有一个子目录，因此链接数为 3；加上“.”、“..”和普通文件，共四个目录项。 */
    CHECK(node.nlink == 3);
    CHECK(node.size == 4 * MFS_DIRENT_SIZE);

    baseline = free_blocks();
    printf("== file data: direct and indirect blocks\n");
    for (k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
        printf("-- %u bytes\n", sizes[k]);
        check_file_roundtrip(buf, cmp, "/a/big", sizes[k]);
    }

    /* 验证文件大小上限，再逐步截短，检查间接块回收及保留部分的数据。 */
    printf("== file size limit and truncate\n");
    CHECK(run2(cmd_touch, "/a/max", NULL) == FS_OK);
    ino = lookup("/a/max");
    fill(buf, MFS_MAX_FILE_SIZE, 5);
    CHECK(file_write(ino, 0, buf, MFS_MAX_FILE_SIZE) == (int)MFS_MAX_FILE_SIZE);
    CHECK(file_write(ino, MFS_MAX_FILE_SIZE, buf, 1) == FS_ERR_TOOBIG);
    CHECK(file_write(ino, 0, buf, MFS_MAX_FILE_SIZE + 1) == FS_ERR_TOOBIG);
    CHECK(file_read(ino, MFS_MAX_FILE_SIZE - 100, cmp, 200) == 100);
    CHECK(memcmp(buf + MFS_MAX_FILE_SIZE - 100, cmp, 100) == 0);
    CHECK(file_truncate(ino, 100) == FS_OK);
    CHECK(inode_read(ino, &node) == FS_OK);
    CHECK(node.size == 100 && node.blocks == 1 && node.indirect == 0);
    CHECK(free_blocks() == baseline - 1);
    CHECK(file_truncate(ino, 200) == FS_ERR_INVAL);
    CHECK(file_read(ino, 0, cmp, 100) == 100);
    CHECK(memcmp(buf, cmp, 100) == 0);
    CHECK(file_truncate(ino, 0) == FS_OK);
    CHECK(inode_read(ino, &node) == FS_OK);
    CHECK(node.size == 0 && node.blocks == 0);
    CHECK(free_blocks() == baseline);
    CHECK(remove_file("/a/max") == FS_OK);

    /* 先验证非空目录不能删除，再从叶子向上清理，确认根目录的链接数和空间恢复。 */
    printf("== remove and rmdir\n");
    CHECK(run2(cmd_rmdir, "/a", NULL) == FS_ERR_NOTEMPTY);
    CHECK(run2(cmd_rm, "/a/f.txt", NULL) == FS_OK);
    CHECK(run2(cmd_rm, "/a/f.txt", NULL) == FS_ERR_NOENT);
    CHECK(run2(cmd_rmdir, "/a/b", NULL) == FS_OK);
    CHECK(run2(cmd_rmdir, "/a", NULL) == FS_OK);
    CHECK(lookup("/a") == 0);
    CHECK(inode_read(MFS_ROOT_INO, &node) == FS_OK);
    CHECK(node.nlink == 2);
    CHECK(free_blocks() == MFS_DATA_BLOCKS - 1);
    CHECK(free_inodes() == MFS_INODE_COUNT - 2);

    /* 不同写法的等价路径应定位到同一节点，错误路径则应返回对应的错误码。 */
    printf("== path resolution\n");
    CHECK(run2(cmd_mkdir, "/x", NULL) == FS_OK);
    CHECK(run2(cmd_mkdir, "/x/y", NULL) == FS_OK);
    CHECK(run2(cmd_touch, "/x/f", NULL) == FS_OK);
    strcpy(cwd, "/x");
    CHECK(lookup("y") == lookup("/x/y"));
    CHECK(lookup("./y") == lookup("/x/y"));
    CHECK(lookup("../x/y/.") == lookup("/x/y"));
    CHECK(lookup("y/") == lookup("/x/y"));
    CHECK(lookup("/x//y/") == lookup("/x/y"));
    CHECK(lookup(".") == lookup("/x"));
    CHECK(lookup("..") == MFS_ROOT_INO);
    CHECK(lookup("/") == MFS_ROOT_INO);
    CHECK(lookup("/..") == MFS_ROOT_INO);
    CHECK(lookup_err("/x/f/q") == FS_ERR_NOTDIR);
    CHECK(lookup_err("/x/y/z") == FS_ERR_NOENT);
    CHECK(dir_lookup_parent("/x/y", &parent, leaf) == FS_OK);
    CHECK(parent == lookup("/x") && strcmp(leaf, "y") == 0);
    CHECK(dir_lookup_parent("/x/y/", &parent, leaf) == FS_OK && strcmp(leaf, "y") == 0);
    CHECK(dir_lookup_parent("/", &parent, leaf) == FS_ERR_INVAL);
    CHECK(run2(cmd_cd, "/x/y", NULL) == FS_OK && strcmp(cwd, "/x/y") == 0);
    CHECK(run2(cmd_cd, "..", NULL) == FS_OK && strcmp(cwd, "/x") == 0);

    /* 用单字节字符构造长度为 27 和 28 的名称，分别验证上限和越界行为。 */
    memset(name, 'n', sizeof name);
    name[27] = '\0';
    snprintf(path, sizeof path, "/x/%s", name);
    CHECK(run2(cmd_touch, path, NULL) == FS_OK);
    CHECK(lookup(path) != 0);
    name[27] = 'n';
    name[28] = '\0';
    snprintf(path, sizeof path, "/x/%s", name);
    CHECK(run2(cmd_touch, path, NULL) == FS_ERR_NAMETOOLONG);
    memset(path, 'p', sizeof path - 1);
    path[0] = '/';
    path[sizeof path - 1] = '\0';
    CHECK(lookup_err(path) == FS_ERR_NAMETOOLONG);

    /* 每块只能放 32 个目录项。增加 40 个文件，验证目录能跨块增长并在删除后缩小。 */
    for (i = 0; i < 40; i++) {
        snprintf(path, sizeof path, "/x/file%02d", i);
        CHECK(run2(cmd_touch, path, NULL) == FS_OK);
    }
    CHECK(inode_read(lookup("/x"), &node) == FS_OK);
    CHECK(node.size == 45 * MFS_DIRENT_SIZE);
    CHECK(dir_find(lookup("/x"), "file39", &ino) == FS_OK);
    CHECK(remove_file("/x/file39") == FS_OK);
    CHECK(run2(cmd_touch, "/x/file39", NULL) == FS_OK);
    CHECK(dir_find(lookup("/x"), "file39", &ino) == FS_OK);
    for (i = 0; i < 40; i++) {
        snprintf(path, sizeof path, "/x/file%02d", i);
        CHECK(remove_file(path) == FS_OK);
    }
    CHECK(inode_read(lookup("/x"), &node) == FS_OK);
    CHECK(node.size == 5 * MFS_DIRENT_SIZE);

    /* 检查改名、目标重名，以及目录只能在同一个父目录内改名的限制。 */
    CHECK(run2(cmd_mv, "/x/f", "/x/g") == FS_OK);
    CHECK(lookup("/x/f") == 0);
    CHECK(lookup("/x/g") != 0);
    CHECK(run2(cmd_mv, "/x/g", "/x/y") == FS_ERR_EXISTS);
    CHECK(run2(cmd_mkdir, "/x/d", NULL) == FS_OK);
    CHECK(run2(cmd_mv, "/x/d", "/d2") == FS_ERR_INVAL);
    CHECK(run2(cmd_mv, "/x/d", "/x/d3") == FS_OK);
    CHECK(run2(cmd_rmdir, "/x/d3", NULL) == FS_OK);
    strcpy(cwd, "/");

    /* 分别检查链接本身和最终目标，再覆盖悬空链接、互相引用和自引用三种情况。 */
    printf("== symbolic links\n");
    ino = lookup("/x/g");
    CHECK(dir_symlink("/x/g", "/x/link") == FS_OK);
    CHECK(dir_symlink("/x/g", "/x/link") == FS_ERR_EXISTS);
    CHECK(inode_read(lookup("/x/link"), &node) == FS_OK);
    CHECK(INODE_TYPE(node.mode) == IT_SYMLINK);
    CHECK(file_read(lookup("/x/link"), 0, buf, 200) == 4);
    CHECK(memcmp(buf, "/x/g", 4) == 0);
    CHECK(dir_open("/x/link", &parent) == FS_OK && parent == ino);
    CHECK(dir_symlink("/nowhere", "/dangling") == FS_OK);
    CHECK(dir_open("/dangling", &parent) == FS_ERR_NOENT);
    CHECK(dir_symlink("/l2", "/l1") == FS_OK);
    CHECK(dir_symlink("/l1", "/l2") == FS_OK);
    CHECK(dir_open("/l1", &parent) == FS_ERR_LOOP);
    CHECK(dir_symlink("/self", "/self") == FS_OK);
    CHECK(dir_open("/self", &parent) == FS_ERR_LOOP);
    CHECK(run2(cmd_rm, "/x/link", NULL) == FS_OK);
    CHECK(lookup("/x/link") == 0);

    /* 卸载后重新挂载，核对节点编号、文件内容和符号链接是否保留。 */
    printf("== persistence\n");
    CHECK(file_write(ino, 0, (const uint8_t *)"hello", 5) == 5);
    CHECK(fs_umount() == FS_OK);
    CHECK(fs_umount() == FS_ERR_NO_MOUNT);
    CHECK(dir_lookup("/", &parent) == FS_ERR_NO_MOUNT);
    CHECK(fs_mount(image) == FS_OK);
    CHECK(lookup("/x/g") == ino);
    CHECK(file_read(ino, 0, cmp, 16) == 5);
    CHECK(memcmp(cmp, "hello", 5) == 0);
    CHECK(lookup("/l1") != 0);

    /* 连续写入大文件直到磁盘满，检查部分写入的长度和清理后的资源计数。 */
    printf("== disk full\n");
    baseline = free_blocks();
    base_inodes = free_inodes();
    fill(buf, MFS_MAX_FILE_SIZE, 9);
    for (i = 0; i < 40 && !failed; i++) {
        snprintf(path, sizeof path, "/full%d", i);
        CHECK(run2(cmd_touch, path, NULL) == FS_OK);
        n = file_write(lookup(path), 0, buf, MFS_MAX_FILE_SIZE);
        if (n < 0) {
            CHECK(n == FS_ERR_NOSPC);
            CHECK(inode_read(lookup(path), &node) == FS_OK);
            CHECK(node.size > 0 && node.size < MFS_MAX_FILE_SIZE);
            failed = 1;
        }
    }
    CHECK(failed == 1);
    CHECK(free_blocks() == 0);
    /* 数据块用尽后，已有目录空间仍能容纳空文件，但写入一个字节就需要新块。 */
    CHECK(run2(cmd_touch, "/tiny", NULL) == FS_OK);
    CHECK(file_write(lookup("/tiny"), 0, buf, 1) == FS_ERR_NOSPC);
    CHECK(remove_file("/tiny") == FS_OK);
    for (i = 0; i < 40; i++) {
        snprintf(path, sizeof path, "/full%d", i);
        remove_file(path);
    }
    CHECK(free_blocks() == baseline);
    CHECK(free_inodes() == base_inodes);

    /* 分别尝试挂载普通文本、空文件和不存在的路径，再确认有效镜像仍可使用。 */
    printf("== mount rejects invalid images\n");
    CHECK(fs_umount() == FS_OK);
    jf = fopen(junk, "wb");
    if (jf != NULL) {
        fputs("this is not a MiniFS image, it is just some text", jf);
        fclose(jf);
    }
    CHECK(jf != NULL);
    CHECK(fs_mount(junk) == FS_ERR_BADIMAGE);
    jf = fopen(junk, "wb");
    if (jf != NULL) {
        fclose(jf);
    }
    CHECK(jf != NULL);
    CHECK(fs_mount(junk) == FS_ERR_BADIMAGE);
    CHECK(fs_mount("/tmp/minifs_missing.img") == FS_ERR_IO);
    CHECK(fs_mount(image) == FS_OK);
    CHECK(lookup("/x/g") == ino);
    CHECK(fs_umount() == FS_OK);
    unlink(junk);
    unlink(image);

    free(buf);
    free(cmp);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
