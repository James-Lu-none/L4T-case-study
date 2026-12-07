// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware-independent harness for upstream Linux v6.7 BPMP control flow.
 * NVIDIA's original functions are extracted at build time, not rewritten.
 * The channel operations and minimal data structures below are test doubles.
 */
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/spinlock.h>

#define MSG_ACK BIT(0)
#define MSG_DATA_MIN_SZ 120U
#define TEGRA_BPMP_MESSAGE_RESET BIT(0)

struct tegra_bpmp;
struct tegra_bpmp_channel {
	struct completion completion;
	struct tegra_bpmp *bpmp;
};
struct tegra_bpmp_message {
	unsigned int mrq;
	struct { const void *data; size_t size; } tx;
	struct { void *data; size_t size; int ret; } rx;
	unsigned long flags;
};
struct tegra_bpmp_ops {
	int (*resume)(struct tegra_bpmp *);
};
struct tegra_bpmp_soc {
	const struct tegra_bpmp_ops *ops;
	struct { struct { unsigned long timeout; } thread; } channels;
};
struct tegra_bpmp {
	struct device *dev;
	const struct tegra_bpmp_soc *soc;
	struct tegra_bpmp_channel *tx_channel;
	spinlock_t atomic_tx_lock;
	bool suspended;
};

struct fixture {
	struct tegra_bpmp bpmp;
	struct device dev;
	struct tegra_bpmp_channel channel;
	struct completion reset_entered, reset_release;
	atomic_t ready, resets, attempts, unsafe;
	bool pause_reset;
	int reset_error;
	int worker_ret;
};

static struct fixture *fixture_of(struct tegra_bpmp *bpmp)
{
	return container_of(bpmp, struct fixture, bpmp);
}

static int mock_resume(struct tegra_bpmp *bpmp)
{
	struct fixture *f = fixture_of(bpmp);

	atomic_inc(&f->resets);
	if (f->pause_reset) {
		complete(&f->reset_entered);
		if (!wait_for_completion_timeout(&f->reset_release,
						 msecs_to_jiffies(10000)))
			return -ETIMEDOUT;
	}
	if (f->reset_error)
		return f->reset_error;
	atomic_set(&f->ready, 1);
	return 0;
}

static const struct tegra_bpmp_ops mock_ops = { .resume = mock_resume };
static const struct tegra_bpmp_soc mock_soc = {
	.ops = &mock_ops,
	.channels.thread.timeout = 1000000,
};

/* Model the boundary where a request first reaches the IPC transport. */
static int mock_submit(struct tegra_bpmp *bpmp)
{
	struct fixture *f = fixture_of(bpmp);

	atomic_inc(&f->attempts);
	if (!atomic_read(&f->ready)) {
		atomic_inc(&f->unsafe);
		return -EIO;
	}
	return 0;
}

static struct tegra_bpmp_channel *
tegra_bpmp_write_threaded(struct tegra_bpmp *bpmp, unsigned int mrq,
			  const void *data, size_t size)
{
	struct fixture *f = fixture_of(bpmp);
	int ret = mock_submit(bpmp);

	if (ret)
		return ERR_PTR(ret);
	complete(&f->channel.completion);
	return &f->channel;
}

static ssize_t tegra_bpmp_channel_write(struct tegra_bpmp_channel *channel,
					unsigned int mrq, unsigned long flags,
					const void *data, size_t size)
{
	return mock_submit(channel->bpmp);
}

static int tegra_bpmp_ring_doorbell(struct tegra_bpmp *bpmp) { return 0; }
static int tegra_bpmp_wait_response(struct tegra_bpmp_channel *channel) { return 0; }
static ssize_t __tegra_bpmp_channel_read(struct tegra_bpmp_channel *channel,
					 void *data, size_t size, int *ret)
{
	*ret = 0;
	return 0;
}
static ssize_t tegra_bpmp_channel_read(struct tegra_bpmp_channel *channel,
				       void *data, size_t size, int *ret)
{
	return __tegra_bpmp_channel_read(channel, data, size, ret);
}

int tegra_bpmp_transfer(struct tegra_bpmp *, struct tegra_bpmp_message *);
int tegra_bpmp_transfer_atomic(struct tegra_bpmp *, struct tegra_bpmp_message *);
#include "bpmp_upstream.inc"

static int fixture_init(struct kunit *test)
{
	struct fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	if (!f)
		return -ENOMEM;
	test->priv = f;
	f->bpmp.dev = &f->dev;
	f->bpmp.soc = &mock_soc;
	f->bpmp.tx_channel = &f->channel;
	f->channel.bpmp = &f->bpmp;
	dev_set_drvdata(&f->dev, &f->bpmp);
	spin_lock_init(&f->bpmp.atomic_tx_lock);
	init_completion(&f->channel.completion);
	init_completion(&f->reset_entered);
	init_completion(&f->reset_release);
	atomic_set(&f->ready, 1);
	atomic_set(&f->resets, 0);
	atomic_set(&f->attempts, 0);
	atomic_set(&f->unsafe, 0);
	return 0;
}

static void simulate_suspend(struct fixture *f)
{
	tegra_bpmp_suspend(&f->dev);
	atomic_set(&f->ready, 0);
}

