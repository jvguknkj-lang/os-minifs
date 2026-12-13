/* 文件层：用索引节点编号访问内容，为普通文件、目录和符号链接提供统一的字节读写接口。 */
#include "minifs.h"

#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* 将系统时间转换为节点时间字段使用的秒数。 */
static uint32_t now(void)
{
    return (uint32_t)time(NULL);
}

/* 长度向上取整到数据块数，最后不足一块的部分也需要保留；不含索引块。 */
static uint32_t block_count(uint32_t size)
{
    return (size + MFS_BLOCK_SIZE - 1) / MFS_BLOCK_SIZE;
}

/* 先分配并初始化节点，暂不分配内容块。把文件名写进父目录是目录层的职责。 */
int file_create(uint32_t type, uint32_t perm, uint32_t *ino)
{
    int r;
    uint32_t n;
    uint32_t stamp;
    struct minifs_inode node;

    r = inode_alloc(&n);
    if (r != FS_OK) {
        return r;
    }
    memset(&node, 0, sizeof node);
    node.mode = INODE_MODE(type, perm);
    node.nlink = 1;
    node.uid = (uint32_t)geteuid();
    node.gid = (uint32_t)getegid();
    stamp = now();
    node.atime = node.mtime = node.ctime = stamp;
    /* 节点初始化写入失败时归还编号，避免占用一个无法使用的节点。 */
    r = inode_write(n, &node);
    if (r != FS_OK) {
        inode_free(n);
        return r;
    }
    *ino = n;
    return FS_OK;
}

/* 移除一个引用。若还有其他链接，只减少计数；否则先释放内容，再回收节点。 */
int file_unlink(uint32_t ino)
{
    int r;
    struct minifs_inode node;

    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    if (INODE_TYPE(node.mode) == IT_DIR && node.nlink > 0) {
        /* 删除空目录时，目录自身的“.”条目也随之消失，需先扣除这一次引用。 */
        node.nlink--;
    }
    if (node.nlink > 1) {
        node.nlink--;
        node.ctime = now();
        return inode_write(ino, &node);
    }
    r = file_truncate(ino, 0);
    if (r != FS_OK) {
        return r;
    }
    return inode_free(ino);
}

/*
 * 把文件内从 0 开始的逻辑块号 index 转换成镜像块号。
 * alloc 为 0 时仅查询，未分配的块返回块号 0；非零时按需分配。
 */
int file_block(uint32_t ino, uint32_t index, int alloc, uint32_t *blk)
{
    int r;
    uint32_t entry;
    uint32_t slot;
    uint8_t buf[MFS_BLOCK_SIZE];
    struct minifs_inode node;

    if (index >= MFS_MAX_FILE_BLOCKS) {
        return FS_ERR_TOOBIG;
    }
    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }

    /* 前六个逻辑块直接在节点中查找，不需要额外读取索引块。 */
    if (index < MFS_DIRECT_BLOCKS) {
        if (node.direct[index] != 0 || !alloc) {
            *blk = node.direct[index];
            return FS_OK;
        }
        r = block_alloc(blk);
        if (r != FS_OK) {
            return r;
        }
        /* 新块先清零，避免只写入部分内容时暴露上一个文件的数据。 */
        r = block_zero(*blk);
        if (r != FS_OK) {
            return r;
        }
        node.direct[index] = *blk;
        node.blocks++;
        return inode_write(ino, &node);
    }

    /* 首次写入间接寻址范围时，先分配一块存放块号的索引表。 */
    if (node.indirect == 0) {
        if (!alloc) {
            *blk = 0;
            return FS_OK;
        }
        r = block_alloc(&node.indirect);
        if (r != FS_OK) {
            return r;
        }
        r = block_zero(node.indirect);
        if (r != FS_OK) {
            return r;
        }
        /* 索引表本身也占用一个磁盘块，但不计入文件的字节长度。 */
        node.blocks++;
        r = inode_write(ino, &node);
        if (r != FS_OK) {
            return r;
        }
    }

    /* 扣除直接块后计算表内字节偏移。例如逻辑块 6 对应第一个表项，偏移为 0。 */
    slot = (index - MFS_DIRECT_BLOCKS) * 4;
    r = block_read(node.indirect, buf);
    if (r != FS_OK) {
        return r;
    }
    memcpy(&entry, buf + slot, 4);
    if (entry != 0 || !alloc) {
        *blk = entry;
        return FS_OK;
    }
    r = block_alloc(&entry);
    if (r != FS_OK) {
        return r;
    }
    r = block_zero(entry);
    if (r != FS_OK) {
        return r;
    }
    /* 把新数据块号写回间接索引表，再更新节点记录的占用块数。 */
    memcpy(buf + slot, &entry, 4);
    r = block_write(node.indirect, buf);
    if (r != FS_OK) {
        return r;
    }
    node.blocks++;
    r = inode_write(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    *blk = entry;
    return FS_OK;
}

