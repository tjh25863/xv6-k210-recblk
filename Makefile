platform ?= qemu
BLOCK_MODE ?= user
RAM_MB ?= 16
CPUS ?= 2
LAB ?= 0
RECFS_DEDUP ?= 1
FS_IMAGE ?= fs.img
RECFS_IMAGE ?= recfs.img
.DEFAULT_GOAL := build
# mode := debug
mode := release
K=kernel
U=xv6-user
T=target

OBJS =
ifeq ($(platform), k210)
OBJS += $K/entry_k210.o
else
OBJS += $K/entry_qemu.o
endif

OBJS += \
  $K/printf.o \
  $K/kalloc.o \
  $K/intr.o \
  $K/spinlock.o \
  $K/string.o \
  $K/main.o \
  $K/vm.o \
  $K/proc.o \
  $K/swtch.o \
  $K/trampoline.o \
  $K/trap.o \
  $K/syscall.o \
  $K/sysproc.o \
  $K/bio.o \
  $K/sleeplock.o \
  $K/file.o \
  $K/pipe.o \
  $K/exec.o \
  $K/sysfile.o \
  $K/kernelvec.o \
  $K/timer.o \
  $K/disk.o \
  $K/fat32.o \
  $K/plic.o \
  $K/console.o

ifeq ($(platform), k210)
OBJS += \
  $K/spi.o \
  $K/gpiohs.o \
  $K/fpioa.o \
  $K/utils.o \
  $K/sdcard.o \
  $K/dmac.o \
  $K/sysctl.o \

else ifeq ($(BLOCK_MODE),user)
OBJS += $K/blkdev.o $K/recfsipc.o $K/tlb.o $K/bootbundle.o
else ifeq ($(BLOCK_MODE),modern)
OBJS += $K/virtio_modern.o
else
OBJS += $K/virtio_disk.o
endif

QEMU = qemu-system-riscv64

ifeq ($(platform), k210)
RUSTSBI = ./bootloader/SBI/sbi-k210
else
RUSTSBI = ./bootloader/SBI/sbi-qemu
endif

# TOOLPREFIX	:= riscv64-unknown-elf-
TOOLPREFIX	:= riscv64-linux-gnu-
CC = $(TOOLPREFIX)gcc
AS = $(TOOLPREFIX)gas
LD = $(TOOLPREFIX)ld
OBJCOPY = $(TOOLPREFIX)objcopy
OBJDUMP = $(TOOLPREFIX)objdump

CFLAGS = -Wall -Werror -O -fno-omit-frame-pointer -ggdb -g
CFLAGS += -MD
CFLAGS += -mcmodel=medany
CFLAGS += -ffreestanding -fno-common -nostdlib -mno-relax -fno-pie -msmall-data-limit=0
CFLAGS += -I.
CFLAGS += $(shell $(CC) -fno-stack-protector -E -x c /dev/null >/dev/null 2>&1 && echo -fno-stack-protector)

ifeq ($(mode), debug) 
CFLAGS += -DDEBUG 
endif 

ifeq ($(platform), qemu)
CFLAGS += -DQEMU -DRAM_MB=$(RAM_MB) -DQEMU_CPUS=$(CPUS)
ifeq ($(BLOCK_MODE),user)
CFLAGS += -DRECBLK
ifeq ($(RECFS_DEDUP),0)
CFLAGS += -DRECBLK_RECFS_NO_DEDUP
endif
ifeq ($(LAB),1)
CFLAGS += -DREC_BLK_FAULTS
endif
else ifeq ($(BLOCK_MODE),modern)
CFLAGS += -DRECBLK_MODERN
else ifneq ($(BLOCK_MODE),legacy)
$(error BLOCK_MODE must be user, modern, or legacy)
endif
ifneq ($(filter $(RAM_MB),8 16 32),$(RAM_MB))
$(error RAM_MB must be 8, 16, or 32)
endif
ifneq ($(filter $(CPUS),1 2),$(CPUS))
$(error CPUS must be 1 or 2)
endif
endif

LDFLAGS = -z max-page-size=4096

ifeq ($(platform), k210)
linker = ./linker/k210.ld
endif

