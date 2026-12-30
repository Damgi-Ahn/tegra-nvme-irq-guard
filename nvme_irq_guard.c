// SPDX-License-Identifier: GPL-2.0
/*
 * nvme_irq_guard - recover NVMe completions whose interrupt had no effect
 *
 * On Jetson AGX Orin (Tegra234) the DesignWare PCIe root port terminates all
 * MSI/MSI-X writes itself and raises one interrupt on CPU 0. Now and then a
 * completion queue entry is in memory but the nvme driver never looks at it
 * again, and the request waits for the 30 s block layer timeout
 * ("I/O tag ... timeout, completion polled").
 *
 * This module does not replace the nvme driver. It looks at every interrupt
 * driven completion queue a few hundred times a second. If the entry at the
 * head of a queue is complete and the head has not moved since the previous
 * look, it wakes the interrupt thread of that queue, which then runs the
 * normal nvme completion path. The queue still has a single consumer.
 *
 * struct nvme_queue is private to drivers/nvme/host/pci.c. The copy below is
 * the same in the 5.15 and 6.8 trees it was checked against, and every queue
 * is verified when the module loads: on any mismatch the module refuses to
 * load.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/nvme.h>
#include <linux/pci.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0) || \
	LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
#error "struct nvme_queue was only checked for 5.15 and 6.8"
#endif

/* Copy of the private structure in drivers/nvme/host/pci.c. Read only. */
struct nvme_queue_view {
	void *dev;
	spinlock_t sq_lock;
	void *sq_cmds;
	spinlock_t cq_poll_lock ____cacheline_aligned_in_smp;
	struct nvme_completion *cqes;
	dma_addr_t sq_dma_addr;
	dma_addr_t cq_dma_addr;
	u32 __iomem *q_db;
	u32 q_depth;
	u16 cq_vector;
	u16 sq_tail;
	u16 last_sq_tail;
	u16 cq_head;
	u16 qid;
	u8 cq_phase;
	u8 sqes;
	unsigned long flags;
#define VIEW_ENABLED	0
#define VIEW_POLLED	3
	__le32 *dbbuf_sq_db;
	__le32 *dbbuf_cq_db;
	__le32 *dbbuf_sq_ei;
	__le32 *dbbuf_cq_ei;
	struct completion delete_done;
};

/* `queues` is the first member of struct nvme_dev. */
struct nvme_dev_view {
	struct nvme_queue_view *queues;
};

#define MAX_QUEUES 65

struct guard_queue {
	int irq;	/* refreshed from process context, 0 = unknown */
	bool armed;	/* a complete entry was at the head last time */
	bool told;	/* this one is already counted */
	u16 head;
	u8 phase;
	ktime_t since;
};

static struct pci_dev *guard_pdev;
static struct nvme_queue_view *guard_queues;
static struct guard_queue state[MAX_QUEUES];
static unsigned int nr_queues;
static struct hrtimer guard_timer;
static struct delayed_work irq_work;
static bool stopping;
static DEFINE_MUTEX(stop_lock);

static char *device = "";
module_param(device, charp, 0444);
MODULE_PARM_DESC(device, "PCI address of the NVMe device, e.g. 0004:01:00.0 (default: the only one)");

static unsigned int period_us = 2000;
module_param(period_us, uint, 0444);
MODULE_PARM_DESC(period_us, "time between two looks in us (500..100000)");

static bool recover = true;
module_param(recover, bool, 0644);
MODULE_PARM_DESC(recover, "wake the interrupt thread (N: only count)");

static unsigned long stuck[MAX_QUEUES];
module_param_array(stuck, ulong, &nr_queues, 0444);
MODULE_PARM_DESC(stuck, "completions found waiting, per queue");

static unsigned long woken;
module_param(woken, ulong, 0444);
MODULE_PARM_DESC(woken, "interrupt threads woken");

static unsigned long skipped;
module_param(skipped, ulong, 0444);
MODULE_PARM_DESC(skipped, "looks where the interrupt was disabled");

