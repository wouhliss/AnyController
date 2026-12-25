# AnyController — PS5 ELF payload
# Needs the PS5 payload SDK: https://github.com/ps5-payload-dev/sdk (v0.45+)
#
#   export PS5_PAYLOAD_SDK=/path/to/installed/sdk
#   make
#   make send PS5_HOST=192.168.1.50

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is not set)
endif

PS5_HOST ?= ps5
PS5_PORT ?= 9021

# Two payloads from one source: anycontroller.elf is USB only and never touches
# the Bluetooth chip; anycontroller-bt.elf adds Bluetooth pads.
TARGET    = anycontroller.elf
TARGET_BT = anycontroller-bt.elf

SRCS = \
    src/main.c \
    src/controller.c \
    src/vpad.c \
    src/controllers/switch_pro.c \
    src/controllers/xbox360.c \
    src/transport/usb.c

SRCS_BT = $(SRCS) \
    src/transport/bluetooth.c \
    $(wildcard src/bluetooth/*.c)

OBJS    = $(SRCS:%.c=build/usb/%.o)
OBJS_BT = $(SRCS_BT:%.c=build/bt/%.o)

CFLAGS += -Wall -Wextra -Werror \
          -std=c11 \
          -Iinclude \
          -O2

LDFLAGS += -lkernel_sys

.PHONY: all clean send send-bt

all: $(TARGET) $(TARGET_BT)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(LDFLAGS)

$(TARGET_BT): $(OBJS_BT)
	$(CC) -o $@ $^ $(LDFLAGS)

build/usb/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

build/bt/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DANYCONTROLLER_BLUETOOTH -MMD -MP -c -o $@ $<

-include $(OBJS:.o=.d) $(OBJS_BT:.o=.d)

clean:
	rm -rf build $(TARGET) $(TARGET_BT)

send: $(TARGET)
	python3 send_payload.py $(PS5_HOST) $(TARGET) $(PS5_PORT)

send-bt: $(TARGET_BT)
	python3 send_payload.py $(PS5_HOST) $(TARGET_BT) $(PS5_PORT)