ifeq ($(platform), qemu)
linker = ./linker/qemu.ld
endif

# Compile Kernel
$T/kernel: $(OBJS) $(linker) $U/initcode
	@mkdir -p $T
	@$(LD) $(LDFLAGS) -T $(linker) -o $T/kernel $(OBJS)
	@$(OBJDUMP) -S $T/kernel > $T/kernel.asm
	@$(OBJDUMP) -t $T/kernel | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $T/kernel.sym
  
build: $T/kernel userprogs

.PHONY: build fs userprogs clean FORCE
$T/.build-config: FORCE
	@mkdir -p $T
	@printf '%s\n' '$(platform) $(BLOCK_MODE) $(RAM_MB) $(CPUS) $(LAB) $(RECFS_DEDUP) $(mode) $(TOOLPREFIX)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
	@rm -f $@.tmp

$K/%.o: $K/%.c $T/.build-config
	$(CC) $(CFLAGS) -c -o $@ $<
$K/%.o: $K/%.S $T/.build-config
	$(CC) $(CFLAGS) -c -o $@ $<
$U/%.o: $U/%.c $T/.build-config
	$(CC) $(CFLAGS) -c -o $@ $<

$K/bootbundle.o: $U/_drvinit $U/_virtblkd $U/_recfsd

# Compile RustSBI
RUSTSBI:
ifeq ($(platform), k210)
	@cd ./bootloader/SBI/rustsbi-k210 && cargo build && cp ./target/riscv64gc-unknown-none-elf/debug/rustsbi-k210 ../sbi-k210
	@$(OBJDUMP) -S ./bootloader/SBI/sbi-k210 > $T/rustsbi-k210.asm
else
	@cd ./bootloader/SBI/rustsbi-qemu && cargo build && cp ./target/riscv64gc-unknown-none-elf/debug/rustsbi-qemu ../sbi-qemu
	@$(OBJDUMP) -S ./bootloader/SBI/sbi-qemu > $T/rustsbi-qemu.asm
endif

rustsbi-clean:
	@cd ./bootloader/SBI/rustsbi-k210 && cargo clean
	@cd ./bootloader/SBI/rustsbi-qemu && cargo clean

image = $T/kernel.bin
k210 = $T/k210.bin
k210-serialport := /dev/ttyUSB0

ifndef CPUS
CPUS := 2
endif

QEMUOPTS = -machine virt -cpu rv64,pmp=false -kernel $T/kernel -m $(RAM_MB)M -nographic

# use multi-core 
QEMUOPTS += -smp $(CPUS)

QEMUOPTS += -bios $(RUSTSBI)

# import virtual disk image
QEMUOPTS += -drive file=$(FS_IMAGE),if=none,format=raw,cache=none,id=x0
QEMUOPTS += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
ifeq ($(BLOCK_MODE),user)
QEMUOPTS += -drive file=$(RECFS_IMAGE),if=none,format=raw,cache=none,id=x1
QEMUOPTS += -device virtio-blk-device,drive=x1,bus=virtio-mmio-bus.1
endif
ifneq ($(BLOCK_MODE),legacy)
QEMUOPTS += -global virtio-mmio.force-legacy=false
endif

run: build
ifeq ($(platform), k210)
	@$(OBJCOPY) $T/kernel --strip-all -O binary $(image)
	@$(OBJCOPY) $(RUSTSBI) --strip-all -O binary $(k210)
	@dd if=$(image) of=$(k210) bs=128k seek=1
	@$(OBJDUMP) -D -b binary -m riscv $(k210) > $T/k210.asm
	@sudo chmod 777 $(k210-serialport)
	@python3 ./tools/kflash.py -p $(k210-serialport) -b 1500000 -t $(k210)
else
	@$(QEMU) $(QEMUOPTS)
endif

$U/initcode: $U/initcode.S $T/.build-config
	$(CC) $(CFLAGS) -march=rv64g -nostdinc -I. -Ikernel -c $U/initcode.S -o $U/initcode.o
	$(LD) $(LDFLAGS) -N -e start -Ttext 0 -o $U/initcode.out $U/initcode.o
	$(OBJCOPY) -S -O binary $U/initcode.out $U/initcode
	$(OBJDUMP) -S $U/initcode.o > $U/initcode.asm

