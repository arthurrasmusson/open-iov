# Userspace Test Makefile

CC = gcc
CFLAGS = -Wall -Wextra -O2 -std=gnu11 -I../../kernel/include
LDFLAGS = 

TARGET = test_vgpu_userspace
REGR_TARGET = test_vgsp_regressions
KV_ISO_TARGET = test_vgsp_kv_isolation
OKV_TARGET = test_vgsp_open_kv
KV_GUARD_TARGET = test_vgsp_kv_guard
SRC = test_vgpu_userspace.c
REGR_SRC = test_vgsp_regressions.c
KV_ISO_SRC = test_vgsp_kv_isolation.c

all: $(TARGET) $(REGR_TARGET) $(KV_ISO_TARGET) $(OKV_TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDFLAGS)

$(REGR_TARGET): $(REGR_SRC)
	$(CC) $(CFLAGS) -o $(REGR_TARGET) $(REGR_SRC) $(LDFLAGS)

$(KV_ISO_TARGET): $(KV_ISO_SRC) ../../kernel/vgsp_kv_isolation_core.h ../../kernel/include/vgsp_kv_isolation_abi.h
	$(CC) $(CFLAGS) -o $(KV_ISO_TARGET) $(KV_ISO_SRC) $(LDFLAGS)

$(OKV_TARGET): test_vgsp_open_kv.c ../../kernel/vgsp_open_kv_core.h ../../kernel/include/vgsp_open_kv.h ../../kernel/vgsp_kv_isolation_core.h ../../kernel/include/vgsp_kv_isolation_abi.h
	$(CC) $(CFLAGS) -Werror -UNDEBUG -o $@ $< $(LDFLAGS)

$(KV_GUARD_TARGET): test_vgsp_kv_guard.c ../../kernel/vgsp_kv_verbatim.h ../../kernel/vgsp_open_kv_core.h ../../kernel/include/vgsp_open_kv.h ../../kernel/vgsp_kv_isolation_core.h ../../kernel/include/vgsp_kv_isolation_abi.h
	$(CC) $(CFLAGS) -Werror -UNDEBUG -o $@ $< $(LDFLAGS)

test-kv: $(OKV_TARGET) $(KV_ISO_TARGET) $(KV_GUARD_TARGET)
	./$(OKV_TARGET)
	./$(KV_GUARD_TARGET)
	./$(KV_ISO_TARGET)

clean:
	rm -f $(TARGET) $(REGR_TARGET) $(KV_ISO_TARGET) $(OKV_TARGET) $(KV_GUARD_TARGET)

test: $(TARGET) $(REGR_TARGET) test-kv
	./$(REGR_TARGET)
	@echo "Running userspace test (requires driver loaded)..."
	sudo ./$(TARGET)

.PHONY: all clean test test-kv
