# nvme_irq_guard

A small out-of-tree kernel module for Jetson AGX Orin (Tegra234) that recovers
NVMe completions whose interrupt had no effect.

**Status: experimental, works on the one board it was tried on.** It builds against L4T 36.5 (kernel 5.15.199) and
L4T 39.2 (kernel 6.8.12). See [Results](#results) for what has been measured.

## The problem

Under load, some NVMe requests stall for 30 seconds and the kernel says:

```
nvme nvme0: I/O tag 1005 (33ed) QID 10 timeout, completion polled
```

The drive had finished the request. The driver did not notice until the block
layer timeout made it look again. The same message is reported for several
SSD models on Orin, see the
[NVIDIA forum thread](https://forums.developer.nvidia.com/t/nvme-timeout-completion-polled/380388).

Observed:

- The PCIe root port of Tegra234 uses the MSI receiver inside the DesignWare
  controller. All NVMe vectors arrive as one interrupt on CPU 0.
- The same kernel on Jetson Thor, where MSIs go through the GIC ITS, did not
  show the message.
- `nvme_irq_check()` returns `IRQ_NONE` when the entry at the head of the
  completion queue is not complete yet, and nothing looks again until the next
  interrupt of that queue.

One explanation that fits is that the interrupt is delivered before the
completion entry is visible in memory. **This is a guess, it is not proven.**
The module works the same way whether the interrupt came early or never came.

More in [docs/tegra234-nvme-analysis.md](docs/tegra234-nvme-analysis.md).

## What the module does

It does not replace the nvme driver and does not touch the device. A timer
(every 2 ms by default) reads the head of every interrupt driven completion
queue. If an entry is complete and the head has not moved since the previous
look, the module wakes the interrupt thread of that queue with
`irq_wake_thread()`. The nvme driver then completes the request on its normal
path, so each queue still has a single consumer.

It needs threaded nvme interrupts (`nvme.use_threaded_interrupts=1`, which is on
the default L4T kernel command line).

### Limits and risks

- `struct nvme_queue` is private to the nvme driver. The module carries a copy
  that matches 5.15 and 6.8, checks every queue when it loads, and refuses to
  load on any mismatch. Other kernel versions do not build on purpose.
- A bug in a kernel module can crash the machine. Try it on a board you can
  reboot.
- The nvme timeout handler polls a queue with its interrupt disabled. The module
  skips a queue whose interrupt is disabled, but the check and the wake-up are
  not one atomic step. The window is very short and only exists when a request
  has already timed out.
- One NVMe device per module.
- Suspend and resume are not tested.

The complete fix is to route the MSIs through GICv2m, which needs a patched
kernel image and a device tree change (see the forum thread).

## Build and try

```bash
make && make tools
mkdir -p data                       # must be on the NVMe drive
sudo ./tools/ab_test.sh data 60 3   # compares recover=N and recover=Y, unloads at the end
```

Nothing is installed. After a reboot the module is gone.

| Parameter | Default | |
|---|---|---|
| `device` | the only NVMe | PCI address |
| `period_us` | 2000 | time between two looks |
| `recover` | Y | `N` only counts. Can be changed while loaded |
| `stuck`, `woken`, `skipped`, `max_wait_us` | | counters, read only |

## Results

One AGX Orin, kernel 6.8.12-tegra, 500 GB PCIe Gen4 SSD, 1 MiB `O_DIRECT` reads
from 8 CPUs, 60 s per run, runs in the order of the table. The block layer timeout
was set to 2 s, so without the module a stall lasts 2 to 3 s here instead of 30 s.

| `recover` | Found waiting | Woken | Reads slower than 0.5 s | Slowest read | Reads |
|---|---|---|---|---|---|
| N | 243 | 0 | 200 | 3.234 s | 161448 |
| Y | 828 | 828 | **0** | **0.012 s** | 222640 |
| N | 535 | 0 | 200 | 2.109 s | 156581 |
| Y | 504 | 504 | **0** | **0.010 s** | 177371 |
| N | 192 | 0 | 181 | 2.070 s | 150696 |
| Y | 427 | 427 | **0** | **0.012 s** | 172536 |

- 581 slow reads without recovery, 0 with it. 22 % more data was read in total.
- One wake-up was enough every time (`woken` equals `found waiting`), so the
  entries were in memory and complete.
- No request was handled twice as far as the kernel log can tell: no errors, no
  resets, no warnings.

Not measured: kernel 5.15 (it builds, it was not loaded), the default 30 s
timeout, writes, mixed loads, hours of running, CPU cost, controller reset,
suspend.

## License

GPL-2.0. `struct nvme_queue_view` is copied from `drivers/nvme/host/pci.c` of the
Linux kernel.
