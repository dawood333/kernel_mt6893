/*
 * Copyright (C) 2010-2017 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 *
 * membarrier system call
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/syscalls.h>
#include <linux/membarrier.h>
#include <linux/tick.h>
#include <linux/cpumask.h>
#include <linux/atomic.h>

#include "sched.h"	/* for cpu_rq(). */

/*
 * Bitmask made from a "or" of all commands within enum membarrier_cmd,
 * except MEMBARRIER_CMD_QUERY.
 */
#ifdef CONFIG_ARCH_HAS_MEMBARRIER_SYNC_CORE
#define MEMBARRIER_SYNC_CORE_BITMASK \
	(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | \
	 MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)
#else
#define MEMBARRIER_SYNC_CORE_BITMASK 0
#endif

#ifdef CONFIG_RSEQ
#define MEMBARRIER_RSEQ_BITMASK \
	(MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ | \
	 MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_RSEQ)
#else
#define MEMBARRIER_RSEQ_BITMASK 0
#endif

#define MEMBARRIER_CMD_BITMASK	\
	(MEMBARRIER_CMD_SHARED | MEMBARRIER_CMD_PRIVATE_EXPEDITED	\
	| MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED | MEMBARRIER_SYNC_CORE_BITMASK	\
	| MEMBARRIER_RSEQ_BITMASK)

static DEFINE_MUTEX(membarrier_ipi_mutex);

static void ipi_mb(void *info)
{
	smp_mb();	/* IPIs should be serializing but paranoid. */
}

/* Restart any rseq critical section of the thread running on this CPU. */
static void ipi_rseq(void *info)
{
	smp_mb();
	rseq_preempt(current);
}

static int membarrier_private_expedited(int ready, int cpu_id)
{
	smp_call_func_t ipi = ipi_mb;
	int cpu;
	bool fallback = false;
	cpumask_var_t tmpmask;


	if (ready == MEMBARRIER_STATE_PRIVATE_EXPEDITED_SYNC_CORE_READY &&
	    !IS_ENABLED(CONFIG_ARCH_HAS_MEMBARRIER_SYNC_CORE))
		return -EINVAL;
	if (ready == MEMBARRIER_STATE_PRIVATE_EXPEDITED_RSEQ_READY) {
		if (!IS_ENABLED(CONFIG_RSEQ))
			return -EINVAL;
		ipi = ipi_rseq;
	}
	if (!(atomic_read(&current->mm->membarrier_state) & ready))
		return -EPERM;

	/*
	 * ARM64 returns to userspace with ERET, a context synchronization
	 * event. The IPIs below force running sibling threads through that
	 * event; sleeping threads do so before resuming userspace. The
	 * caller also returns through ERET, including on a single CPU.
	 * Only ARM64 selects ARCH_HAS_MEMBARRIER_SYNC_CORE in this tree.
	 * Based on Linux v4.19 membarrier private SYNC_CORE support.
	 */

	if (num_online_cpus() == 1)
		return 0;

	/*
	 * Matches memory barriers around rq->curr modification in
	 * scheduler.
	 */
	smp_mb();	/* system call entry is not a mb. */

	if (cpu_id >= 0) {
		struct task_struct *p;

		if (cpu_id >= nr_cpu_ids || !cpu_online(cpu_id))
			return 0;
		mutex_lock(&membarrier_ipi_mutex);
		cpus_read_lock();
		rcu_read_lock();
		p = task_rcu_dereference(&cpu_rq(cpu_id)->curr);
		if (cpu_online(cpu_id) && p && p->mm == current->mm &&
		    cpu_id != raw_smp_processor_id())
			smp_call_function_single(cpu_id, ipi, NULL, 1);
		rcu_read_unlock();
		cpus_read_unlock();
		smp_mb();	/* exit from system call is not a mb */
		mutex_unlock(&membarrier_ipi_mutex);
		return 0;
	}

	/*
	 * Expedited membarrier commands guarantee that they won't
	 * block, hence the GFP_NOWAIT allocation flag and fallback
	 * implementation.
	 */
	if (!zalloc_cpumask_var(&tmpmask, GFP_NOWAIT)) {
		/* Fallback for OOM. */
		fallback = true;
	}

	mutex_lock(&membarrier_ipi_mutex);
	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct task_struct *p;

		/*
		 * Skipping the current CPU is OK even through we can be
		 * migrated at any point. The current CPU, at the point
		 * where we read raw_smp_processor_id(), is ensured to
		 * be in program order with respect to the caller
		 * thread. Therefore, we can skip this CPU from the
		 * iteration.
		 */
		if (cpu == raw_smp_processor_id())
			continue;
		rcu_read_lock();
		p = task_rcu_dereference(&cpu_rq(cpu)->curr);
		if (p && p->mm == current->mm) {
			if (!fallback)
				__cpumask_set_cpu(cpu, tmpmask);
			else
				smp_call_function_single(cpu, ipi, NULL, 1);
		}
		rcu_read_unlock();
	}
	if (!fallback) {
		preempt_disable();
		smp_call_function_many(tmpmask, ipi, NULL, 1);
		preempt_enable();
		free_cpumask_var(tmpmask);
	}
	cpus_read_unlock();

	/*
	 * Memory barrier on the caller thread _after_ we finished
	 * waiting for the last IPI. Matches memory barriers around
	 * rq->curr modification in scheduler.
	 */
	smp_mb();	/* exit from system call is not a mb */
	mutex_unlock(&membarrier_ipi_mutex);
	return 0;
}

