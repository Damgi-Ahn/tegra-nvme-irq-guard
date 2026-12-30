obj-m := nvme_irq_guard.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

tools: tools/read_stall

tools/read_stall: tools/read_stall.cpp
	$(CXX) -std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f tools/read_stall

.PHONY: all tools clean
