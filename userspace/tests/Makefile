# Userspace Test Makefile

CC = gcc
CFLAGS = -Wall -Wextra -O2 -std=gnu11 -I../../kernel/include
LDFLAGS = 

TARGET = test_vgpu_userspace
REGR_TARGET = test_vgsp_regressions
SRC = test_vgpu_userspace.c
REGR_SRC = test_vgsp_regressions.c

all: $(TARGET) $(REGR_TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDFLAGS)

$(REGR_TARGET): $(REGR_SRC)
	$(CC) $(CFLAGS) -o $(REGR_TARGET) $(REGR_SRC) $(LDFLAGS)

clean:
	rm -f $(TARGET) $(REGR_TARGET)

test: $(TARGET) $(REGR_TARGET)
	./$(REGR_TARGET)
	@echo "Running userspace test (requires driver loaded)..."
	sudo ./$(TARGET)

.PHONY: all clean test