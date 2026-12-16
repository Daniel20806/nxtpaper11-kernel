/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ANDROID_REKERNEL_H
#define _ANDROID_REKERNEL_H

#include <linux/types.h>
#include <linux/sched.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/cgroup.h>
#include <linux/freezer.h>

#define REKERNEL_NETLINK_MAX	25	/* Avoid MTK NETLINK_FGD = 26 */
#define REKERNEL_NETLINK_MIN	22
#define REKERNEL_USER_PORT	100
#define REKERNEL_PACKET_SIZE	128
#define REKERNEL_MIN_USERAPP_UID 10000U

#ifdef CONFIG_REKERNEL
extern atomic_t rekernel_ready;

static inline bool rekernel_is_ready(void)
{
	return atomic_read_acquire(&rekernel_ready) != 0;
}

static inline bool rekernel_is_frozen_task(struct task_struct *task)
{
	if (!task)
		return false;

	return cgroup_task_frozen(task) ||
	       cgroup_task_freeze(task) ||
	       cgroup_freezing(task) ||
	       frozen(task);
}

static inline uid_t rekernel_task_uid(struct task_struct *task)
{
	return from_kuid_munged(&init_user_ns, task_uid(task));
}

void rekernel_enqueue_binder_txn(pid_t from_pid, uid_t from_uid,
				 pid_t target_pid, uid_t target_uid,
				 bool oneway, unsigned int code);
void rekernel_enqueue_binder_reply(pid_t from_pid, uid_t from_uid,
				   pid_t target_pid, uid_t target_uid,
				   unsigned int code);
void rekernel_report_binder_buf_full(pid_t target_pid, pid_t from_pid);
void rekernel_report_signal(int sig, struct task_struct *p);
#else
static inline bool rekernel_is_ready(void) { return false; }
static inline bool rekernel_is_frozen_task(struct task_struct *task)
{
	return false;
}
static inline uid_t rekernel_task_uid(struct task_struct *task) { return 0; }
static inline void rekernel_enqueue_binder_txn(pid_t from_pid, uid_t from_uid,
					       pid_t target_pid, uid_t target_uid,
					       bool oneway, unsigned int code) {}
static inline void rekernel_enqueue_binder_reply(pid_t from_pid, uid_t from_uid,
						 pid_t target_pid, uid_t target_uid,
						 unsigned int code) {}
static inline void rekernel_report_binder_buf_full(pid_t target_pid,
						   pid_t from_pid) {}
static inline void rekernel_report_signal(int sig, struct task_struct *p) {}
#endif

#endif /* _ANDROID_REKERNEL_H */
