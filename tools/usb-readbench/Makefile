ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is undefined)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

usb-readbench.elf: main.c
	$(CC) -O2 -Wall -Wextra -Werror -o $@ $< -lpthread
