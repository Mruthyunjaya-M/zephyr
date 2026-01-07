
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/arch/arch_interface.h> // arch_curr_cpu(), arch_proc_id()
#include <zephyr/sys/cpu_load.h>       // optional cpu_load_metric_get()
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/sys/util.h>

/* ------------------------------
 * Demo parameters
 * ------------------------------ */
#define CLASS_COUNT       5
#define THREADS_PER_CLASS 20 /* 5 classes × 20 = 100 threads */
#define TOTAL_THREADS     (CLASS_COUNT * THREADS_PER_CLASS)

#define DEMO_STACK_SIZE   2048 /* QEMU: RAM is ample; 2KB per thread */
#define PRINT_EVERY_ITERS 200  /* rate-limit printk per thread */
#define SLEEP_MS_LIGHT    5
#define SEM_MAX_COUNT     100

/* ------------------------------
 * Workload classes
 * ------------------------------ */
typedef enum {
	WL_DELAY = 0,  /* k_msleep-based periodic yield */
	WL_MUTEX,      /* contended mutex around shared counter */
	WL_SEM,        /* semaphore producer/consumer ping-pong */
	WL_FIFO,       /* FIFO pass small messages */
	WL_SPIN_ATOMIC /* spinlock + atomic to show SMP-safe critical sections */
} workload_t;

/* ------------------------------
 * Shared synchronization objects
 * ------------------------------ */
static struct k_mutex demo_mutex;
K_SEM_DEFINE(demo_sem, 0, SEM_MAX_COUNT);
K_FIFO_DEFINE(demo_fifo);
static struct k_spinlock demo_spin;
static atomic_t demo_atomic = ATOMIC_INIT(0);

/* FIFO message struct */
struct fifo_msg {
	void *fifo_reserved; /* required by k_fifo */
	uint32_t producer_id;
	uint32_t seq;
};

/* ------------------------------
 * Thread bookkeeping
 * ------------------------------ */
struct thread_ctx {
	workload_t wl;
	int idx_global;      /* 0..99 */
	int idx_in_class;    /* 0..19 */
	const char *wl_name; /* human readable name */
};

static struct k_thread threads[TOTAL_THREADS];
K_THREAD_STACK_ARRAY_DEFINE(stacks, TOTAL_THREADS, DEMO_STACK_SIZE);

/* ------------------------------
 * Utility: print CPU/core info
 * ------------------------------ */
static inline void print_where_am_i(const char *tag, int idx)
{
	const struct k_thread *self = k_current_get();
	const char *tname = k_thread_name_get((struct k_thread *)self);

	/* Zephyr CPU index (sequential) */
	struct _cpu *c = arch_curr_cpu();
	unsigned int cpu_id = c ? c->id : 0;

	/* Hardware processor ID (MPIDR-based), may differ from Zephyr CPU index */
	uint32_t hw_id = arch_proc_id();

	printk("[%s] th=%s idx=%d tid=%p on cpu=%u hw=0x%x\n\n", tag, tname ? tname : "noname", idx,
	       self, cpu_id, hw_id);
}

/* ------------------------------
 * Workload implementations
 * ------------------------------ */

/* 1) Delay: sleep in a short loop to show natural scheduling & timeslicing */
static void wl_delay_loop(struct thread_ctx *ctx)
{
	uint32_t iters = 0;
	while (1) {
		if ((iters++ % PRINT_EVERY_ITERS) == 0) {
			print_where_am_i("DELAY", ctx->idx_global);
		}
		k_msleep(SLEEP_MS_LIGHT);
	}
}

/* 2) Mutex: increment a shared counter under contention */
static atomic_t shared_counter = ATOMIC_INIT(0);

static void wl_mutex_loop(struct thread_ctx *ctx)
{
	uint32_t iters = 0;
	while (1) {
		k_mutex_lock(&demo_mutex, K_FOREVER);
		int val = atomic_inc(&shared_counter);
		k_mutex_unlock(&demo_mutex);

		if ((iters++ % PRINT_EVERY_ITERS) == 0) {
			printk("[MUTEX] cnt=%d ", val);
			print_where_am_i("MUTEX", ctx->idx_global);
		}
		k_msleep(SLEEP_MS_LIGHT);
	}
}

/* 3) Semaphore:
 *    half of WL_SEM threads act as producers (give),
 *    half act as consumers (take).
 */
static void wl_sem_loop(struct thread_ctx *ctx, bool producer)
{
	uint32_t iters = 0;
	while (1) {
		if (producer) {
			k_sem_give(&demo_sem);
			if ((iters++ % PRINT_EVERY_ITERS) == 0) {
				print_where_am_i("SEM_PROD", ctx->idx_global);
			}
		} else {
			if (k_sem_take(&demo_sem, K_MSEC(50)) == 0) {
				if ((iters++ % PRINT_EVERY_ITERS) == 0) {
					print_where_am_i("SEM_CONS", ctx->idx_global);
				}
			} else {
				/* timed out, still print occasionally */
				if ((iters++ % PRINT_EVERY_ITERS) == 0) {
					print_where_am_i("SEM_CONS_TO", ctx->idx_global);
				}
			}
		}
		k_msleep(SLEEP_MS_LIGHT);
	}
}

