// SPDX-License-Identifier: GPL-2.0
/*
 * Built-in Re:Kernel async Netlink notifier for frozen user apps.
 *
 * Lock/context safety architecture:
 * - Hooks NEVER allocate skbs, NEVER sleep, and NEVER call netlink_unicast().
 * - Hooks copy plain integer fields into a fixed 128-entry ring buffer under a
 *   leaf raw_spin_lock_irqsave(), drop on overflow, release the lock, and kick
 *   a dedicated ordered workqueue (rekernel_wq).
 * - All skb allocation, string formatting, and netlink_unicast(..., MSG_DONTWAIT)
 *   calls execute strictly in rekernel_wq process context with no binder,
 *   signal, RCU, or tasklist locks held.
 */

#define pr_fmt(fmt) "rekernel: " fmt

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/netlink.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/signal.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include "rekernel.h"

#define REKERNEL_RING_SIZE	128U
#define REKERNEL_RING_MASK	(REKERNEL_RING_SIZE - 1U)

enum rekernel_event_type {
	REKERNEL_EVT_BINDER_TXN = 0,
	REKERNEL_EVT_BINDER_REPLY,
	REKERNEL_EVT_BINDER_BUF_FULL,
	REKERNEL_EVT_SIGNAL,
};

struct rekernel_event {
	u8 type;
	u8 oneway;
	u16 sig;
	pid_t from_pid;
	uid_t from_uid;
	pid_t target_pid;
	uid_t target_uid;
	unsigned int code;
};

atomic_t rekernel_ready = ATOMIC_INIT(0);

static struct sock *rekernel_netlink;
static int rekernel_netlink_unit = -1;
static struct workqueue_struct *rekernel_wq;
static struct proc_dir_entry *rekernel_proc_dir;

static struct rekernel_event rekernel_ring[REKERNEL_RING_SIZE];
static unsigned int rekernel_ring_head;
static unsigned int rekernel_ring_tail;
static unsigned long rekernel_drop_count __maybe_unused;
static DEFINE_RAW_SPINLOCK(rekernel_ring_lock);

static void rekernel_work_fn(struct work_struct *work);
static DECLARE_WORK(rekernel_work, rekernel_work_fn);

static void rekernel_send_netlink_msg(const char *msg, int len)
{
	struct sock *sk = rekernel_netlink;
	struct sk_buff *skb;
	struct nlmsghdr *nlh;

	if (unlikely(!sk || !msg || len <= 0))
		return;

	if (len > REKERNEL_PACKET_SIZE)
		len = REKERNEL_PACKET_SIZE;

	skb = nlmsg_new(REKERNEL_PACKET_SIZE, GFP_ATOMIC);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, NLMSG_DONE, REKERNEL_PACKET_SIZE, 0);
	if (!nlh) {
		nlmsg_free(skb);
		return;
	}

	memset(nlmsg_data(nlh), 0, REKERNEL_PACKET_SIZE);
	memcpy(nlmsg_data(nlh), msg, len);
	NETLINK_CB(skb).dst_group = 0;

	/*
	 * netlink_unicast() always consumes skb, even if no userspace daemon
	 * is currently bound to REKERNEL_USER_PORT (-ECONNREFUSED).
	 */
	(void)netlink_unicast(sk, skb, REKERNEL_USER_PORT, MSG_DONTWAIT);
}