static int membarrier_register_private_expedited(int ready)
{
	struct task_struct *p = current;
	struct mm_struct *mm = p->mm;

	/*
	 * We need to consider threads belonging to different thread
	 * groups, which use the same mm. (CLONE_VM but not
	 * CLONE_THREAD).
	 */
	if (ready == MEMBARRIER_STATE_PRIVATE_EXPEDITED_SYNC_CORE_READY &&
	    !IS_ENABLED(CONFIG_ARCH_HAS_MEMBARRIER_SYNC_CORE))
		return -EINVAL;
	if (ready == MEMBARRIER_STATE_PRIVATE_EXPEDITED_RSEQ_READY &&
	    !IS_ENABLED(CONFIG_RSEQ))
		return -EINVAL;
	if (atomic_read(&mm->membarrier_state) & ready)
		return 0;
	/* Match the upstream registration grace period for shared mm users. */
	if (!(atomic_read(&mm->mm_users) == 1 && get_nr_threads(p) == 1))
		synchronize_sched();
	atomic_or(ready, &mm->membarrier_state);
	return 0;
}

/**
 * sys_membarrier - issue memory barriers on a set of threads
 * @cmd:   Takes command values defined in enum membarrier_cmd.
 * @flags: Currently needs to be 0. For future extensions.
 *
 * If this system call is not implemented, -ENOSYS is returned. If the
 * command specified does not exist, not available on the running
 * kernel, or if the command argument is invalid, this system call
 * returns -EINVAL. For a given command, with flags argument set to 0,
 * this system call is guaranteed to always return the same value until
 * reboot.
 *
 * All memory accesses performed in program order from each targeted thread
 * is guaranteed to be ordered with respect to sys_membarrier(). If we use
 * the semantic "barrier()" to represent a compiler barrier forcing memory
 * accesses to be performed in program order across the barrier, and
 * smp_mb() to represent explicit memory barriers forcing full memory
 * ordering across the barrier, we have the following ordering table for
 * each pair of barrier(), sys_membarrier() and smp_mb():
 *
 * The pair ordering is detailed as (O: ordered, X: not ordered):
 *
 *                        barrier()   smp_mb() sys_membarrier()
 *        barrier()          X           X            O
 *        smp_mb()           X           O            O
 *        sys_membarrier()   O           O            O
 */
SYSCALL_DEFINE3(membarrier, int, cmd, unsigned int, flags, int, cpu_id)
{
	if (cmd == MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ) {
		if (unlikely(flags && flags != MEMBARRIER_CMD_FLAG_CPU))
			return -EINVAL;
	} else if (unlikely(flags)) {
		return -EINVAL;
	}
	if (!(flags & MEMBARRIER_CMD_FLAG_CPU))
		cpu_id = -1;
	switch (cmd) {
	case MEMBARRIER_CMD_QUERY:
	{
		int cmd_mask = MEMBARRIER_CMD_BITMASK;

		if (tick_nohz_full_enabled())
			cmd_mask &= ~MEMBARRIER_CMD_SHARED;
		return cmd_mask;
	}
	case MEMBARRIER_CMD_SHARED:
		/* MEMBARRIER_CMD_SHARED is not compatible with nohz_full. */
		if (tick_nohz_full_enabled())
			return -EINVAL;
		if (num_online_cpus() > 1)
			synchronize_sched();
		return 0;
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
		return membarrier_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_READY, -1);
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
		return membarrier_register_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_READY);
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
		return membarrier_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_SYNC_CORE_READY, -1);
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
		return membarrier_register_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_SYNC_CORE_READY);
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ:
		return membarrier_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_RSEQ_READY, cpu_id);
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_RSEQ:
		return membarrier_register_private_expedited(
			MEMBARRIER_STATE_PRIVATE_EXPEDITED_RSEQ_READY);
	default:
		return -EINVAL;
	}
}
