/* SPDX-License-Identifier: GPL-2.0 */
/* POC Selector 3.0.2: private storage for the Android GKI integration. */
#ifndef _KERNEL_SCHED_POC_SELECTOR_H
#define _KERNEL_SCHED_POC_SELECTOR_H

#ifdef CONFIG_SCHED_POC_SELECTOR
struct poc_domain {
	struct sched_domain_shared shared;
	u64 poc_llc_members;
	int poc_cpu_base;
	bool poc_fast_eligible;
	bool poc_cluster_valid;
#ifdef CONFIG_SCHED_SMT
	u8 poc_smt_shift;
	u64 poc_primary_mask;
#endif
	atomic64_t poc_busy_mask ____cacheline_aligned;
	u64 poc_cluster_mask[64] ____cacheline_aligned;
#ifdef CONFIG_SCHED_SMT
	u64 poc_smt_mask[64] ____cacheline_aligned;
#endif
};

static inline struct poc_domain *poc_shared(struct sched_domain_shared *shared)
{
	return shared ? container_of(shared, struct poc_domain, shared) : NULL;
}

static inline size_t poc_sd_shared_size(void)
{
	/* Existing refcount, RCU teardown and kfree(shared) own the entire object. */
	static_assert(offsetof(struct poc_domain, shared) == 0);
	return sizeof(struct poc_domain);
}

DECLARE_STATIC_KEY_FALSE(poc_selector_active);
void poc_sd_shared_init(struct sched_domain *sd, int sd_id);
void __set_cpu_idle_state_poc(int cpu, bool idle);
void poc_notify_scx(bool active);

static inline void set_cpu_idle_state_poc(int cpu, bool idle)
{
	if (static_branch_unlikely(&poc_selector_active) &&
	    !sched_asym_cpucap_active())
		__set_cpu_idle_state_poc(cpu, idle);
}

#include "poc_selector_math.h"
#define POC_CTZ64(v) poc_ctz64(v)

static inline u64 poc_cpumask_to_u64(const struct cpumask *mask,
				    const struct poc_domain *pd)
{
	return poc_extract_mask(cpumask_bits(mask), BITS_TO_LONGS(nr_cpumask_bits),
				pd->poc_cpu_base);
}
#else
#ifdef CONFIG_SMP
static inline size_t poc_sd_shared_size(void)
{
	return sizeof(struct sched_domain_shared);
}

static inline void poc_sd_shared_init(struct sched_domain *sd, int sd_id) { }
#endif
static inline void set_cpu_idle_state_poc(int cpu, bool idle) { }
static inline void poc_notify_scx(bool active) { }
#endif /* CONFIG_SCHED_POC_SELECTOR */

#endif /* _KERNEL_SCHED_POC_SELECTOR_H */
