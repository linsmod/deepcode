# cagent -- mockserver.c 的机械拆分版（cmock/mockserver.c 保持不动）
#   make            本机
#   make regen      从 cmock/mockserver.c 重新生成骨架（会覆盖生成文件）
CC       ?= cc
CFLAGS   ?= -std=c11 -O2 -Wall -Wextra -pthread

SRC = globals.c util.c jdom.c hash.c planner.c realapi.c store.c reqresp.c \
      view.c archive.c stream.c agent.c api.c api_models.c anthropic.c static.c \
      sse.c http.c main.c model.c sqlite3.c
HDR = common.h model.h sqlite3.h _win_compat.h

ifeq ($(OS),Windows_NT)
  LDLIBS ?= -lpthread -lws2_32 -lm
else
  LDLIBS ?= -lpthread -lm
endif

all: mockserver

mockserver: $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(SRC) -o $@ $(LDLIBS)

regen:
	python tools/split.py

clean:
	rm -f mockserver mockserver.exe

.PHONY: all regen clean
