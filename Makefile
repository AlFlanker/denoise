CC ?= cc
CROSS_COMPILE ?= arm-none-eabi-
ARM_CC := $(CROSS_COMPILE)gcc
OPENOCD ?= openocd
OPENOCD_ARGS ?= -f board/st_nucleo_h743zi.cfg
DFU_UTIL ?= dfu-util
BUILD := build
CORE := model/gtcrn.c model/weights.c dsp/audio.c
HOST_OBJ := $(patsubst %.c,$(BUILD)/host/%.o,$(CORE) host/main.c)
ARM_OBJ := $(patsubst %.c,$(BUILD)/arm/%.o,$(CORE) firmware/main.c firmware/usart3.c firmware/ics52000.c firmware/startup.c)
COMMON := -std=c11 -Wall -Wextra -O2 -MMD -MP -Imodel -Idsp
CPU := -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard
ELF := $(BUILD)/gtcrn-h743.elf
BIN := $(BUILD)/gtcrn-h743.bin

.PHONY: all host firmware size flash flash-swd flash-dfu clean
all: firmware
host: $(BUILD)/denoise-host
firmware: $(BIN) size

$(BUILD)/host/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(COMMON) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/denoise-host: $(HOST_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -lm -o $@

$(BUILD)/arm/%.o: %.c
	@mkdir -p $(@D)
	$(ARM_CC) $(CPU) $(COMMON) -ffunction-sections -fdata-sections -c $< -o $@

$(ELF): $(ARM_OBJ) firmware/stm32h743.ld Makefile
	$(ARM_CC) $(CPU) -nostdlib -Tfirmware/stm32h743.ld \
		-Wl,--gc-sections,-Map=$(BUILD)/gtcrn-h743.map $(ARM_OBJ) -Wl,--start-group -lm -lc -lgcc -Wl,--end-group -o $@

$(BIN): $(ELF)
	$(CROSS_COMPILE)objcopy -O binary $< $@

size: $(ELF)
	$(CROSS_COMPILE)size $<

flash-swd: OPENOCD_ARGS = -f interface/stlink-dap.cfg -c "transport select dapdirect_swd" -f target/stm32h7x_dual_bank.cfg -c "reset_config none"
flash flash-swd: $(ELF)
	$(OPENOCD) $(OPENOCD_ARGS) -c "program $(ELF) verify reset exit"

flash-dfu: $(BIN)
	$(DFU_UTIL) -d 0483:df11 -a 0 -s 0x08000000 -D $(BIN)

clean:
	$(RM) -r $(BUILD)

-include $(HOST_OBJ:.o=.d) $(ARM_OBJ:.o=.d)
