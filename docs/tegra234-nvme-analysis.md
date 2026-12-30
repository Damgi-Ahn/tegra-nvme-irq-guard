# NVMe "completion polled" stalls on Tegra234

Notes from looking into 30 second NVMe stalls on Jetson AGX Orin, December 2026.
Each section says whether something was **measured**, **read in the code** or is a
**guess**.

## 1. Symptom

```
nvme nvme0: I/O tag 1005 (33ed) QID 10 timeout, completion polled
```

The message comes from `nvme_timeout()` in `drivers/nvme/host/pci.c`. When a
request reaches the block layer timeout (30 s), the driver disables the interrupt
of the queue and polls it. "completion polled" means that the poll found the
request complete: the drive was done, the driver had not noticed.

It is not a slow drive. In all cases we looked at there was no controller reset
and no PCIe AER error (measured).

## 2. Where it happens

Boards in normal use (builds, tests, large reads), one boot each (measured):

| Board | Kernel | MSI path | NVMe interrupts | Stalls |
|---|---|---|---|---|
| AGX Orin A | 6.8.12-tegra | DesignWare, CPU 0 | 75.2 M | 28 |
| AGX Orin B | 6.8.12-tegra | DesignWare, CPU 0 | 9.5 M | 22 |
| AGX Orin C | 5.15.199-tegra | DesignWare, CPU 0 | 2.1 M | 4 |
| AGX Orin D | 5.15.199-tegra | DesignWare, CPU 0 | 1.9 M | 3 |
| AGX Orin E | 6.8.12-tegra | DesignWare, CPU 0 | 1.8 M | 7 |
| AGX Orin F | 5.15.199-tegra | DesignWare, CPU 0 | 0.9 M | 0 |
| AGX Thor A | 6.8.12-tegra | GIC ITS, one CPU per queue | 12.1 M | 0 |
| AGX Thor B | 6.8.12-tegra | GIC ITS, one CPU per queue | 7.4 M | 0 |

- Orin A to E have the same SSD model (Crucial P310 500 GB). Orin F has a Samsung
  SSD, but it was used too little to say anything about the drive.
- The Thor boards have a third SSD model and a different default for
  `use_threaded_interrupts` and `poll_queues`, so this table alone does not prove
  that the MSI path is the reason.