static unsigned long max_wait_us;
module_param(max_wait_us, ulong, 0444);
MODULE_PARM_DESC(max_wait_us, "longest wait seen from the first look to the end, us");

static void look(unsigned int i, ktime_t now)
{
	struct nvme_queue_view *q = &guard_queues[i];
	struct guard_queue *s = &state[i];
	unsigned long flags = READ_ONCE(q->flags);
	struct nvme_completion *cqes;
	struct irq_data *data;
	bool complete = false;
	u16 head;
	u8 phase;
	int irq;

	if (test_bit(VIEW_ENABLED, &flags) && !test_bit(VIEW_POLLED, &flags)) {
		head = READ_ONCE(q->cq_head);
		phase = READ_ONCE(q->cq_phase);
		cqes = READ_ONCE(q->cqes);
		if (cqes && head < READ_ONCE(q->q_depth))
			complete = (le16_to_cpu(READ_ONCE(cqes[head].status)) & 1) == phase;
	}

	if (s->armed && (!complete || s->head != head || s->phase != phase)) {
		if (s->told) {
			unsigned long us = ktime_us_delta(now, s->since);

			if (us > max_wait_us)
				max_wait_us = us;
		}
		s->armed = false;
	}
	if (!complete)
		return;
	if (!s->armed) {
		s->armed = true;
		s->told = false;
		s->head = head;
		s->phase = phase;
		s->since = now;
		return;
	}

	/* Complete for a whole period and nobody has taken it. */
	if (!s->told) {
		s->told = true;
		stuck[i]++;
	}
	if (!READ_ONCE(recover))
		return;
	irq = READ_ONCE(s->irq);
	data = irq ? irq_get_irq_data(irq) : NULL;
	if (!data)
		return;
	/*
	 * The nvme timeout handler polls the queue with the interrupt disabled.
	 * Do not start a second consumer then.
	 */
	if (irqd_irq_disabled(data)) {
		skipped++;
		return;
	}
	/* Does nothing unless this queue has a thread on that interrupt. */
	irq_wake_thread(irq, q);
	woken++;
}

static enum hrtimer_restart guard_tick(struct hrtimer *t)
{
	ktime_t now = ktime_get();
	unsigned int i;

	if (READ_ONCE(stopping))
		return HRTIMER_NORESTART;
	for (i = 0; i < nr_queues; i++)
		look(i, now);
	hrtimer_forward_now(t, ns_to_ktime(period_us * NSEC_PER_USEC));
	return HRTIMER_RESTART;
}

/* A controller reset may allocate new vectors. pci_irq_vector() can sleep. */
static void refresh_irqs(struct work_struct *work)
{
	unsigned int i;

	for (i = 0; i < nr_queues; i++) {
		int irq = pci_irq_vector(guard_pdev, READ_ONCE(guard_queues[i].cq_vector));

		WRITE_ONCE(state[i].irq, irq > 0 ? irq : 0);
	}
	if (!READ_ONCE(stopping))
		schedule_delayed_work(&irq_work, HZ);
}

static void guard_stop(void)
{
	mutex_lock(&stop_lock);
	if (!stopping) {
		WRITE_ONCE(stopping, true);
		hrtimer_cancel(&guard_timer);
		cancel_delayed_work_sync(&irq_work);
	}
	mutex_unlock(&stop_lock);
}

/* The queues are freed when the nvme driver lets go of the device. */
static int guard_bus_event(struct notifier_block *nb, unsigned long action, void *data)
{
	if (data == &guard_pdev->dev &&
	    (action == BUS_NOTIFY_UNBIND_DRIVER || action == BUS_NOTIFY_DEL_DEVICE)) {
		guard_stop();
		pr_info("%s: nvme driver is leaving, stopped\n", pci_name(guard_pdev));
	}
	return NOTIFY_DONE;
}

static struct notifier_block guard_nb = { .notifier_call = guard_bus_event };

