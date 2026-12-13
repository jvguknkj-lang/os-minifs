/*
 * 目录层：把用户输入的路径转换成索引节点（inode）编号。
 * 目录的内容是一组定长目录项，每项把一个名字映射到一个编号。
 * 例如查找 /study/g.txt，要先在根目录找 study，再到 study 中找 g.txt。
 */
#include "minifs.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* 保存虚拟磁盘内的当前工作目录，不改变宿主系统的工作目录。 */
char cwd[MFS_PATH_MAX_LEN + 1] = "/";

/* 目录的时间字段以秒为单位，使用与磁盘结构一致的整数类型。 */
static uint32_t now(void)
{
    return (uint32_t)time(NULL);
}

/* 将底层错误码转换成提示，并标明出错的命令和路径。 */
static void report(const char *cmd, const char *target, int err)
{
    printf("%s: %s: %s\n", cmd, target, fs_strerror(err));
}

/* 两个特殊目录项分别指向自身和父目录，遍历时需要单独处理。 */
static int is_dot_entry(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

/*
 * 只整理路径字符串，不检查路径是否存在，也不读取磁盘。
 * 例如当前目录是 /study 时，g.txt 变成 /study/g.txt，
 * 而 study/g.txt 会变成 /study/study/g.txt。
 */
static int normalize(const char *path, char *out)
{
    size_t len;
    int count = 0;
    int i;
    size_t pos = 0;
    const char *parts[MFS_MAX_PATH_DEPTH];
    size_t lens[MFS_MAX_PATH_DEPTH];
    char full[2 * MFS_PATH_MAX_LEN + 2];
    const char *p;

    if (path == NULL) {
        return FS_ERR_INVAL;
    }
    len = strlen(path);
    if (len == 0 || len > MFS_PATH_MAX_LEN) {
        return FS_ERR_INVAL;
    }
    /* 绝对路径从根目录开始；相对路径先拼接当前工作目录。 */
    if (path[0] == '/') {
        full[0] = '\0';
    } else {
        strcpy(full, cwd);
        strcat(full, "/");
    }
    strcat(full, path);

    /* 用 parts 和 lens 分别记录每段名称的起点和字节数，count 相当于栈顶。 */
    for (p = full; *p != '\0';) {
        const char *start;
        size_t n;

        /* 跳过连续的分隔符，末尾的斜杠也不会产生空名称。 */
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        n = (size_t)(p - start);
        /* “.”表示停在原处；“..”弹出上一段，已经在根目录时不再回退。 */
        if (n == 1 && start[0] == '.') {
            continue;
        }
        if (n == 2 && start[0] == '.' && start[1] == '.') {
            if (count > 0) {
                count--;
            }
            continue;
        }
        /* 限制的是单段名称的字节数，多字节字符可能占用多个字节。 */
        if (n > MFS_NAME_MAX_LEN) {
            return FS_ERR_NAMETOOLONG;
        }
        if (count >= MFS_MAX_PATH_DEPTH) {
            return FS_ERR_INVAL;
        }
        parts[count] = start;
        lens[count] = n;
        count++;
    }

    /* 没有剩余分量时仍要输出根路径 /，而不是空字符串。 */
    if (count == 0) {
        out[0] = '/';
        out[1] = '\0';
        return FS_OK;
    }
    for (i = 0; i < count; i++) {
        out[pos++] = '/';
        memcpy(out + pos, parts[i], lens[i]);
        pos += lens[i];
    }
    out[pos] = '\0';
    return FS_OK;
}

/* 原地将斜杠替换为字符串结束符。各段指针借用 abs 的存储空间。 */
static int split_components(char *abs, const char *parts[])
{
    int count = 0;
    char *p = abs;

    while (*p != '\0') {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (count < MFS_MAX_PATH_DEPTH) {
            parts[count++] = p;
        }
        while (*p != '\0' && *p != '/') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    return count;
}

/* 从根目录开始查找前 count 段。查找成功后才把最终编号写入 ino。 */
static int resolve(const char *parts[], int count, uint32_t *ino)
{
    int r;
    int i;
    uint32_t cur = MFS_ROOT_INO;
    struct minifs_inode node;

    for (i = 0; i < count; i++) {
        r = inode_read(cur, &node);
        if (r != FS_OK) {
            return r;
        }
        /* 只有目录才能继续按名称查找下一层，普通文件不能用作父目录。 */
        if (INODE_TYPE(node.mode) != IT_DIR) {
            return FS_ERR_NOTDIR;
        }
        r = dir_find(cur, parts[i], &cur);
        if (r != FS_OK) {
            return r;
        }
    }
    *ino = cur;
    return FS_OK;
}

/* 查找路径本身；若最后一项是符号链接，返回链接自己的编号。 */
int dir_lookup(const char *path, uint32_t *ino)
{
    int r;
    char abs[MFS_PATH_MAX_LEN + 1];
    const char *parts[MFS_MAX_PATH_DEPTH];

    if (!fs_mounted()) {
        return FS_ERR_NO_MOUNT;
    }
    r = normalize(path, abs);
    if (r != FS_OK) {
        return r;
    }
    return resolve(parts, split_components(abs, parts), ino);
}

/*
 * 创建或删除时需要定位父目录，最后一个名字本身可以尚不存在。
 * 例如 /study/g.txt 返回 /study 的编号和名称 g.txt。
 */
int dir_lookup_parent(const char *path, uint32_t *parent_ino, char leaf[MFS_NAME_MAX_LEN + 1])
{
    int r;
    int count;
    char abs[MFS_PATH_MAX_LEN + 1];
    const char *parts[MFS_MAX_PATH_DEPTH];

    if (!fs_mounted()) {
        return FS_ERR_NO_MOUNT;
    }
    r = normalize(path, abs);
    if (r != FS_OK) {
        return r;
    }
    count = split_components(abs, parts);
    /* 根路径没有可供增删的末级名称。 */
    if (count == 0) {
        return FS_ERR_INVAL;
    }
    r = resolve(parts, count - 1, parent_ino);
    if (r != FS_OK) {
        return r;
    }
    strcpy(leaf, parts[count - 1]);
    return FS_OK;
}

/* 打开文件时跟随末级符号链接；中间路径分量仍按普通目录查找。 */
int dir_open(const char *path, uint32_t *ino)
{
    int r;
    int depth;
    char cur[MFS_PATH_MAX_LEN + 1];
    char target[MFS_PATH_MAX_LEN + 1];
    struct minifs_inode node;

    strcpy(cur, path);
    /* 限制查找轮数，避免自指或多个链接互相引用时无限循环。 */
    for (depth = 0; depth < MFS_SYMLINK_MAX_DEPTH; depth++) {
        r = dir_lookup(cur, ino);
        if (r != FS_OK) {
            return r;
        }
        r = inode_read(*ino, &node);
        if (r != FS_OK) {
            return r;
        }
        if (INODE_TYPE(node.mode) != IT_SYMLINK) {
            return FS_OK;
        }
        /* 链接内容是目标路径的原始字节，读出后还需要补字符串结束符。 */
        r = file_read(*ino, 0, (uint8_t *)target, sizeof target - 1);
        if (r < 0) {
            return r;
        }
        target[r] = '\0';
        strcpy(cur, target);
    }
    return FS_ERR_LOOP;
}

/* 目录按文件读写。偏移量以字节为单位，读不满一个目录项视为出错。 */
static int read_entry(uint32_t dir, uint32_t off, struct minifs_dirent *de)
{
    int n = file_read(dir, off, (uint8_t *)de, sizeof *de);

    return n == (int)sizeof *de ? FS_OK : (n < 0 ? n : FS_ERR_IO);
}

/* 只在给定目录内查找一个名字，不解析多级路径。 */
int dir_find(uint32_t dir, const char *name, uint32_t *ino)
{
    int r;
    uint32_t off;
    struct minifs_dirent de;
    struct minifs_inode node;

    r = inode_read(dir, &node);
    if (r != FS_OK) {
        return r;
    }
    if (INODE_TYPE(node.mode) != IT_DIR) {
        return FS_ERR_NOTDIR;
    }
    if (strlen(name) > MFS_NAME_MAX_LEN) {
        return FS_ERR_NOENT;
    }
    /* 每次前进一个目录项，编号为 0 的槽位未使用，不能参与匹配。 */
    for (off = 0; off + MFS_DIRENT_SIZE <= node.size; off += MFS_DIRENT_SIZE) {
        r = read_entry(dir, off, &de);
        if (r != FS_OK) {
            return r;
        }
        if (de.ino != 0 && strncmp(de.name, name, sizeof de.name) == 0) {
            *ino = de.ino;
            return FS_OK;
        }
    }
    return FS_ERR_NOENT;
}

/* 依次访问有效目录项，包括“.”和“..”。回调可通过 arg 累积结果。 */
int dir_foreach(uint32_t dir, dirent_visitor visit, void *arg)
{
    int r;
    uint32_t off;
    struct minifs_dirent de;
    struct minifs_inode node;

    r = inode_read(dir, &node);
    if (r != FS_OK) {
        return r;
    }
    if (INODE_TYPE(node.mode) != IT_DIR) {
        return FS_ERR_NOTDIR;
    }
    for (off = 0; off + MFS_DIRENT_SIZE <= node.size; off += MFS_DIRENT_SIZE) {
        r = read_entry(dir, off, &de);
        if (r != FS_OK) {
            return r;
        }
        if (de.ino == 0) {
            continue;
        }
        /* 非零返回值立即终止遍历，既可传递错误，也可表示已找到所需条目。 */
        r = visit(de.ino, de.name, arg);
        if (r != FS_OK) {
            return r;
        }
    }
    return FS_OK;
}

/* 把名称与已有的索引节点关联起来。此处不负责分配索引节点。 */
int dir_add(uint32_t dir, const char *name, uint32_t ino)
{
    int r;
    int n;
    size_t len;
    uint32_t off;
    uint32_t free_off;
    struct minifs_dirent de;
    struct minifs_inode node;

    len = strlen(name);
    if (len == 0 || len > MFS_NAME_MAX_LEN || strchr(name, '/') != NULL) {
        return FS_ERR_NAMETOOLONG;
    }
    r = inode_read(dir, &node);
    if (r != FS_OK) {
        return r;
    }
    if (INODE_TYPE(node.mode) != IT_DIR) {
        return FS_ERR_NOTDIR;
    }
    /* 默认追加到末尾。遇到空槽先记录位置，继续扫描以排除后面有重名项。 */
    free_off = node.size;
    for (off = 0; off + MFS_DIRENT_SIZE <= node.size; off += MFS_DIRENT_SIZE) {
        r = read_entry(dir, off, &de);
        if (r != FS_OK) {
            return r;
        }
        if (de.ino == 0 && free_off == node.size) {
            free_off = off;
        }
        if (de.ino != 0 && strcmp(de.name, name) == 0) {
            return FS_ERR_EXISTS;
        }
    }
    /* 先清零再复制名称，保证名称末尾和剩余空间都是零。 */
    memset(&de, 0, sizeof de);
    de.ino = ino;
    memcpy(de.name, name, len);
    n = file_write(dir, free_off, (uint8_t *)&de, sizeof de);
    if (n != (int)sizeof de) {
        return n < 0 ? n : FS_ERR_IO;
    }
    /* 写入可能扩大目录并分配新块。重新读取节点，避免用旧大小和旧块号覆盖这些更新。 */
    r = inode_read(dir, &node);
    if (r != FS_OK) {
        return r;
    }
    node.mtime = node.atime = now();
    return inode_write(dir, &node);
}

/* 在指定字节偏移写入一条完整记录，将写入字节数转换为目录层状态码。 */
static int write_entry(uint32_t dir, uint32_t off, const struct minifs_dirent *de)
{
    int n = file_write(dir, off, (const uint8_t *)de, sizeof *de);

    return n == (int)sizeof *de ? FS_OK : (n < 0 ? n : FS_ERR_IO);
}

/* 仅删除名字，是否释放对应的索引节点由调用方决定，移动文件时也会用到。 */
int dir_remove(uint32_t dir, const char *name)
{
    int r;
    uint32_t off;
    uint32_t last;
    uint32_t cand;
    struct minifs_dirent de;
    struct minifs_dirent move;
    struct minifs_inode node;

    /* 不允许直接移除指向自身或父目录的特殊条目。 */
    if (is_dot_entry(name)) {
        return FS_ERR_INVAL;
    }
    r = inode_read(dir, &node);
    if (r != FS_OK) {
        return r;
    }
    if (INODE_TYPE(node.mode) != IT_DIR) {
        return FS_ERR_NOTDIR;
    }
    for (off = 0; off + MFS_DIRENT_SIZE <= node.size; off += MFS_DIRENT_SIZE) {
        r = read_entry(dir, off, &de);
        if (r != FS_OK) {
            return r;
        }
        if (de.ino != 0 && strcmp(de.name, name) == 0) {
            break;
        }
    }
    if (off + MFS_DIRENT_SIZE > node.size) {
        return FS_ERR_NOENT;
    }

    /* last 是末项的起始偏移，也是缩短一项后的新目录长度。 */
    last = node.size - MFS_DIRENT_SIZE;
    if (off != last) {
        r = read_entry(dir, last, &de);
        if (r != FS_OK) {
            return r;
        }
        if (!is_dot_entry(de.name)) {
            /* 用末项填补删除位置，避免逐一前移后面的条目；目录顺序可能改变。 */
            r = write_entry(dir, off, &de);
            if (r != FS_OK) {
                return r;
            }
        } else {
            /* 若末项是特殊条目，向前寻找可移动的有效项，跳过开头两个保留位置。 */
            move.ino = 0;
            for (cand = last; cand > 2 * MFS_DIRENT_SIZE;) {
                cand -= MFS_DIRENT_SIZE;
                if (cand == off) {
                    break;
                }
                r = read_entry(dir, cand, &move);
                if (r != FS_OK) {
                    return r;
                }
                if (move.ino != 0) {
                    break;
                }
            }
            if (move.ino != 0) {
                r = write_entry(dir, off, &move);
                if (r == FS_OK) {
                    r = write_entry(dir, cand, &de);
                }
                if (r != FS_OK) {
                    return r;
                }
            }
        }
    }
    /* 缩短目录文件，交给文件层回收不再使用的整块空间。 */
    return file_truncate(dir, last);
}

/* 符号链接有独立的索引节点，内容是目标路径。创建时不要求目标已经存在。 */
int dir_symlink(const char *target, const char *link)
{
    int r;
    int n;
    uint32_t parent;
    uint32_t ino;
    char leaf[MFS_NAME_MAX_LEN + 1];

    if (strlen(target) == 0 || strlen(target) > MFS_PATH_MAX_LEN) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(link, &parent, leaf);
    if (r != FS_OK) {
        return r;
    }
    r = dir_find(parent, leaf, &ino);
    if (r == FS_OK) {
        return FS_ERR_EXISTS;
    }
    if (r != FS_ERR_NOENT) {
        return r;
    }
    r = file_create(IT_SYMLINK, 0777, &ino);
    if (r != FS_OK) {
        return r;
    }
    /* 先写入目标路径，再把链接名加入父目录；任一步失败都尝试回收新节点。 */
    n = file_write(ino, 0, (const uint8_t *)target, (uint32_t)strlen(target));
    if (n < 0) {
        file_unlink(ino);
        return n;
    }
    r = dir_add(parent, leaf, ino);
    if (r != FS_OK) {
        file_unlink(ino);
        return r;
    }
    return FS_OK;
}

/* 首字符表示文件类型，后九位按所有者、所属组、其他用户的顺序显示读写执行权限。 */
void dir_format_mode(uint32_t mode, char *out)
{
    static const char letters[] = "rwx";
    uint32_t type = INODE_TYPE(mode);
    uint32_t perm = INODE_PERM(mode);
    int i;

    out[0] = type == IT_DIR ? 'd' : type == IT_SYMLINK ? 'l' : '-';
    for (i = 0; i < 9; i++) {
        out[1 + i] = (perm & (1u << (8 - i))) ? letters[i % 3] : '-';
    }
    out[10] = '\0';
}

/* 参数个数不含命令名。数量不符时打印用法并返回假。 */
int args_ok(const char *cmd, const char *usage, int argc, int min, int max)
{
    if (argc - 1 < min || argc - 1 > max) {
        printf("%s: usage: %s %s\n", cmd, cmd, usage);
        return 0;
    }
    return 1;
}

/* 创建一级目录：定位父目录、检查重名、初始化子目录，最后更新父目录。 */
int cmd_mkdir(int argc, char **argv)
{
    int r;
    uint32_t parent;
    uint32_t child;
    char leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_dirent dot = {.ino = 0, .name = "."};
    struct minifs_dirent dotdot = {.ino = 0, .name = ".."};
    struct minifs_inode node;

    if (!args_ok(argv[0], "<dir>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(argv[1], &parent, leaf);
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    /* 只有明确返回名称不存在时才能继续，其他错误不能当成空闲位置。 */
    r = dir_find(parent, leaf, &child);
    if (r == FS_OK) {
        r = FS_ERR_EXISTS;
        report(argv[0], argv[1], r);
        return r;
    }
    if (r != FS_ERR_NOENT) {
        report(argv[0], argv[1], r);
        return r;
    }

    /* 先初始化子目录，再让父目录指向它，避免通过目录名访问尚未初始化的内容。 */
    r = file_create(IT_DIR, 0755, &child);
    if (r == FS_OK) {
        /* 初始链接数为 2：父目录中的新名字和子目录内指向自身的“.”条目。 */
        memset(&node, 0, sizeof node);
        r = inode_read(child, &node);
        node.nlink = 2;
        if (r == FS_OK) {
            r = inode_write(child, &node);
        }
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    /* 前两项固定为“.”和“..”，分别占用偏移 0 和 32 处的目录项。 */
    dot.ino = child;
    dotdot.ino = parent;
    r = write_entry(child, 0, &dot);
    if (r == FS_OK) {
        r = write_entry(child, MFS_DIRENT_SIZE, &dotdot);
    }
    if (r == FS_OK) {
        r = dir_add(parent, leaf, child);
    }
    if (r != FS_OK) {
        file_unlink(child);
        report(argv[0], argv[1], r);
        return r;
    }
    /* 新子目录的“..”条目指向父目录，因此父目录的链接数也要加一。 */
    r = inode_read(parent, &node);
    if (r == FS_OK) {
        node.nlink++;
        node.mtime = node.atime = now();
        r = inode_write(parent, &node);
    }
    status("mkdir: created directory '%s'\n", argv[1]);
    return r;
}

/* 空目录也包含“.”和“..”。遇到第一项其他内容就返回 1，提前结束遍历。 */
static int found_ordinary_entry(uint32_t ino, const char *name, void *arg)
{
    (void)ino;
    (void)arg;
    return is_dot_entry(name) ? FS_OK : 1;
}

/* 只能删除空目录。先确认目标类型和内容，再修改父子目录的关系。 */
int cmd_rmdir(int argc, char **argv)
{
    int r;
    uint32_t parent;
    uint32_t child;
    char leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<dir>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(argv[1], &parent, leaf);
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    if (is_dot_entry(leaf)) {
        r = FS_ERR_INVAL;
        report(argv[0], argv[1], r);
        return r;
    }
    r = dir_find(parent, leaf, &child);
    if (r == FS_OK) {
        r = inode_read(child, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) != IT_DIR) {
        r = FS_ERR_NOTDIR;
    }
    if (r == FS_OK) {
        r = dir_foreach(child, found_ordinary_entry, NULL);
        if (r == 1) {
            r = FS_ERR_NOTEMPTY;
        }
    }
    /* 先移除父目录中的名字，再释放子目录节点，避免留下指向已释放节点的目录项。 */
    if (r == FS_OK) {
        r = dir_remove(parent, leaf);
    }
    if (r == FS_OK) {
        r = file_unlink(child);
    }
    if (r == FS_OK) {
        r = inode_read(parent, &node);
    }
    if (r == FS_OK) {
        /* 子目录消失后，父目录少了一个来自“..”条目的引用。 */
        node.nlink--;
        node.mtime = node.atime = now();
        r = inode_write(parent, &node);
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    status("rmdir: removed directory '%s'\n", argv[1]);
    return FS_OK;
}

/* 已存在的非目录对象只更新时间，不清空内容；新文件需要分配节点并登记名字。 */
int cmd_touch(int argc, char **argv)
{
    int r;
    uint32_t parent;
    uint32_t ino;
    char leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<file>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(argv[1], &parent, leaf);
    if (r == FS_OK) {
        r = dir_find(parent, leaf, &ino);
    }
    if (r == FS_OK) {
        r = inode_read(ino, &node);
        if (r == FS_OK && INODE_TYPE(node.mode) == IT_DIR) {
            r = FS_ERR_ISDIR;
        }
        if (r == FS_OK) {
            node.mtime = node.atime = now();
            r = inode_write(ino, &node);
        }
    } else if (r == FS_ERR_NOENT) {
        /* 创建分支依赖父目录查找成功后得到的 parent 和 leaf。 */
        r = file_create(IT_FILE, 0644, &ino);
        if (r == FS_OK) {
            r = dir_add(parent, leaf, ino);
        }
        if (r != FS_OK) {
            file_unlink(ino);
        }
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    return FS_OK;
}

/* 删除普通文件或链接本身，不跟随链接去删除目标；目录交给 rmdir 处理。 */
int cmd_rm(int argc, char **argv)
{
    int r;
    uint32_t parent;
    uint32_t ino;
    char leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<file>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(argv[1], &parent, leaf);
    if (r == FS_OK && is_dot_entry(leaf)) {
        r = FS_ERR_INVAL;
    }
    if (r == FS_OK) {
        r = dir_find(parent, leaf, &ino);
    }
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) == IT_DIR) {
        r = FS_ERR_ISDIR;
    }
    if (r == FS_OK) {
        r = dir_remove(parent, leaf);
    }
    if (r == FS_OK) {
        r = file_unlink(ino);
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    status("rm: removed '%s'\n", argv[1]);
    return FS_OK;
}

/* 移动和改名只改变目录项，文件内容和索引节点编号不变。 */
int cmd_mv(int argc, char **argv)
{
    int r;
    uint32_t old_parent;
    uint32_t new_parent;
    uint32_t ino;
    uint32_t existing;
    char old_leaf[MFS_NAME_MAX_LEN + 1];
    char new_leaf[MFS_NAME_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<old> <new>", argc, 2, 2)) {
        return FS_ERR_INVAL;
    }
    r = dir_lookup_parent(argv[1], &old_parent, old_leaf);
    if (r == FS_OK && is_dot_entry(old_leaf)) {
        r = FS_ERR_INVAL;
    }
    if (r == FS_OK) {
        r = dir_find(old_parent, old_leaf, &ino);
    }
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK) {
        r = dir_lookup_parent(argv[2], &new_parent, new_leaf);
    }
    if (r == FS_OK && is_dot_entry(new_leaf)) {
        r = FS_ERR_INVAL;
    }
    /* 目标名称已被占用时拒绝覆盖。 */
    if (r == FS_OK && dir_find(new_parent, new_leaf, &existing) == FS_OK) {
        r = FS_ERR_EXISTS;
    }
    /* 跨目录移动子目录还要修改“..”条目、维护父目录链接数并检查环路，这里只允许同级改名。 */
    if (r == FS_OK && INODE_TYPE(node.mode) == IT_DIR && old_parent != new_parent) {
        r = FS_ERR_INVAL;
    }
    /* 先登记新名字再删除旧名字。若后一步失败，尝试撤销刚添加的目录项。 */
    if (r == FS_OK) {
        r = dir_add(new_parent, new_leaf, ino);
    }
    if (r == FS_OK) {
        r = dir_remove(old_parent, old_leaf);
        if (r != FS_OK) {
            dir_remove(new_parent, new_leaf);
        }
    }
    if (r == FS_OK) {
        node.ctime = now();
        r = inode_write(ino, &node);
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    status("mv: '%s' -> '%s'\n", argv[1], argv[2]);
    return FS_OK;
}

/* 列表命令的两次遍历共享显示选项、待显示项数和已输出项数。 */
struct ls_ctx {
    int longfmt;
    int all;
    int count;
    int shown;
};

/* 统计时使用与打印时相同的过滤条件，保证总数与输出一致。 */
static int count_entry(uint32_t ino, const char *name, void *arg)
{
    struct ls_ctx *ctx = arg;

    (void)ino;
    if (!ctx->all && is_dot_entry(name)) {
        return FS_OK;
    }
    ctx->count++;
    return FS_OK;
}

/* 详细模式需读取节点元数据；简短模式只输出名称，每四项换行。 */
static int print_entry(uint32_t ino, const char *name, void *arg)
{
    struct ls_ctx *ctx = arg;
    struct minifs_inode node;
    char mode[12];
    char when[20];

    if (!ctx->all && is_dot_entry(name)) {
        return FS_OK;
    }
    if (ctx->longfmt) {
        if (inode_read(ino, &node) != FS_OK) {
            return FS_ERR_IO;
        }
        dir_format_mode(node.mode, mode);
        fs_format_time(node.mtime, when, sizeof when);
        printf("%s %3u %-4s %8u %s %s\n", mode, node.nlink,
               node.uid == 0 ? "root" : "user", node.size, when, name);
    } else {
        printf("%-24s", name);
        ctx->shown++;
        if (ctx->shown % 4 == 0) {
            putchar('\n');
        }
    }
    return FS_OK;
}

/* 默认列出当前目录。选项可组合使用，例如 -la 同时显示详细信息和两个特殊条目。 */
int cmd_ls(int argc, char **argv)
{
    int r;
    int i;
    int have_path = 0;
    const char *path = ".";
    uint32_t ino;
    struct minifs_inode node;
    struct ls_ctx ctx = {0, 0, 0, 0};

    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            for (const char *opt = argv[i] + 1; *opt != '\0'; opt++) {
                if (*opt == 'l') {
                    ctx.longfmt = 1;
                } else if (*opt == 'a') {
                    ctx.all = 1;
                } else {
                    printf("ls: invalid option '%c'\n", *opt);
                    return FS_ERR_INVAL;
                }
            }
        } else if (!have_path) {
            path = argv[i];
            have_path = 1;
        } else {
            printf("ls: usage: ls [-l] [path]\n");
            return FS_ERR_INVAL;
        }
    }

    r = dir_open(path, &ino);
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) != IT_DIR) {
        r = FS_ERR_NOTDIR;
    }
    if (r != FS_OK) {
        report(argv[0], path, r);
        return r;
    }
    /* 详细模式先统计再打印；简短模式只需遍历一次。 */
    if (ctx.longfmt) {
        dir_foreach(ino, count_entry, &ctx);
        printf("total %d\n", ctx.count);
    }
    r = dir_foreach(ino, print_entry, &ctx);
    if (r == FS_OK && !ctx.longfmt) {
        if (ctx.shown % 4 != 0) {
            putchar('\n');
        }
        if (ctx.shown == 0) {
            printf("(empty directory)\n");
        }
    }
    return r;
}

/* 检查目标存在且是目录，成功后才用规范化的绝对路径替换 cwd。 */
int cmd_cd(int argc, char **argv)
{
    int r;
    uint32_t ino;
    char abs[MFS_PATH_MAX_LEN + 1];
    struct minifs_inode node;

    if (!args_ok(argv[0], "<dir>", argc, 1, 1)) {
        return FS_ERR_INVAL;
    }
    r = dir_open(argv[1], &ino);
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) != IT_DIR) {
        r = FS_ERR_NOTDIR;
    }
    if (r == FS_OK) {
        r = normalize(argv[1], abs);
    }
    if (r != FS_OK) {
        report(argv[0], argv[1], r);
        return r;
    }
    strcpy(cwd, abs);
    return FS_OK;
}