static void rekernel_dispatch_event(const struct rekernel_event *ev)
{
	char msg[REKERNEL_PACKET_SIZE];
	int len = 0;

	switch (ev->type) {
	case REKERNEL_EVT_BINDER_TXN:
		len = scnprintf(msg, sizeof(msg),
				"type=Binder,bindertype=transaction,oneway=%u,from_pid=%d,from=%u,target_pid=%d,target=%u;",
				(unsigned int)ev->oneway,
				ev->from_pid, ev->from_uid,
				ev->target_pid, ev->target_uid);
		break;
	case REKERNEL_EVT_BINDER_REPLY:
		len = scnprintf(msg, sizeof(msg),
				"type=Binder,bindertype=reply,oneway=0,from_pid=%d,from=%u,target_pid=%d,target=%u;",
				ev->from_pid, ev->from_uid,
				ev->target_pid, ev->target_uid);
		break;
	case REKERNEL_EVT_BINDER_BUF_FULL:
		len = scnprintf(msg, sizeof(msg),
				"type=Binder,bindertype=free_buffer_full,oneway=1,from_pid=%d,from=%u,target_pid=%d,target=%u;",
				ev->from_pid, ev->from_uid,
				ev->target_pid, ev->target_uid);
		break;
	case REKERNEL_EVT_SIGNAL:
		len = scnprintf(msg, sizeof(msg),
				"type=Signal,signal=%u,killer_pid=%d,killer=%u,dst_pid=%d,dst=%u;",
				(unsigned int)ev->sig,
				ev->from_pid, ev->from_uid,
				ev->target_pid, ev->target_uid);
		break;
	default:
		return;
	}

	if (len > 0)
		rekernel_send_netlink_msg(msg, len);
}

static void rekernel_work_fn(struct work_struct *work)
{
	struct rekernel_event ev;
	unsigned long flags;
	bool has_ev;

	for (;;) {
		raw_spin_lock_irqsave(&rekernel_ring_lock, flags);
		if (rekernel_ring_head != rekernel_ring_tail) {
			ev = rekernel_ring[rekernel_ring_tail & REKERNEL_RING_MASK];
			rekernel_ring_tail++;
			has_ev = true;
		} else {
			has_ev = false;
		}
		raw_spin_unlock_irqrestore(&rekernel_ring_lock, flags);

		if (!has_ev)
			break;

		rekernel_dispatch_event(&ev);
	}
}

static void rekernel_enqueue_event(const struct rekernel_event *ev)
{
	unsigned long flags;
	bool queued = false;

	if (unlikely(!rekernel_is_ready()))
		return;

	raw_spin_lock_irqsave(&rekernel_ring_lock, flags);
	if ((unsigned int)(rekernel_ring_head - rekernel_ring_tail) < REKERNEL_RING_SIZE) {
		rekernel_ring[rekernel_ring_head & REKERNEL_RING_MASK] = *ev;
		rekernel_ring_head++;
		queued = true;
	} else {
		rekernel_drop_count++;
	}
	raw_spin_unlock_irqrestore(&rekernel_ring_lock, flags);

	if (queued)
		queue_work(rekernel_wq, &rekernel_work);
}

void rekernel_enqueue_binder_txn(pid_t from_pid, uid_t from_uid,
				 pid_t target_pid, uid_t target_uid,
				 bool oneway, unsigned int code)
{
	struct rekernel_event ev;

	ev.type = REKERNEL_EVT_BINDER_TXN;
	ev.oneway = oneway ? 1 : 0;
	ev.sig = 0;
	ev.from_pid = from_pid;
	ev.from_uid = from_uid;
	ev.target_pid = target_pid;
	ev.target_uid = target_uid;
	ev.code = code;
	rekernel_enqueue_event(&ev);
}

void rekernel_enqueue_binder_reply(pid_t from_pid, uid_t from_uid,
				   pid_t target_pid, uid_t target_uid,
				   unsigned int code)
{
	struct rekernel_event ev;

	ev.type = REKERNEL_EVT_BINDER_REPLY;
	ev.oneway = 0;
	ev.sig = 0;
	ev.from_pid = from_pid;
	ev.from_uid = from_uid;
	ev.target_pid = target_pid;
	ev.target_uid = target_uid;
	ev.code = code;
	rekernel_enqueue_event(&ev);
}

void rekernel_report_binder_buf_full(pid_t target_pid, pid_t from_pid)
{
	struct task_struct *target_task;
	struct rekernel_event ev;
	uid_t target_uid;

	if (unlikely(!rekernel_is_ready()))
		return;
	if (target_pid <= 0 || target_pid == from_pid)
		return;

	rcu_read_lock();
	target_task = find_task_by_pid_ns(target_pid, &init_pid_ns);
	if (!target_task || (target_task->flags & PF_EXITING) ||
	    !rekernel_is_frozen_task(target_task)) {
		rcu_read_unlock();
		return;
	}
	target_uid = rekernel_task_uid(target_task);
	rcu_read_unlock();

	if (target_uid < REKERNEL_MIN_USERAPP_UID)
		return;

	ev.type = REKERNEL_EVT_BINDER_BUF_FULL;
	ev.oneway = 1;
	ev.sig = 0;
	ev.from_pid = (from_pid > 0) ? from_pid : current->tgid;
	ev.from_uid = rekernel_task_uid(current);
	ev.target_pid = target_pid;
	ev.target_uid = target_uid;
	ev.code = 0;
	rekernel_enqueue_event(&ev);
}

