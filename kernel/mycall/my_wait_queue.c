#include <linux/kernel.h>
#include <linux/syscalls.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/mm_types.h>
#include <linux/atomic.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/errno.h>
#include "my_queue_stats.h"

#define MY_QUEUE_COUNT 3

struct my_wait_queue {
	wait_queue_head_t wq; /* 真正讓 thread 排隊睡覺的 Linux wait queue */
	atomic64_t event_seq; /* 事件序號（像叫號機號碼，每次 clean 就 +1） */
	atomic_t active_waiters; /* 目前正在這條 queue 睡覺的人數 */
	atomic_t woken_broadcast; /* 這條 queue 被 clean 廣播過幾次 */
};

/* 靜態初始化 3 條獨立的 queue（對應 queue_id = 1, 2, 3） */
/*
 * 為什麼用 __WAIT_QUEUE_HEAD_INITIALIZER(...) 靜態初始化？
 * wait_queue_head_t 裡面有一個指向自己的 linked list 頭尾指標，必須在它最終所在的記憶體位址初始化，
 * 不能建在區域變數再複製過去（不然指標會指到無效的 stack）。直接用這個巨集在編譯期就初始化好最安全。
 */
static struct my_wait_queue custom_queues[MY_QUEUE_COUNT] = {
	[0] = {
		.wq = __WAIT_QUEUE_HEAD_INITIALIZER(custom_queues[0].wq),
		.event_seq = ATOMIC64_INIT(0),
		.active_waiters = ATOMIC_INIT(0),
		.woken_broadcast = ATOMIC_INIT(0),
	},
	[1] = {
		.wq = __WAIT_QUEUE_HEAD_INITIALIZER(custom_queues[1].wq),
		.event_seq = ATOMIC64_INIT(0),
		.active_waiters = ATOMIC_INIT(0),
		.woken_broadcast = ATOMIC_INIT(0),
	},
	[2] = {
		.wq = __WAIT_QUEUE_HEAD_INITIALIZER(custom_queues[2].wq),
		.event_seq = ATOMIC64_INIT(0),
		.active_waiters = ATOMIC_INIT(0),
		.woken_broadcast = ATOMIC_INIT(0),
	},
};

/* 全域統計計數器 */
/*
 * 為什麼計數器都要用 atomic_t / atomic64_t，不能用普通 int？
 * 因為多核 CPU 會有多條 thread 同時跑進這些 syscall。如果用普通的 count++，
 * 兩顆 CPU 同時讀到 0、各自加 1 寫回 1，就會少算一次（Data Race）。
 * 用 atomic 可以保證加減操作是不可分割的，也不會被編譯器亂優化。
 */
static atomic64_t global_wait_attempts = ATOMIC64_INIT(0);
static atomic64_t global_waiter_returns = ATOMIC64_INIT(0);
static atomic64_t global_wake_calls = ATOMIC64_INIT(0);