/* 从 off 开始最多读 len 字节。到达文件末尾返回 0，读取错误返回负值。 */
int file_read(uint32_t ino, uint32_t off, uint8_t *buf, uint32_t len)
{
    int r;
    uint32_t done = 0;
    uint32_t blk;
    uint8_t tmp[MFS_BLOCK_SIZE];
    struct minifs_inode node;

    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    if (off >= node.size || len == 0) {
        return 0;
    }
    /* 请求跨过文件末尾时，只读取实际剩余的字节。 */
    if (len > node.size - off) {
        len = node.size - off;
    }
    /* 每轮只处理一个块内的连续部分。商是逻辑块号，余数是块内起点。 */
    while (done < len) {
        uint32_t pos = off + done;
        uint32_t index = pos / MFS_BLOCK_SIZE;
        uint32_t boff = pos % MFS_BLOCK_SIZE;
        uint32_t chunk = MFS_BLOCK_SIZE - boff;

        if (chunk > len - done) {
            chunk = len - done;
        }
        r = file_block(ino, index, 0, &blk);
        if (r != FS_OK) {
            return r;
        }
        /* 空洞读作零；完整块直接读到输出缓冲区，部分块先读入临时缓冲区再截取。 */
        if (blk == 0) {
            memset(buf + done, 0, chunk);
        } else if (chunk == MFS_BLOCK_SIZE) {
            r = block_read(blk, buf + done);
            if (r != FS_OK) {
                return r;
            }
        } else {
            r = block_read(blk, tmp);
            if (r != FS_OK) {
                return r;
            }
            memcpy(buf + done, tmp + boff, chunk);
        }
        done += chunk;
    }
    /* 只为普通文件记录读取时间，目录遍历不会因此反复写回目录节点。 */
    if (INODE_TYPE(node.mode) == IT_FILE) {
        node.atime = now();
        r = inode_write(ino, &node);
        if (r != FS_OK) {
            return r;
        }
    }
    return (int)done;
}

/* 从指定偏移分块写入。覆盖已有区间不会自动删除后面的数据。 */
int file_write(uint32_t ino, uint32_t off, const uint8_t *buf, uint32_t len)
{
    int r = FS_OK;
    uint32_t done = 0;
    uint32_t blk;
    uint8_t tmp[MFS_BLOCK_SIZE];
    struct minifs_inode node;

    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    /* 先检查长度，再用减法比较偏移，避免直接计算无符号的 off + len 时溢出。 */
    if (len > MFS_MAX_FILE_SIZE || off > MFS_MAX_FILE_SIZE - len) {
        return FS_ERR_TOOBIG;
    }
    while (done < len) {
        uint32_t pos = off + done;
        uint32_t index = pos / MFS_BLOCK_SIZE;
        uint32_t boff = pos % MFS_BLOCK_SIZE;
        uint32_t chunk = MFS_BLOCK_SIZE - boff;

        if (chunk > len - done) {
            chunk = len - done;
        }
        /* 与读取不同，写入会为尚未分配的逻辑块申请空间。 */
        r = file_block(ino, index, 1, &blk);
        if (r != FS_OK) {
            break;
        }
        /* 写满整块可直接覆盖；只写部分时先读后改，保留同一块内的其他字节。 */
        if (chunk == MFS_BLOCK_SIZE) {
            r = block_write(blk, buf + done);
        } else {
            r = block_read(blk, tmp);
            if (r == FS_OK) {
                memcpy(tmp + boff, buf + done, chunk);
                r = block_write(blk, tmp);
            }
        }
        if (r != FS_OK) {
            break;
        }
        done += chunk;
    }

    /* 分配块时可能更新节点中的块指针和计数，必须重读节点再修改长度与时间。 */
    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    /* 只根据实际完成的字节数扩展文件，覆盖文件中间的内容时不缩短文件。 */
    if (off + done > node.size) {
        node.size = off + done;
    }
    node.mtime = now();
    node.atime = node.mtime;
    node.ctime = node.mtime;
    r = inode_write(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    /* 未写完时返回空间不足；已经写入的部分不会回滚。 */
    return done < len ? FS_ERR_NOSPC : (int)done;
}

/* 截断只支持缩短或保持原长度。新长度落在块中间时，该块仍需保留。 */
int file_truncate(uint32_t ino, uint32_t size)
{
    int r;
    uint32_t idx;
    uint32_t i;
    int used;
    uint32_t blk;
    uint32_t keep;
    uint32_t old_count;
    uint8_t indirect[MFS_BLOCK_SIZE];
    struct minifs_inode node;

    r = inode_read(ino, &node);
    if (r != FS_OK) {
        return r;
    }
    if (size >= node.size) {
        return size == node.size ? FS_OK : FS_ERR_INVAL;
    }
    keep = block_count(size);
    old_count = block_count(node.size);
    if (node.indirect != 0) {
        r = block_read(node.indirect, indirect);
        if (r != FS_OK) {
            return r;
        }
    }
    /* 从末尾往前释放不再需要的块，同时清除直接指针或间接表中的对应记录。 */
    for (idx = old_count; idx > keep;) {
        idx--;
        if (idx < MFS_DIRECT_BLOCKS) {
            blk = node.direct[idx];
            node.direct[idx] = 0;
        } else {
            uint32_t slot = (idx - MFS_DIRECT_BLOCKS) * 4;

            memcpy(&blk, indirect + slot, 4);
            memset(indirect + slot, 0, 4);
        }
        if (blk == 0) {
            continue;
        }
        r = block_free(blk);
        if (r != FS_OK) {
            return r;
        }
        node.blocks--;
    }
    /* 若间接表还有有效地址，写回修改后的表；否则连索引块本身也一起回收。 */
    if (node.indirect != 0) {
        used = 0;
        for (i = 0; i < MFS_PTRS_PER_BLOCK; i++) {
            uint32_t entry;

            memcpy(&entry, indirect + i * 4, 4);
            if (entry != 0) {
                used = 1;
            }
        }
        if (used) {
            r = block_write(node.indirect, indirect);
        } else {
            r = block_free(node.indirect);
            node.indirect = 0;
            node.blocks--;
        }
        if (r != FS_OK) {
            return r;
        }
    }
    node.size = size;
    node.mtime = node.ctime = now();
    return inode_write(ino, &node);
}