static struct pci_dev *find_device(void)
{
	struct pci_dev *pdev = NULL, *found = NULL;

	while ((pdev = pci_get_class(PCI_CLASS_STORAGE_EXPRESS, pdev))) {
		if (*device && strcmp(device, pci_name(pdev)))
			continue;
		if (found) {
			pr_err("more than one NVMe device, use device=\n");
			pci_dev_put(found);
			pci_dev_put(pdev);
			return NULL;
		}
		found = pci_dev_get(pdev);
	}
	return found;
}

/* Every field that is read later is checked against what it must be. */
static int check_queues(struct nvme_dev_view *dev)
{
	int vecs = pci_msix_vec_count(guard_pdev);
	unsigned int i;

	guard_queues = dev->queues;
	if (!guard_queues || (!virt_addr_valid(guard_queues) &&
			      !is_vmalloc_addr(guard_queues)))
		return -EINVAL;
	for (i = 0; i < MAX_QUEUES; i++) {
		struct nvme_queue_view *q = &guard_queues[i];

		if (i >= num_possible_cpus() + 1)
			break;
		if (q->dev != dev || q->qid != i || !test_bit(VIEW_ENABLED, &q->flags))
			break;
		if (!q->cqes || !q->q_db || q->q_depth < 2 || q->q_depth > 65536 ||
		    q->cq_head >= q->q_depth || q->cq_phase > 1 || q->sqes != 6 ||
		    (q->flags & ~0xfUL)) {
			pr_err("queue %u does not look like a queue\n", i);
			return -EINVAL;
		}
		if (!test_bit(VIEW_POLLED, &q->flags) &&
		    (vecs <= 0 || q->cq_vector >= vecs ||
		     pci_irq_vector(guard_pdev, q->cq_vector) <= 0)) {
			pr_err("queue %u: no vector %u\n", i, q->cq_vector);
			return -EINVAL;
		}
	}
	if (i < 2) {
		pr_err("found %u queues, need the admin and one I/O queue\n", i);
		return -EINVAL;
	}
	nr_queues = i;
	return 0;
}

static int __init guard_init(void)
{
	struct nvme_dev_view *dev;
	int ret;

	if (period_us < 500 || period_us > 100000)
		return -EINVAL;
	guard_pdev = find_device();
	if (!guard_pdev)
		return -ENODEV;

	device_lock(&guard_pdev->dev);
	dev = pci_get_drvdata(guard_pdev);
	if (!guard_pdev->dev.driver || strcmp(guard_pdev->dev.driver->name, "nvme") || !dev) {
		pr_err("%s is not driven by nvme\n", pci_name(guard_pdev));
		ret = -ENODEV;
	} else {
		ret = check_queues(dev);
	}
	if (!ret)
		ret = bus_register_notifier(&pci_bus_type, &guard_nb);
	if (ret) {
		device_unlock(&guard_pdev->dev);
		pci_dev_put(guard_pdev);
		return ret;
	}
	hrtimer_init(&guard_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	guard_timer.function = guard_tick;
	INIT_DELAYED_WORK(&irq_work, refresh_irqs);
	refresh_irqs(NULL);
	hrtimer_start(&guard_timer, ns_to_ktime(period_us * NSEC_PER_USEC), HRTIMER_MODE_REL_HARD);
	device_unlock(&guard_pdev->dev);

	pr_info("%s: %u queues, every %u us, recover=%d\n", pci_name(guard_pdev),
		nr_queues, period_us, recover);
	return 0;
}

static void __exit guard_exit(void)
{
	bus_unregister_notifier(&pci_bus_type, &guard_nb);
	guard_stop();
	pr_info("woken %lu, longest wait %lu us\n", woken, max_wait_us);
	pci_dev_put(guard_pdev);
}

module_init(guard_init);
module_exit(guard_exit);

MODULE_DESCRIPTION("Recover NVMe completions whose interrupt had no effect (Tegra234)");
MODULE_LICENSE("GPL");
