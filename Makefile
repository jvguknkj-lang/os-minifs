# 使用 C11 和所需的 POSIX 接口声明，开启警告检查并将警告视为错误。
CC ?= gcc
CFLAGS ?= -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -O2
CPPFLAGS := -Iinclude
TARGETS := minifs test_minifs
# 主程序和测试程序共用磁盘、文件、目录三层的目标文件。
LIB_OBJS := src/disk.o src/file.o src/dir.o
ALL_OBJS := $(LIB_OBJS) src/shell.o src/main.o tests/test_minifs.o

# 将操作名称声明为伪目标，避免同名文件使构建步骤被跳过。
.PHONY: all test debug clean

# 直接执行 make 时，同时生成交互程序和自动化测试程序。
all: $(TARGETS)

# 链接时，$^ 代表所有依赖文件，$@ 代表要生成的目标文件。
minifs: src/main.o src/shell.o $(LIB_OBJS)
	$(CC) $(CFLAGS) $^ -o $@

# 测试有独立入口，不链接交互程序的主函数和命令解释模块。
test_minifs: tests/test_minifs.o $(LIB_OBJS)
	$(CC) $(CFLAGS) $^ -o $@

# 通用编译规则：$< 表示对应的源文件。公共头文件变化时也需要重新编译。
%.o: %.c include/minifs.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# 构建完成后运行测试，使用测试专用的镜像文件。
test: all
	./test_minifs

# 调试构建先清理旧产物，再启用调试信息、地址检查和未定义行为检查。
debug: CFLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -g -O1 \
	-fsanitize=address,undefined -fno-omit-frame-pointer
debug: clean all

# 只移除编译生成的程序和目标文件，保留源码与磁盘镜像。
clean:
	rm -f $(TARGETS) $(ALL_OBJS)
