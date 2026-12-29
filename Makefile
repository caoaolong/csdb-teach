CC = gcc
CFLAGS = -g -Wall -Wextra -std=c11 -Iinc -Iinc/cache -Iinc/parser -Iinc/executor -Iinc/storage -Iinc/command -Ithird_party/mongoose
BUILD_DIR = build
TARGET = $(BUILD_DIR)/csdbm
SRC = main.c $(wildcard src/*/*.c)
MONGOOSE_SRC = third_party/mongoose/mongoose.c
MONGOOSE_OBJ = $(BUILD_DIR)/mongoose.o
# Windows 原生工具链（非 Cygwin）才需要 ws2_32；
# Cygwin 走自身 socket 仿真，链 ws2_32 反而劫持符号导致 socket() 失败
UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)
ifeq ($(findstring CYGWIN,$(UNAME_S)),CYGWIN)
LDFLAGS =
else ifeq ($(findstring MINGW,$(UNAME_S)),MINGW)
LDFLAGS = -lws2_32
else ifeq ($(findstring MSYS,$(UNAME_S)),MSYS)
LDFLAGS = -lws2_32
else
LDFLAGS = -lws2_32
endif
# mongoose 单独编译：关 POLL 走 select；gnu11 提供 alloca 声明；
# compat 提供 MinGW 缺的 alloca.h
CFLAGS += -pthread
LDFLAGS += -pthread
# stmt_t 含 JOIN/IN 后体积增大，加大主线程栈，避免解析/执行时溢出
LDFLAGS += -Wl,--stack,16777216
MGFLAGS = -std=gnu11 -DMG_ENABLE_POLL=0 -Ithird_party/compat

all: $(TARGET)

$(MONGOOSE_OBJ): $(MONGOOSE_SRC) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(MGFLAGS) -w -c -o $@ $<

$(TARGET): $(SRC) $(MONGOOSE_OBJ) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(MONGOOSE_OBJ) $(LDFLAGS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	# 只删构建产物，保留数据文件 (*.csv / *.csdb / *.csdb-redo / *.csdb-undo 不删)
	rm -f $(TARGET) $(TARGET).exe $(BUILD_DIR)/*.tmp *.tmp

.PHONY: all clean
