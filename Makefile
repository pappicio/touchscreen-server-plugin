# Touchscreen Server - build for the Creator 5 (Ingenic X2600E, MIPS32r2 LE)
#
#   make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-
#   make STATIC=0            # dynamic link instead of static
#
# Output: scripts/touchscreen-server  (copy the whole plugin folder to the printer)

CROSS_COMPILE ?= mips-xburst2-linux-gnu-
CC      := $(CROSS_COMPILE)gcc
STRIP   := $(CROSS_COMPILE)strip
STATIC  ?= 1

CFLAGS  ?= -Os -Wall -Wextra -mips32r2 -mhard-float -mnan=2008 -ffunction-sections -fdata-sections
LDFLAGS ?= -Wl,--gc-sections
ifeq ($(STATIC),1)
LDFLAGS += -static
endif

TARGET  := scripts/touchscreen-server
SRC     := src/touchscreen_server.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<
	$(STRIP) $@
	@ls -l $@

clean:
	rm -f $(TARGET)

.PHONY: all clean