SYSCALL_DEFINE1(enter_wait_queue, int, queue_id)
{
	struct my_wait_queue *q;
	s64 seq_snapshot;
	int ret;

	/* 1. 檢查參數：只接受 1, 2, 3，其他直接回傳錯誤，不動任何計數器 */
	if (queue_id < 1 || queue_id > MY_QUEUE_COUNT)
		return -EINVAL;

	/* 陣列索引是 0, 1, 2，所以 queue_id 要減 1 */
	q = &custom_queues[queue_id - 1];

	/* 2. 先記下「我進來睡覺前的叫號機號碼」 */
	seq_snapshot = atomic64_read(&q->event_seq);

	/* 3. 更新計數器：嘗試等待數 +1、目前睡覺人數 +1 */
	/*
	 * 為什麼要先讀 seq_snapshot，再 active_waiters++（中間加 smp_mb__before_atomic()）？
	 * 因為驗證程式一旦看到 active_waiters 變成 1，就會立刻呼叫 clean_wait_queue。
	 * 如果我們反過來先加人數再讀快照，有可能對方剛好把 event_seq 加 1 了，我們才讀到新號碼，
	 * 結果就錯過這次喚醒、永遠睡死！先拍快照再加人數就不會發生這個 race condition。
	 */
	atomic64_inc(&global_wait_attempts);
	smp_mb__before_atomic();
	atomic_inc(&q->active_waiters);

	/* 4. 進入睡眠，直到 event_seq 變得跟剛才記的快照不一樣 */
	/*
	 * wait_event_interruptible(wq, condition) 裡面做了什麼？
	 * 1. 先檢查一次 condition（event_seq != seq_snapshot）是不是已經成立了；成立就不睡直接走。
	 * 2. 不成立的話，把目前的 thread（current）放進 q->wq 名單裡，把 thread 狀態改成 TASK_INTERRUPTIBLE
	 *   （在 /proc 會看到狀態 S），然後呼叫排程器 schedule() 讓出 CPU。此時它 0% 耗 CPU。
	 * 3. 之後有人叫醒它時，它會變成可執行狀態（Runnable，狀態 R），等排程器輪到它跑時，會重新檢查一次 condition。
	 *    確定真的變了，才從 wait_event_interruptible 回傳 0！
	 */
	ret = wait_event_interruptible(q->wq, atomic64_read(&q->event_seq) !=
						      seq_snapshot);

	/* 5. 不管是正常被叫醒，還是被 Ctrl+C/signal 打斷，離開前都要扣回人數並記錄返回 */
	atomic_dec(&q->active_waiters);
	atomic64_inc(&global_waiter_returns);

	return ret; /* 正常醒來會是 0；被 signal 中斷會是 -ERESTARTSYS */
}

SYSCALL_DEFINE1(clean_wait_queue, int, queue_id)
{
	struct my_wait_queue *q;

	if (queue_id < 1 || queue_id > MY_QUEUE_COUNT)
		return -EINVAL;

	q = &custom_queues[queue_id - 1];

	/* 1. 一定要「先」把 event_seq 加 1（atomic64_inc_return 同時帶記憶體屏障） */
	/*
	 * 為什麼必須「先改 event_seq，再呼叫 wake_up_all()」？
	 * 假設反過來先叫醒、再改號碼：另一顆 CPU 上的 thread 馬上被叫醒了，它立刻去重檢 event_seq != seq_snapshot，
	 * 結果發現號碼還沒變！它就會以為是假警報（spurious wakeup）又回去睡覺，而你的 wake_up_all() 已經喊完了，
	 * 那條 thread 就永遠醒不來了！
	 */
	atomic64_inc_return(&q->event_seq);

	/* 2. 更新廣播次數統計（即使當下沒人在睡覺，也要 +1） */
	atomic_inc(&q->woken_broadcast);
	atomic64_inc(&global_wake_calls);

	/* 3. 叫醒這條 queue 上所有睡覺中的 thread */
	/*
	 * wake_up_all(&q->wq)：把休息室裡所有排隊的 thread 標記為可執行（Runnable）放回排程器佇列，
	 * 但注意：它只是「叫醒」它們，不是立刻把 CPU 交給它們，何時真正執行由 Linux 排程器決定。
	 */
	wake_up_all(&q->wq);

	return 0;
}

