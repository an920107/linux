#ifndef MY_QUEUE_STATS_H
#define MY_QUEUE_STATS_H

#include <linux/types.h>

#define MY_QUEUE_STATS_VERSION 3

struct my_queue_stats {
	__u32 version;
	__u32 size;
	__u32 tid;
	__u32 tgid;
	__u64 wait_attempts;
	__u64 waiter_returns;
	__u64 wake_calls;
	__u64 active_waiters;
	__u32 q_active[3];
	__u32 q_woken_broadcast[3];
	__u64 q_event_seq[3];
};

struct my_thread_info_record {
	unsigned long pid; /* TID */
	unsigned long tgid;
	void *process_descriptor_address;
	void *kernel_mode_stack_address;
	void *pgd_table_address;
};

#endif /* MY_QUEUE_STATS_H */
