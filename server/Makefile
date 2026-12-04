CC ?= $(CROSS_COMPILE)gcc
CFLAGS ?= -g -Wall -Werror
TARGET ?= aesdsocket
LDFLAGS ?= -pthread -lrt

all: $(TARGET)
default: $(TARGET)

$(TARGET): aesdsocket.c
	$(CC) $(CFLAGS) $(INCLUDES) aesdsocket.c -o $(TARGET) $(LDFLAGS)

.PHONY: clean
clean:
	rm -f $(TARGET) *.o