SYSCALL_DEFINE1(get_wait_queue_stats, struct my_queue_stats __user *, u_stats)
{
	struct my_queue_stats k;
	__u64 total_active = 0; int i;

	if (!u_stats)
		return -EINVAL;

	/* 先整塊清零，避免把 kernel stack 上殘留的垃圾資料洩漏給 userspace */
	memset(&k, 0, sizeof(k));

	/* 先讀 returns 再讀 attempts，確保看起來不會出現 returns > attempts */
	k.waiter_returns = (__u64)atomic64_read(&global_waiter_returns);
	smp_rmb();
	k.wait_attempts = (__u64)atomic64_read(&global_wait_attempts);
	k.wake_calls = (__u64)atomic64_read(&global_wake_calls);

	for (i = 0; i < MY_QUEUE_COUNT; i++) {
		int active = atomic_read(&custom_queues[i].active_waiters);

		if (unlikely(active < 0))
			active = 0;

		total_active += (__u64)active;
		k.q_active[i] = (__u32)active;
		k.q_woken_broadcast[i] =
			(__u32)atomic_read(&custom_queues[i].woken_broadcast);
		k.q_event_seq[i] =
			(__u64)atomic64_read(&custom_queues[i].event_seq);
	}

	k.version = MY_QUEUE_STATS_VERSION;
	k.size = (__u32)sizeof(k);
	k.tid = (__u32)task_pid_vnr(current);
	k.tgid = (__u32)task_tgid_vnr(current);
	k.active_waiters = total_active;

	/* 安全地把資料從 kernel 複製回 userspace；回傳非 0 代表複製失敗（例如壞指標） */
	/* __user 與 copy_to_user()：使用者傳進來的指標 u_stats 不可信任（可能是 NULL 或無效位址），
	 * 在現代 CPU（SMAP 保護機制）下，kernel 直接寫 *u_stats = k 會直接當機（Kernel Oops）。
	 * 所以一定先填在 kernel 區域變數 k，最後用 copy_to_user() 安全複製回去。
	 */
	if (copy_to_user(u_stats, &k, sizeof(k)))
		return -EFAULT;

	return 0;
}

SYSCALL_DEFINE1(my_get_thread_kernel_info, void __user *, user_buf)
{
	struct my_thread_info_record rec;
	struct mm_struct *mm;

	if (!user_buf)
		return -EINVAL;

	memset(&rec, 0, sizeof(rec));

	/* 取得目前這條 thread 的 TID 與所屬 process 的 TGID */
	/*
	 * task_pid_vnr(current) vs task_tgid_vnr(current)：
	 * - 在 Linux Kernel 眼裡，每條 thread 都是一個獨立的 task。
	 * - Kernel 裡的 pid 其實對應到 userspace 的 TID（執行緒編號，每條 thread 不一樣）。
	 * - Kernel 裡的 tgid（Thread Group ID）對應到 userspace 的 PID（行程編號，同一支程式生出來的多條 thread 共享同一個 TGID）。
	 * - 加 _vnr 是為了相容 PID namespace，確保讀出來的數字跟 userspace gettid() / getpid() 一模一樣。
	 */
	rec.pid = (unsigned long)task_pid_vnr(current);
	rec.tgid = (unsigned long)task_tgid_vnr(current);

	/* current 就是指向目前這條 thread 的 task_struct 指標 */
	rec.process_descriptor_address = (void *)current;

	/* 這條 thread 專屬的 kernel stack 起始位址 */
	/*
	 * task_stack_page(current)：每條 thread 進到 kernel 執行 syscall 時，
	 * 都要有自己獨立的 kernel stack 存區域變數，不然大家同時呼叫 syscall 會互相蓋掉堆疊。
	 * 所以同 process 的不同 thread，這欄會不一樣。
	 */
	rec.kernel_mode_stack_address = task_stack_page(current);

	/* 這個 process 的分頁表頂層目錄（PGD）起始位址 */
	/*
	 * mm->pgd：PGD 是虛擬記憶體頁表的根目錄。同一個 process 的所有 thread 共享同一份記憶體空間
	 * （共用全域變數、heap），所以它們的 mm 和 pgd 會完全一樣；但不同 process 的 pgd 就會不一樣。
	 */
	mm = current->mm ? current->mm : current->active_mm;
	rec.pgd_table_address = mm ? (void *)mm->pgd : NULL;

	if (copy_to_user(user_buf, &rec, sizeof(rec)))
		return -EFAULT;

	/* 注意！講義規定這個 syscall 成功要回傳 > 0（例如 1），失敗回傳 <= 0 */
	return 1;
}
