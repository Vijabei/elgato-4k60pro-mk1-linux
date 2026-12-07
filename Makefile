obj-m := mz0380.o
KDIR ?= /lib/modules/$(shell uname -r)/build

# Kernels built with clang (e.g. CachyOS) must be built with LLVM=1 as well.
ifeq ($(origin LLVM),undefined)
ifneq ($(shell grep -s '^CONFIG_CC_IS_CLANG=y' $(KDIR)/.config),)
LLVM := 1
endif
endif
ifdef LLVM
KMAKE_LLVM := LLVM=$(LLVM)
endif

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KMAKE_LLVM) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KMAKE_LLVM) clean
