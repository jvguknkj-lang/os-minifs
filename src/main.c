/* 命令解释器入口：读取一行输入、拆分参数、查表调用对应函数，直到用户退出或输入结束。 */
#include "minifs.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* 每个命令同时保存名称、处理函数指针、参数格式和帮助说明。 */
struct command {
    const char *name;
    int (*run)(int argc, char **argv);
    const char *usage;
    const char *help;
};

/* 命令分发和帮助列表共用这张表。帮助命令由主循环直接处理，不需要函数指针。 */
static const struct command commands[] = {
    {"format", cmd_format, "<image>", "create and format a new image file"},
    {"mount", cmd_mount, "<image>", "mount a formatted image"},
    {"umount", cmd_umount, "", "flush and unmount the image"},
    {"mkdir", cmd_mkdir, "<dir>", "create a directory"},
    {"rmdir", cmd_rmdir, "<dir>", "remove an empty directory"},
    {"touch", cmd_touch, "<file>", "create an empty file"},
    {"rm", cmd_rm, "<file>", "remove a file"},
    {"mv", cmd_mv, "<old> <new>", "rename or move a file"},
    {"ls", cmd_ls, "[-l] [path]", "list directory contents"},
    {"cd", cmd_cd, "<dir>", "change the current directory"},
    {"pwd", cmd_pwd, "", "print the current directory"},
    {"tree", cmd_tree, "[path]", "show the directory tree"},
    {"write", cmd_write, "<file> [text]", "write text to a file (replaces the content)"},
    {"append", cmd_append, "<file> [text]", "append text to a file"},
    {"read", cmd_read, "<file>", "print the content of a file"},
    {"ln", cmd_ln, "<target> <link>", "create a symbolic link"},
    {"stat", cmd_stat, "<file>", "show inode information"},
    {"df", cmd_df, "", "show block and inode usage"},
    {"help", NULL, "", "show this help"},
};

#define COMMAND_COUNT ((int)(sizeof commands / sizeof commands[0]))

/* 遍历命令表生成帮助文本；退出命令由主循环识别，单独列出。 */
static void print_help(void)
{
    int i;

    printf("MiniFS commands:\n");
    for (i = 0; i < COMMAND_COUNT; i++) {
        char syntax[40];

        snprintf(syntax, sizeof syntax, "%s %s", commands[i].name, commands[i].usage);
        printf("  %-22s %s\n", syntax, commands[i].help);
    }
    printf("  %-22s %s\n", "exit", "leave the shell");
}

/* 在原始输入中跳过前 n 个词，返回剩余正文的起点。词数不足时返回空指针。 */
static char *after_tokens(char *s, int n)
{
    while (n-- > 0) {
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s == '\0') {
            return NULL;
        }
        while (*s != '\0' && *s != ' ' && *s != '\t') {
            s++;
        }
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* 原地将空格或制表符替换成字符串结束符，参数指针直接指向输入缓冲区。 */
static int split_line(char *line, char *argv[], int max_argv)
{
    int argc = 0;
    char *p = line;

    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (argc < max_argv) {
            argv[argc++] = p;
        }
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    return argc;
}

/* 启动时可传入镜像路径，例如 ./minifs demo.img，也可以进入命令行后再挂载。 */
int main(int argc, char **argv)
{
    char line[MFS_LINE_MAX_LEN];
    char raw[MFS_LINE_MAX_LEN];
    char *args[32];
    int count;
    int i;
    size_t len;

    /* 区分用户在终端中键入命令和从管道、文件批量读取命令两种情况。 */
    int interactive = isatty(STDIN_FILENO);

    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("MiniFS 1.0 - a simulated file system stored inside a regular file\n");
    printf("Type 'help' for the command list, 'format <image>' creates a new image.\n");
    /* 只有一个额外参数时尝试自动挂载；失败后仍可在命令行中选择其他镜像。 */
    if (argc == 2) {
        int r = fs_mount(argv[1]);

        if (r == FS_OK) {
            strcpy(cwd, "/");
            printf("Mounted '%s'\n", argv[1]);
        } else {
            printf("mount: %s: %s\n", argv[1], fs_strerror(r));
        }
    }

    for (;;) {
        if (!interactive) {
            /* 批量执行时省略提示符，避免将提示符混入命令的输出结果。 */
        } else if (fs_mounted()) {
            printf("minifs:%s$ ", cwd);
        } else {
            printf("minifs> ");
        }
        /* 提示符没有换行，等待读取输入前主动刷新输出缓冲区。 */
        fflush(stdout);
        if (fgets(line, sizeof line, stdin) == NULL) {
            putchar('\n');
            break;
        }
        len = strlen(line);
        if (len == sizeof line - 1 && line[len - 1] != '\n') {
            int ch;

            /* 丢弃超长输入行剩余的内容，避免下一轮把它当作另一条命令执行。 */
            while ((ch = getchar()) != EOF && ch != '\n') {
            }
            printf("minifs: input line too long (max %d characters)\n",
                   (int)sizeof line - 2);
            continue;
        }
        /* 同时处理单个换行符和回车加换行两种行尾格式。 */
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }

        /* 拆分参数会修改原字符串，先保留一份完整输入供写入命令提取正文。 */
        strcpy(raw, line);
        count = split_line(line, args, 16);
        if (count == 0) {
            continue;
        }
        if (strcmp(args[0], "exit") == 0 || strcmp(args[0], "quit") == 0) {
            break;
        }

        /* 用第一个词匹配命令名，找到后再执行该命令的参数处理逻辑。 */
        for (i = 0; i < COMMAND_COUNT; i++) {
            if (strcmp(commands[i].name, args[0]) == 0) {
                break;
            }
        }
        if (i == COMMAND_COUNT) {
            printf("minifs: unknown command '%s', try 'help'\n", args[0]);
            continue;
        }
        if (commands[i].run == NULL) {
            print_help();
            continue;
        }
        if (strcmp(args[0], "write") == 0 || strcmp(args[0], "append") == 0) {
            /* 只拆分命令名和路径，后面的正文作为一个参数，保留正文内部的空格。 */
            char *content = after_tokens(raw, 2);

            if (count > 2) {
                count = 2;
            }
            if (content != NULL) {
                args[count] = content;
                count++;
            }
        }
        /* 通过命令表中的函数指针分发，例如 mkdir 会调用目录层的 cmd_mkdir。 */
        commands[i].run(count, args);
    }

    /* 正常退出或读到输入末尾时，自动同步并关闭仍然挂载的镜像。 */
    if (fs_mounted()) {
        fs_umount();
    }
    return 0;
}
