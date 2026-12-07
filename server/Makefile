CROSS_COMPILE ?=
# Respect a CC passed in by a build system (e.g. buildroot), otherwise derive it from CROSS_COMPILE
ifeq ($(origin CC),default)
CC := ${CROSS_COMPILE}gcc
endif
CFLAGS  ?= -Wall -Wextra -Werror -g
LDFLAGS ?=
TARGET  := aesdsocket
SRCS    := aesdsocket.c

.PHONY: all default clean

default: all

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET) *.o