void rekernel_report_signal(int sig, struct task_struct *p)
{
	struct rekernel_event ev;
	uid_t target_uid;

	if (unlikely(!rekernel_is_ready()))
		return;
	if (sig != SIGKILL && sig != SIGTERM && sig != SIGABRT && sig != SIGQUIT)
		return;
	if (!p || (p->flags & PF_EXITING))
		return;
	if (!rekernel_is_frozen_task(p))
		return;

	target_uid = rekernel_task_uid(p);
	if (target_uid < REKERNEL_MIN_USERAPP_UID)
		return;

	ev.type = REKERNEL_EVT_SIGNAL;
	ev.oneway = 0;
	ev.sig = (u16)sig;
	ev.from_pid = current->tgid;
	ev.from_uid = rekernel_task_uid(current);
	ev.target_pid = p->tgid;
	ev.target_uid = target_uid;
	ev.code = 0;
	rekernel_enqueue_event(&ev);
}

static void rekernel_nl_recv_msg(struct sk_buff *skb)
{
	/* Re:Kernel is kernel->userspace unidirectional; ignore incoming frames. */
}

static int rekernel_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", rekernel_netlink_unit);
	return 0;
}

static int rekernel_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, rekernel_proc_show, NULL);
}

static const struct file_operations rekernel_proc_fops = {
	.owner = THIS_MODULE,
	.open = rekernel_proc_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init rekernel_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = rekernel_nl_recv_msg,
	};
	char unit_name[16];
	int unit;

	rekernel_wq = alloc_ordered_workqueue("rekernel_wq", WQ_MEM_RECLAIM);
	if (!rekernel_wq) {
		pr_err("failed to allocate ordered workqueue\n");
		return -ENOMEM;
	}

	/* Strictly scan 25..22 to never collide with MTK NETLINK_FGD (26). */
	for (unit = REKERNEL_NETLINK_MAX; unit >= REKERNEL_NETLINK_MIN; unit--) {
		rekernel_netlink = netlink_kernel_create(&init_net, unit, &cfg);
		if (rekernel_netlink) {
			rekernel_netlink_unit = unit;
			break;
		}
	}

	if (!rekernel_netlink) {
		pr_err("failed to create netlink socket in range %d..%d\n",
		       REKERNEL_NETLINK_MAX, REKERNEL_NETLINK_MIN);
		destroy_workqueue(rekernel_wq);
		rekernel_wq = NULL;
		return -ENOMEM;
	}

	rekernel_proc_dir = proc_mkdir("rekernel", NULL);
	if (!rekernel_proc_dir) {
		pr_err("failed to create /proc/rekernel\n");
		netlink_kernel_release(rekernel_netlink);
		rekernel_netlink = NULL;
		destroy_workqueue(rekernel_wq);
		rekernel_wq = NULL;
		return -ENOMEM;
	}

	scnprintf(unit_name, sizeof(unit_name), "%d", rekernel_netlink_unit);
	if (!proc_create(unit_name, 0644, rekernel_proc_dir, &rekernel_proc_fops)) {
		pr_err("failed to create /proc/rekernel/%s\n", unit_name);
		proc_remove(rekernel_proc_dir);
		rekernel_proc_dir = NULL;
		netlink_kernel_release(rekernel_netlink);
		rekernel_netlink = NULL;
		destroy_workqueue(rekernel_wq);
		rekernel_wq = NULL;
		return -ENOMEM;
	}

	atomic_set_release(&rekernel_ready, 1);
	pr_info("initialized on netlink unit %d (/proc/rekernel/%s)\n",
		rekernel_netlink_unit, unit_name);
	return 0;
}
late_initcall(rekernel_init);
