# 用户态测试程序：不参与内核构建，普通 gcc 编译
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu11
CPPFLAGS += -I..

TARGET := vfifo_test

all: $(TARGET)

$(TARGET): vfifo_test.c ../vfifo_uapi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ vfifo_test.c

clean:
	rm -f $(TARGET)

.PHONY: all clean