static int transfer(struct fixture *f, unsigned long flags, bool atomic)
{
	struct tegra_bpmp_message msg = { .flags = flags };
	unsigned long irqflags;
	int ret;

	if (!atomic)
		return tegra_bpmp_transfer(&f->bpmp, &msg);
	local_irq_save(irqflags);
	ret = tegra_bpmp_transfer_atomic(&f->bpmp, &msg);
	local_irq_restore(irqflags);
	return ret;
}

static void normal_transfer(struct kunit *test)
{
	struct fixture *f = test->priv;

	KUNIT_EXPECT_EQ(test, transfer(f, 0, false), 0);
	KUNIT_EXPECT_EQ(test, transfer(f, 0, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->attempts), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 0);
}

static void suspended_rejects_ordinary(struct kunit *test)
{
	struct fixture *f = test->priv;

	simulate_suspend(f);
	KUNIT_EXPECT_EQ(test, transfer(f, 0, false), -EAGAIN);
	KUNIT_EXPECT_EQ(test, transfer(f, 0, true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->attempts), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 0);
}

static void flagged_threaded_resumes(struct kunit *test)
{
	struct fixture *f = test->priv;

	simulate_suspend(f);
	KUNIT_EXPECT_EQ(test, transfer(f, TEGRA_BPMP_MESSAGE_RESET, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->unsafe), 0);
	KUNIT_EXPECT_FALSE(test, f->bpmp.suspended);
	KUNIT_EXPECT_EQ(test, transfer(f, 0, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 1);
}

static void flagged_atomic_resumes(struct kunit *test)
{
	struct fixture *f = test->priv;

	simulate_suspend(f);
	KUNIT_EXPECT_EQ(test, transfer(f, TEGRA_BPMP_MESSAGE_RESET, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->unsafe), 0);
}

static void serialized_control(struct kunit *test)
{
	struct fixture *f = test->priv;

	simulate_suspend(f);
	KUNIT_ASSERT_EQ(test, transfer(f, TEGRA_BPMP_MESSAGE_RESET, false), 0);
	KUNIT_EXPECT_EQ(test, transfer(f, 0, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->unsafe), 0);
}

static int reset_worker(void *data)
{
	struct fixture *f = data;

	f->worker_ret = transfer(f, TEGRA_BPMP_MESSAGE_RESET, false);
	/* Keep the task alive until the test joins it, even on early errors. */
	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_stop())
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/*
 * Characterization, NOT a claimed Jetson regression. Force the interleaving
 * that the real PM sequence might forbid. Expect the upstream behavior:
 * the second request reaches transport before mock readiness.
 */
static void forced_overlap(struct kunit *test, bool second_atomic)
{
	struct fixture *f = test->priv;
	struct task_struct *task;
	unsigned long entered;

	simulate_suspend(f);
	f->pause_reset = true;
	task = kthread_run(reset_worker, f, "bpmp-reset-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));

	entered = wait_for_completion_timeout(&f->reset_entered,
					      msecs_to_jiffies(5000));
	KUNIT_EXPECT_NE(test, entered, 0UL);
	if (entered) {
		KUNIT_EXPECT_FALSE(test, f->bpmp.suspended);
		KUNIT_EXPECT_EQ(test, atomic_read(&f->ready), 0);
		KUNIT_EXPECT_EQ(test, transfer(f, 0, second_atomic), -EIO);
		KUNIT_EXPECT_EQ(test, atomic_read(&f->unsafe), 1);
	}
	/* Always release and join; do not ASSERT while worker can block. */
	complete(&f->reset_release);
	kthread_stop(task);
	KUNIT_EXPECT_EQ(test, f->worker_ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->ready), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->resets), 1);
}

static void forced_threaded_overlap(struct kunit *test)
{
	forced_overlap(test, false);
}

static void forced_atomic_overlap(struct kunit *test)
{
	forced_overlap(test, true);
}

/* Fault injection: upstream ignores the early-resume return value. */
static void resume_error_characterization(struct kunit *test)
{
	struct fixture *f = test->priv;

	simulate_suspend(f);
	f->reset_error = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, transfer(f, TEGRA_BPMP_MESSAGE_RESET, false), -EIO);
	KUNIT_EXPECT_FALSE(test, f->bpmp.suspended);
	KUNIT_EXPECT_EQ(test, atomic_read(&f->unsafe), 1);
}

static struct kunit_case bpmp_cases[] = {
	KUNIT_CASE(normal_transfer),
	KUNIT_CASE(suspended_rejects_ordinary),
	KUNIT_CASE(flagged_threaded_resumes),
	KUNIT_CASE(flagged_atomic_resumes),
	KUNIT_CASE(serialized_control),
	KUNIT_CASE(forced_threaded_overlap),
	KUNIT_CASE(forced_atomic_overlap),
	KUNIT_CASE(resume_error_characterization),
	{}
};

static struct kunit_suite bpmp_suite = {
	.name = "bpmp-resume-case-study",
	.init = fixture_init,
	.test_cases = bpmp_cases,
};
kunit_test_suite(bpmp_suite);
MODULE_LICENSE("GPL");