tags: $(OBJS) _init
	@etags *.S *.c

ULIB = $U/ulib.o $U/usys.o $U/printf.o $U/umalloc.o

_%: %.o $(ULIB)
	$(LD) $(LDFLAGS) -N -e main -Ttext 0 -o $@ $^
	$(OBJDUMP) -S $@ > $*.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $*.sym

$U/usys.S : $U/usys.pl
	@perl $U/usys.pl > $U/usys.S

$U/usys.o : $U/usys.S $T/.build-config
	$(CC) $(CFLAGS) -c -o $U/usys.o $U/usys.S

$U/_forktest: $U/forktest.o $(ULIB)
	# forktest has less library code linked in - needs to be small
	# in order to be able to max out the proc table.
	$(LD) $(LDFLAGS) -N -e main -Ttext 0 -o $U/_forktest $U/forktest.o $U/ulib.o $U/usys.o
	$(OBJDUMP) -S $U/_forktest > $U/forktest.asm

# The shell recursively evaluates its command tree and exits in all leaf cases.
$U/sh.o: private CFLAGS += -Wno-infinite-recursion

# Prevent deletion of intermediate files, e.g. cat.o, after first build, so
# that disk image changes after first build are persistent until clean.  More
# details:
# http://www.gnu.org/software/make/manual/html_node/Chained-Rules.html
.PRECIOUS: $K/%.o $U/%.o

UPROGS=\
	$U/_init\
	$U/_sh\
	$U/_cat\
	$U/_echo\
	$U/_grep\
	$U/_ls\
	$U/_kill\
	$U/_mkdir\
	$U/_xargs\
	$U/_sleep\
	$U/_find\
	$U/_rm\
	$U/_wc\
	$U/_test\
	$U/_usertests\
	$U/_strace\
	$U/_mv\

	# $U/_forktest\
	# $U/_ln\
	# $U/_stressfs\
	# $U/_grind\
	# $U/_zombie\

ifeq ($(platform),qemu)
UPROGS += $U/_blkverify
ifeq ($(BLOCK_MODE),user)
UPROGS += $U/_drvtop $U/_recfsctl
endif
endif

userprogs: $(UPROGS)

dst=/mnt

# @sudo cp $U/_init $(dst)/init
# @sudo cp $U/_sh $(dst)/sh
# Make fs image
fs: $(UPROGS)
	@if [ ! -f "$(FS_IMAGE)" ]; then \
		truncate -s 64M "$(FS_IMAGE)" && mkfs.fat -F 32 -s 1 "$(FS_IMAGE)"; fi
	@mdir -i "$(FS_IMAGE)" ::/bin >/dev/null 2>&1 || mmd -i "$(FS_IMAGE)" ::/bin
	@mcopy -oi "$(FS_IMAGE)" README ::/README
	@set -e; for file in $(UPROGS); do \
		mcopy -oi "$(FS_IMAGE)" "$$file" ::/$${file#$U/_}; \
		mcopy -oi "$(FS_IMAGE)" "$$file" ::/bin/$${file#$U/_}; done
ifeq ($(platform):$(BLOCK_MODE),qemu:user)
	@test -f "$(RECFS_IMAGE)" || python3 tools/recovery/imagecheck.py --init "$(RECFS_IMAGE)"
endif

# Write mounted sdcard
sdcard: userprogs
	@if [ ! -d "$(dst)/bin" ]; then sudo mkdir $(dst)/bin; fi
	@for file in $$( ls $U/_* ); do \
		sudo cp $$file $(dst)/bin/$${file#$U/_}; done
	@sudo cp $U/_init $(dst)/init
	@sudo cp $U/_sh $(dst)/sh
	@sudo cp README $(dst)/README

clean: 
	rm -f *.tex *.dvi *.idx *.aux *.log *.ind *.ilg \
	*/*.o */*.d */*.asm */*.sym \
	$T/* \
	$U/initcode $U/initcode.out \
	$K/kernel \
	.gdbinit \
	$U/usys.S \
	$(UPROGS)

-include $(wildcard $K/*.d $U/*.d)
