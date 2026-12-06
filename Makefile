CC ?= cc
CROSS_COMPILE ?= arm-none-eabi-
ARM_CC := $(CROSS_COMPILE)gcc
OPENOCD ?= openocd
OPENOCD_ARGS ?= -f board/st_nucleo_h743zi.cfg
SWD_ARGS := -f interface/stlink-dap.cfg -c "transport select dapdirect_swd" -f target/stm32h7x_dual_bank.cfg -c "reset_config none"
DFU_UTIL ?= dfu-util
BUILD := build
CORE := model/gtcrn.c model/weights.c dsp/audio.c
HOST_OBJ := $(patsubst %.c,$(BUILD)/host/%.o,$(CORE) host/main.c)
ARM_COMMON := $(CORE) firmware/crc32.c firmware/ics52000.c firmware/startup.c
ARM_OBJ := $(patsubst %.c,$(BUILD)/arm/%.o,$(ARM_COMMON) firmware/main.c firmware/usart3.c)
STREAM_OBJ := $(patsubst %.c,$(BUILD)/arm/%.o,$(ARM_COMMON) firmware/stream_main.c firmware/stream_uart.c firmware/stream_clock.c)
COMMON := -std=c11 -Wall -Wextra -O2 -MMD -MP -Imodel -Idsp
CPU := -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard
ELF := $(BUILD)/gtcrn-h743.elf
BIN := $(ELF:.elf=.bin)
STREAM_ELF := $(BUILD)/gtcrn-stream-h743.elf
STREAM_BIN := $(STREAM_ELF:.elf=.bin)

.PHONY: all host firmware stream size flash flash-swd flash-dfu flash-stream-swd flash-stream-dfu clean
all: firmware
host: $(BUILD)/denoise-host
firmware: $(BIN) size
stream: $(STREAM_BIN)
	$(CROSS_COMPILE)size $(STREAM_ELF)

$(BUILD)/host/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(CC) $(COMMON) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/denoise-host: $(HOST_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -lm -o $@

$(BUILD)/arm/model/gtcrn.o: MODEL_OPT := -O3 -funroll-loops
$(BUILD)/arm/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(ARM_CC) $(CPU) $(COMMON) $(MODEL_OPT) -ffunction-sections -fdata-sections -c $< -o $@

$(ELF): $(ARM_OBJ)
$(STREAM_ELF): $(STREAM_OBJ)
$(ELF) $(STREAM_ELF): firmware/stm32h743.ld Makefile
	$(ARM_CC) $(CPU) -nostdlib -Tfirmware/stm32h743.ld \
		-Wl,--gc-sections,-Map=$(@:.elf=.map) $(filter %.o,$^) -Wl,--start-group -lm -lc -lgcc -Wl,--end-group -o $@

$(BUILD)/%.bin: $(BUILD)/%.elf
	$(CROSS_COMPILE)objcopy -O binary $< $@

size: $(ELF)
	$(CROSS_COMPILE)size $<

flash-swd flash-stream-swd: OPENOCD_ARGS = $(SWD_ARGS)
flash flash-swd: $(ELF)
flash-stream-swd: $(STREAM_ELF)
flash flash-swd flash-stream-swd:
	$(OPENOCD) $(OPENOCD_ARGS) -c "program $< verify reset exit"

flash-dfu: $(BIN)
flash-stream-dfu: $(STREAM_BIN)
flash-dfu flash-stream-dfu:
	$(DFU_UTIL) -d 0483:df11 -a 0 -s 0x08000000 -D $<

clean:
	$(RM) -r $(BUILD)

-include $(sort $(HOST_OBJ:.o=.d) $(ARM_OBJ:.o=.d) $(STREAM_OBJ:.o=.d))