/* 4) FIFO: producers put small messages; consumers get and discard. */
static void wl_fifo_loop(struct thread_ctx *ctx, bool producer)
{
	uint32_t seq = 0;
	uint32_t iters = 0;

	while (1) {
		if (producer) {
			struct fifo_msg *m = k_malloc(sizeof(struct fifo_msg));
			if (m) {
				m->producer_id = ctx->idx_global;
				m->seq = seq++;
				k_fifo_put(&demo_fifo, m);
			}
			if ((iters++ % PRINT_EVERY_ITERS) == 0) {
				print_where_am_i("FIFO_PROD", ctx->idx_global);
			}
		} else {
			struct fifo_msg *m = k_fifo_get(&demo_fifo, K_MSEC(50));
			if (m) {
				/* consume and free */
				k_free(m);
				if ((iters++ % PRINT_EVERY_ITERS) == 0) {
					print_where_am_i("FIFO_CONS", ctx->idx_global);
				}
			} else {
				if ((iters++ % PRINT_EVERY_ITERS) == 0) {
					print_where_am_i("FIFO_CONS_TO", ctx->idx_global);
				}
			}
		}
		k_msleep(SLEEP_MS_LIGHT);
	}
}

/* 5) Spin + atomic: demonstrate SMP-safe critical sections */
static void wl_spin_atomic_loop(struct thread_ctx *ctx)
{
	uint32_t iters = 0;
	while (1) {
		k_spinlock_key_t key = k_spin_lock(&demo_spin);
		int v = atomic_inc(&demo_atomic);
		k_spin_unlock(&demo_spin, key);

		if ((iters++ % PRINT_EVERY_ITERS) == 0) {
			printk("[SPIN] atomic=%d ", v);
			print_where_am_i("SPIN", ctx->idx_global);
		}
		/* busy-ish loop then yield */
		k_msleep(SLEEP_MS_LIGHT);
	}
}

/* ------------------------------
 * Common thread entry
 * ------------------------------ */
static void thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	struct thread_ctx *ctx = (struct thread_ctx *)p1;

	/* name already set by creator */
	print_where_am_i(ctx->wl_name, ctx->idx_global);

	switch (ctx->wl) {
	case WL_DELAY:
		wl_delay_loop(ctx);
		break;
	case WL_MUTEX:
		wl_mutex_loop(ctx);
		break;
	case WL_SEM: {
		/* half producers, half consumers within SEM class */
		bool producer = (ctx->idx_in_class < (THREADS_PER_CLASS / 2));
		wl_sem_loop(ctx, producer);
		break;
	}
	case WL_FIFO: {
		bool producer = (ctx->idx_in_class < (THREADS_PER_CLASS / 2));
		wl_fifo_loop(ctx, producer);
		break;
	}
	case WL_SPIN_ATOMIC:
		wl_spin_atomic_loop(ctx);
		break;
	default:
		/* should never happen */
		while (1) {
			k_msleep(1000);
		}
	}
}

/* ------------------------------
 * Main: create 100 threads
 * ------------------------------ */
int main(void)
{
	printk("=== Zephyr SMP demo (qemu_cortex_a53, 4 cores, 100 threads) ===\n");
	printk("Timeslicing enabled, natural scheduling; Thread Analyzer auto on.\n");

	k_mutex_init(&demo_mutex);

	static struct thread_ctx ctxs[TOTAL_THREADS];
	const char *names[CLASS_COUNT] = {"WL_DELAY", "WL_MUTEX", "WL_SEM", "WL_FIFO", "WL_SPIN"};

	int t = 0;
	for (int cls = 0; cls < CLASS_COUNT; cls++) {
		for (int i = 0; i < THREADS_PER_CLASS; i++, t++) {
			ctxs[t].wl = (workload_t)cls;
			ctxs[t].idx_global = t;
			ctxs[t].idx_in_class = i;
			ctxs[t].wl_name = names[cls];

			k_tid_t tid = k_thread_create(&threads[t], stacks[t],
						      K_THREAD_STACK_SIZEOF(stacks[t]),
						      thread_entry, &ctxs[t], NULL, NULL,
						      /* equal preemptible priority for all */
						      K_PRIO_PREEMPT(5), /* mid-range priority */
						      0,                 /* options */
						      K_NO_WAIT);

			/* Give each thread a human-readable name */
			char tname[24];
			snprintk(tname, sizeof(tname), "%s_%02d", names[cls], i);
			k_thread_name_set(tid, tname);
		}
	}
	return 0;
}
