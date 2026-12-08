/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE

#include <linux/futex.h>
#include <poll.h>
#include <poor_container_of.h>
#include <poor_loop.h>
#include <poor_stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/syscall.h>
#include <unistd.h>

/*
 * Join threads without blocking the loop. A thread handle starts a thread and
 * polls a pidfd of it, which becomes readable once the thread is dead, so the
 * pthread_join() in the completion returns right away. Meanwhile the loop
 * keeps running a timer.
 *
 * The pidfd has to be opened while the thread is alive, otherwise its tid may
 * belong to another thread by then. So a new thread waits on a futex, the gate,
 * until its pidfd is open, and exits right away if opening it failed.
 *
 * Needs Linux 6.9 for PIDFD_THREAD and glibc 2.42 for pthread_gettid_np().
 */
constexpr uint64_t TICK_NS = 100'000'000;

struct thread_handle;

typedef void *thread_handle_fn(void *arg);

/* 'res' is 0 once the thread is joined, or -errno if the poll failed: then the thread is still joinable. */
typedef void thread_handle_exit_fn(struct poor_loop *loop, struct thread_handle *handle, int res, void *result);

struct thread_handle {
	struct poor_loop_op exit_op;
	thread_handle_exit_fn *on_exit;
	thread_handle_fn *fn;
	void *arg;
	pthread_t thread;
	int pidfd;
	atomic_uint gate;
};

static_assert(sizeof(atomic_uint) == sizeof(uint32_t), "a futex is 32 bits");

static void thread_handle_complete(struct poor_loop *loop, struct poor_loop_op *op, const struct io_uring_cqe *cqe)
{
	struct thread_handle *h = container_of(op, struct thread_handle, exit_op);
	void *result = nullptr;

	close(h->pidfd);
	if (cqe->res > 0)
		pthread_join(h->thread, &result);
	h->on_exit(loop, h, cqe->res > 0 ? 0 : cqe->res, result);
}

#define THREAD_HANDLE_INIT(exit_fn) { .exit_op = POOR_LOOP_OP_INIT(thread_handle_complete), .on_exit = (exit_fn) }

[[maybe_unused]] static inline void thread_handle_init(struct thread_handle *h, thread_handle_exit_fn *on_exit)
{
	poor_loop_op_init(&h->exit_op, thread_handle_complete);
	h->on_exit = on_exit;
}

static void *thread_handle_run(void *arg)
{
	struct thread_handle *h = arg;

	while (!atomic_load_explicit(&h->gate, memory_order_acquire))
		syscall(SYS_futex, &h->gate, FUTEX_WAIT_PRIVATE, 0, nullptr);
	return h->pidfd >= 0 ? h->fn(h->arg) : nullptr;
}

/* Returns 0, and then 'on_exit' is called from the loop once the thread is dead, or -errno. */
[[nodiscard]] static int thread_handle_start(struct poor_loop *loop, struct thread_handle *h, thread_handle_fn *fn, void *arg)
{
	int ret = poor_loop_check_sq_space_or_submit(loop, 1);

	if (ret)
		return ret;
	h->fn = fn;
	h->arg = arg;
	atomic_store_explicit(&h->gate, 0, memory_order_relaxed);
	ret = -pthread_create(&h->thread, nullptr, thread_handle_run, h);
	if (ret)
		return ret;
	h->pidfd = pidfd_open(pthread_gettid_np(h->thread), PIDFD_THREAD);
	if (h->pidfd < 0)
		ret = -errno;
	atomic_store_explicit(&h->gate, 1, memory_order_release);
	syscall(SYS_futex, &h->gate, FUTEX_WAKE_PRIVATE, 1);
	if (ret) {
		pthread_join(h->thread, nullptr);
		return ret;
	}
	io_uring_prep_poll_add(poor_loop_get_sqe(loop, &h->exit_op), h->pidfd, POLLIN);
	return 0;
}

struct worker {
	struct thread_handle handle;
	unsigned work_ms;
};

static thread_handle_exit_fn on_worker_exit;
static poor_loop_timer_fn on_tick;

static struct worker workers[] = {
	{ .handle = THREAD_HANDLE_INIT(on_worker_exit), .work_ms = 350 },
	{ .handle = THREAD_HANDLE_INIT(on_worker_exit), .work_ms = 150 },
	{ .handle = THREAD_HANDLE_INIT(on_worker_exit), .work_ms = 250 },
};
static struct poor_loop_timer tick = POOR_LOOP_TIMER_INIT(on_tick);
static unsigned running;
static bool failed;

static void *work(void *arg)
{
	struct worker *w = arg;

	usleep(w->work_ms * 1000);
	return (void *)(uintptr_t)(w->work_ms * 2);
}

static void on_worker_exit(struct poor_loop *loop, struct thread_handle *handle, int res, void *result)
{
	struct worker *w = container_of(handle, struct worker, handle);

	if (res < 0) {
		printerrln("worker ", w - workers, ": poll: ", strerror(-res));
		failed = true;
	} else {
		println("worker ", w - workers, ": joined, result: ", (uintptr_t)result);
	}
	if (!--running) {
		poor_loop_timer_disarm(&tick);
		poor_loop_stop(loop);
	}
}

static void on_tick(struct poor_loop *loop, struct poor_loop_timer *timer)
{
	println("tick, running: ", running);
	poor_loop_timer_arm(loop, timer, timer->deadline + TICK_NS);
}

int main(void)
{
	struct io_uring_params params = {};
	struct poor_loop loop;
	int ret;

	ret = poor_loop_init(&loop, 8, &params);
	if (ret) {
		printerrln("poor_loop_init: ", strerror(-ret));
		return 1;
	}
	foreach_array_ref(workers, w) {
		ret = thread_handle_start(&loop, &w->handle, work, w);
		if (ret) {
			printerrln("thread_handle_start: ", strerror(-ret));
			failed = true;
			break;
		}
		running++;
		println("worker ", w - workers, ": started for ", w->work_ms, " ms");
	}
	if (running) {
		poor_loop_timer_arm(&loop, &tick, poor_loop_now() + TICK_NS);
		ret = poor_loop_run(&loop);
		if (ret)
			printerrln("loop: ", strerror(-ret));
	}
	poor_loop_exit(&loop);
	return ret || failed;
}