- The load differed between the boards. Do not read the rates as a ranking.
- Users report the same message on Orin with WD, Kingston and other Crucial drives
  ([forum thread](https://forums.developer.nvidia.com/t/nvme-timeout-completion-polled/380388)).

Queue 1, the queue of CPU 0, is hit much less than the others. It had none of 64
stalls collected from six boards. With the module, which also sees waits that end
by themselves, it had 36 of 2729. CPU 0 is also the CPU that takes all the
interrupts (measured, not explained).

Large reads make it easy to reproduce: 1 MiB `O_DIRECT` reads from 8 CPUs gave
tens to hundreds of stalls in four minutes.

## 3. How an NVMe interrupt travels on Tegra234

1. The SSD writes a completion queue entry (CQE) to memory, then sends an MSI-X
   write.
2. The PCIe nodes in the device tree have no `msi-parent` and no `msi-map`, only
   an interrupt named `msi` (read on a running board). So the MSI receiver inside
   the DesignWare controller is used.
3. That receiver takes the MSI-X write itself, sets a bit in
   `PCIE_MSI_INTR0_STATUS` and raises **one** SPI for all vectors.
   `dw_handle_msi_irq()` reads the status register and calls the handler of every
   bit that is set. The flow handler is `handle_edge_irq`, and
   `dw_pci_msi_set_affinity()` returns `-EINVAL`, so everything runs on one CPU
   (read in the 6.8 code, and seen in `/proc/interrupts`).
4. With `nvme.use_threaded_interrupts=1`, the L4T default, the primary handler is:

```c
static irqreturn_t nvme_irq_check(int irq, void *data)
{
	struct nvme_queue *nvmeq = data;

	if (nvme_cqe_pending(nvmeq))
		return IRQ_WAKE_THREAD;
	return IRQ_NONE;
}
```

If the CQE is not visible yet, the handler returns `IRQ_NONE`. Nothing looks at the
queue again until its next interrupt. If no other request is on that queue, that
is the block layer timeout. Without threaded interrupts `nvme_irq()` has the same
property.

## 4. What could go wrong

| | Idea | For | Against or open |
|---|---|---|---|
| A | The interrupt overtakes the CQE | The MSI ends inside the root port while the CQE goes on to memory, so they do not share the whole path. GICv2m, where the MSI is a memory write too, is reported to fix it. Turning off threaded interrupts is reported not to help, which fits | Not shown directly |
| B | An MSI is lost in the status register handling | One register and one SPI for all vectors, edge flow | The bit is acknowledged before the handler runs, so a second MSI should be seen by that handler |
| C | CPU 0 is too busy | All interrupts are on CPU 0 | Explains delay, not a 30 s stall |
| D | The SSD does not send the interrupt | | Several SSD models |

**A is our favourite and it is a guess.** `/proc/irq/*/spurious` shows that the
handler returns `IRQ_NONE` on all queues, but it does so on Thor as well, because an
interrupt that arrives while the thread is still working finds nothing left to do.
The counter cannot tell the two cases apart.

A direct test would record every `IRQ_NONE`, look at the queue again some
microseconds later and count how often an entry has appeared without a new
interrupt.

## 5. What we tried

All on one AGX Orin (6.8.12-tegra), 1 MiB reads from 8 CPUs, 4 minutes per run.

**Shorter timeout** (`/sys/block/nvme0n1/queue/io_timeout`, 30000 to 2000 ms).
The stalls get shorter, 2 to 3 s, not fewer. 2 s was too short under a mixed load:
with heavy writes and large reads some writes really took up to 3 s and were
aborted.

**Small reads on every CPU** (4 KiB `O_DIRECT` every 20 ms, from user space, no
privileges). The next completion on a queue also collects the one that was missed.

| Small reads | Stalls in three runs | Slowest read |
|---|---|---|
| off | 85, 787, 794 | 2.1, 3.0, 2.1 s |
| on | 0, 1, 0 | 0.03, 2.0, 0.05 s |

This shows that the entry is in memory and that any later look at the queue is
enough. It is the reason for the module.

**This module.** Reads slower than 0.5 s went from 581 in three one minute runs to 0
in three runs, the slowest read from 3.2 s to 0.012 s. The numbers are in the
[README](../README.md#results). One wake-up per event was enough. So the entry is in
memory and complete, and nobody looks. The drive had finished in every case. This
does not decide between A and B.

**Pinning the writer to CPU 0** to use the queue with the fewest stalls: do not do this. In
one run writes were held up for 148 s.

Reported as not helping in the forum thread, not repeated here: turning off APST,
ASPM settings, turning off the host memory buffer, turning off threaded
interrupts, PCIe Gen3. ASPM L1 was already off on our boards.

## 6. Ways to fix it

| | Change | Effort and risk |
|---|---|---|
| 1 | **This module**: look at the queue heads from a timer, wake the interrupt thread | No reboot, nothing replaced. Bounds the stall to a few milliseconds (measured on one board). Depends on a private structure |
| 2 | The same check inside `nvme.ko` | Cleaner, but the driver is in the initrd of boards that boot from NVMe, and it has to follow every kernel update |
| 3 | Route the MSIs through GICv2m | Removes the DesignWare receiver from the path and spreads the interrupts over the CPUs. Needs a patched kernel image and a device tree overlay. A community port is in the forum thread |
| 4 | A fix from NVIDIA | A reply in the forum thread says it is a known issue that is being tracked. No date |

## 7. Open questions

- Is A right? See the test in section 4.
- Why does queue 1 stall so rarely?
- Does the module change latency or CPU load in normal use?
- Suspend and resume, controller reset under load.