/* 输出当前虚拟目录，而不是镜像文件在宿主系统中的位置。 */
int cmd_pwd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!fs_mounted()) {
        printf("pwd: %s\n", fs_strerror(FS_ERR_NO_MOUNT));
        return FS_ERR_NO_MOUNT;
    }
    printf("%s\n", cwd);
    return FS_OK;
}

/* 目录树每层各自保存缩进、当前位置和深度，子树统计值在递归返回后传回上层。 */
struct tree_ctx {
    const char *prefix;
    int index;
    int total;
    int depth;
    int dirs;
    int files;
    int err;
};

/* 统计所有有效目录项，包括打印时会跳过的“.”和“..”。 */
static int count_any(uint32_t ino, const char *name, void *arg)
{
    (void)ino;
    (void)name;
    *(int *)arg += 1;
    return FS_OK;
}

/* 深度优先输出目录树。每处理一个子目录，先列出其内容再继续访问同级项。 */
static int print_tree_entry(uint32_t ino, const char *name, void *arg)
{
    struct tree_ctx *ctx = arg;
    struct minifs_inode node;
    char prefix[2 * MFS_PATH_MAX_LEN];
    int last;

    /* 跳过指向自身和父目录的条目，防止递归回到已经访问的目录。 */
    if (is_dot_entry(name)) {
        return FS_OK;
    }
    last = ctx->index == ctx->total - 1;
    if (inode_read(ino, &node) != FS_OK) {
        ctx->err = FS_ERR_IO;
        return ctx->err;
    }
    printf("%s%s %s", ctx->prefix, last ? "+--" : "|--", name);
    /* 链接只展示目标路径，计入文件数，不沿着目标继续递归。 */
    if (INODE_TYPE(node.mode) == IT_SYMLINK) {
        char target[MFS_PATH_MAX_LEN + 1];
        int n = file_read(ino, 0, (uint8_t *)target, sizeof target - 1);

        if (n > 0) {
            target[n] = '\0';
            printf(" -> %s", target);
        }
        ctx->files++;
    } else if (INODE_TYPE(node.mode) == IT_DIR) {
        ctx->dirs++;
    } else {
        ctx->files++;
    }
    putchar('\n');
    ctx->index++;

    /* 只展开真正的目录，并限制递归深度，避免目录过深耗尽栈空间。 */
    if (INODE_TYPE(node.mode) == IT_DIR && ctx->depth < MFS_TREE_MAX_DEPTH) {
        struct tree_ctx sub;

        /* 当前分支之后还有同级项时，下一层前缀保留竖线。 */
        snprintf(prefix, sizeof prefix, "%s%s", ctx->prefix, last ? "    " : "|   ");
        sub.prefix = prefix;
        sub.index = 0;
        sub.total = 0;
        sub.depth = ctx->depth + 1;
        sub.dirs = ctx->dirs;
        sub.files = ctx->files;
        sub.err = FS_OK;
        dir_foreach(ino, count_any, &sub.total);
        dir_foreach(ino, print_tree_entry, &sub);
        /* 子树从父层已有的统计值开始累加，返回时直接接收结果，避免重复计数。 */
        ctx->dirs = sub.dirs;
        ctx->files = sub.files;
        if (sub.err != FS_OK) {
            ctx->err = sub.err;
        }
    }
    return FS_OK;
}

/* tree 默认从当前目录展开；传入 / 则从整个虚拟磁盘的根目录展开。 */
int cmd_tree(int argc, char **argv)
{
    int r;
    const char *path = ".";
    uint32_t ino;
    struct minifs_inode node;
    struct tree_ctx ctx;

    if (!args_ok(argv[0], "[path]", argc, 0, 1)) {
        return FS_ERR_INVAL;
    }
    if (argc == 2) {
        path = argv[1];
    }
    r = dir_open(path, &ino);
    if (r == FS_OK) {
        r = inode_read(ino, &node);
    }
    if (r == FS_OK && INODE_TYPE(node.mode) != IT_DIR) {
        r = FS_ERR_NOTDIR;
    }
    if (r != FS_OK) {
        report(argv[0], path, r);
        return r;
    }
    printf("%s\n", path);
    ctx.prefix = "";
    ctx.index = 0;
    ctx.total = 0;
    ctx.depth = 0;
    ctx.dirs = 0;
    ctx.files = 0;
    ctx.err = FS_OK;
    dir_foreach(ino, count_any, &ctx.total);
    dir_foreach(ino, print_tree_entry, &ctx);
    printf("%d directories, %d files\n", ctx.dirs, ctx.files);
    return ctx.err;
}
