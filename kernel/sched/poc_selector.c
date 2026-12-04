// SPDX-License-Identifier: GPL-2.0
/*
 * Piece-Of-Cake (POC) CPU Selector
 *
 * Fast idle CPU selector inspired by RitzDaCat's scx_cake scheduler
 * "Piece of Cake" - making idle CPU search a piece of cake!
 *
 * Tracks idle state in per-LLC atomic64_t bitmaps with lock-free
 * atomic64_read/or/andnot for O(1) idle CPU lookup.
 * Supports up to 64 CPUs per LLC (single 64-bit word).
 * Includes affinity-aware filtering via cpumask intersection.
 *
 * When the fast path is not eligible (LLC exceeds 64 CPUs),
 * returns -1 to let CFS standard select_idle_cpu handle it.
 *
 * Copyright (C) 2026 Masahito Suzuki
 *
 * Acknowledgements:
 *   This work is heavily inspired by RitzDaCat's scx_cake scheduler.
 *
 *   The select_idle_sibling() restructuring on which the POC fast
 *   path depends (is_idle_core() helper, @sync parameter, hoisting
 *   the recent_used_cpu check to the function top, switching the
 *   target fast-return to is_idle_core()) is adapted from:
 *
 *     Andrea Righi, Mario Roy, and Eric Naim
 *     ("sched/fair: Prefer the previous cpu for wakeup")
 *
 *       - Andrea Righi: is_idle_core() helper and idle-core
 *         target selection in select_idle_sibling()
 *       - Mario Roy: prev-cpu preference and recent_used_cpu
 *         hoisting with idle-core check
 *
 *   Special thanks to the algorithm inventors whose research enabled
 *   the O(1) techniques used in this implementation:
 *
 *     - Prashant Pandey, Michael A. Bender, Rob Johnson
 *       ("A Fast x86 Implementation of Select")
 *
 *     - Daniel Lemire
 *       ("Fast Random Integer Generation in an Interval")
 */

#include <linux/prefetch.h>

/*
 * GKI adaptation: bitmap state is in the private poc_domain allocation.
 * Use atomic bitmap writers; no task_struct or rq fields are required.
 * Learned WF_SYNC handoff/preemption changes are intentionally excluded.
 */

#ifdef CONFIG_SCHED_POC_SELECTOR

/**************************************************************
 * Version Information:
 */

#define SCHED_POC_SELECTOR_AUTHOR   "Masahito Suzuki"
#define SCHED_POC_SELECTOR_PROGNAME "Piece-Of-Cake (POC) CPU Selector"

#define SCHED_POC_SELECTOR_VERSION  "3.0.2-gki"

DEFINE_STATIC_KEY_FALSE(poc_selector_active);
static DEFINE_STATIC_KEY_FALSE(sched_poc_smt_fallback);
static DEFINE_STATIC_KEY_TRUE(sched_poc_smt_consecutive);
static DEFINE_STATIC_KEY_TRUE(sched_poc_smt_uniform);
static DEFINE_STATIC_KEY_FALSE(sched_poc_target_sticky);
static DEFINE_STATIC_KEY_TRUE(sched_poc_greedy_search);
static DEFINE_STATIC_KEY_TRUE(sched_poc_packed);
static DEFINE_STATIC_KEY_TRUE(sched_poc_rr_improved);
static bool sched_poc_selector = true;
static bool poc_scx_active;
static DEFINE_MUTEX(poc_control_lock);

enum poc_level {
	POC_LV1S,		/* target CPU sticky (L1/TLB affinity) */
	POC_LV1T,		/* target core idle */
	POC_LV1P,		/* prev core idle */
	POC_LV1R,		/* recent core idle */
	POC_LV2,		/* idle core in L2 cluster */
	POC_LV3,		/* idle core across LLC (RR) */
	POC_LV4P,		/* prev's SMT sibling (cache locality) */
	POC_LV4R,		/* recent's SMT sibling (warm cache) */
	POC_LV4T,		/* target's SMT sibling */
	POC_LV5,		/* idle CPU in L2 cluster */
	POC_LV6,		/* idle CPU across LLC (RR) */
	POC_FALLBACK,	/* POC returned -1, CFS fallback */
	POC_NR_LEVELS
};

#define POC_SMT_LEVEL_OFFSET (POC_LV5 - POC_LV2)

static DEFINE_STATIC_KEY_FALSE(sched_poc_count_enabled);

static DEFINE_PER_CPU(unsigned long[POC_NR_LEVELS], poc_debug_cnt);

static __always_inline void poc_count(enum poc_level lv)
{
	if (static_branch_unlikely(&sched_poc_count_enabled))
		__this_cpu_inc(poc_debug_cnt[lv]);
}

/**************************************************************
 * Per-CPU round-robin counter and division-free mapping:
 */

static DEFINE_PER_CPU(u32, poc_rr_counter);

/*
 * POC_CTZ64 — Portable Count Trailing Zeros (64-bit)
 *
 * Three-tier architecture detection:
 *
 *   Tier 1: Native hardware CTZ with well-defined zero semantics
 *     x86-64 + BMI1 (__BMI__): TZCNT — returns 64 for input 0
 *     ARM64:                   RBIT + CLZ
 *     RISC-V Zbb:              CTZ instruction
 *
 *   Tier 2: x86-64 without BMI1 (Bulldozer, pre-Haswell, etc.)
 *     BSF is fast (~3 cyc) but UNDEFINED for input 0.
 *     On AMD Bulldozer: BSF(0) leaves dest register unchanged (stale value).
 *     On Intel pre-Haswell: BSF(0) is architecturally undefined.
 *     Wrap with explicit zero check to guarantee returning 64.
 *
 *   Tier 3: De Bruijn fallback (BPF, unknown architectures)
 *     Software multiply + 64-entry table lookup, branchless O(1).
 */

/*
 * POC_CTZ64 is defined in sched.h for use by load balancer functions.
 * Here we only define POC_CTZ64_NAME for sysfs hardware info display.
 */
#if defined(__x86_64__) && defined(__BMI__)
#define POC_CTZ64_NAME "HW (TZCNT)"
#elif defined(__aarch64__)
#define POC_CTZ64_NAME "HW (RBIT+CLZ)"
#elif defined(__riscv) && defined(__riscv_zbb)
#define POC_CTZ64_NAME "HW (ctz)"
#elif defined(__x86_64__)
#define POC_CTZ64_NAME "HW (BSF)"
#else
#define POC_CTZ64_NAME "SW (De Bruijn)"
#endif

/* The GKI integration uses the portable bounded bit-select implementation. */
#define POC_PTSELECT_NAME "SW (loop)"

/**************************************************************
 * Idle mask accessors:
 */

/*
 * poc_idle_cpu_mask - Get idle CPU bitmask filtered by LLC and affinity
 * @affinity: task's allowed CPU mask (poc-relative, from poc_cpumask_to_u64)
 * @sd_share: per-LLC shared data
 *
 * Returns a snapshot of idle CPUs within this LLC, masked by
 * llc_members (valid CPUs) and @affinity (task placement).
 *
 * One atomic64_read snapshots the complement of the shared busy mask.
 */
static __always_inline u64 poc_idle_cpu_mask(u64 affinity,
	struct poc_domain *sd_share)
{
	/* Atomic bitmap writers update this word on idle-loop entry/exit. */
	u64 cpus = ~(u64)atomic64_read(&sd_share->poc_busy_mask);

	return cpus & sd_share->poc_llc_members & affinity;
}


#ifdef CONFIG_SCHED_SMT
/*
 * poc_idle_core_mask - Get idle core bitmask
 * @cpu_mask: snapshot of idle CPUs (already masked by llc_members & affinity)
 * @sd_share: per-LLC shared data
 *
 * Returns a bitmask with bits set at core representative positions
 * (lowest-numbered sibling) for cores where ALL SMT siblings are idle.
 *
 * Three-tier derivation:
 *
 *   Tier 1 (consecutive 2-way SMT): 3 register ops with compile-time
 *   constants — AND, SHR 1, AND 0x5555...  No memory loads.
 *
 *   Tier 2 (uniform stride-N 2-way SMT): 3 register ops with
 *   precomputed per-LLC shift and primary mask — AND, SHR N, AND.
 *   Two extra loads (poc_smt_shift, poc_primary_mask) from sd_share,
 *   but no write-path overhead.
 *
 *   Tier 3 (exotic: >2-way SMT or non-uniform topology): derives the
 *   idle-core mask at read time from the per-CPU SMT sibling masks
 *   (poc_smt_mask[]), testing each idle CPU for a fully idle core.
 */
static __always_inline u64 poc_idle_core_mask(u64 cpu_mask,
	struct poc_domain *sd_share)
{
	/* Tier 1: consecutive — constants only, zero loads */
	if (static_branch_likely(&sched_poc_smt_consecutive))
		return cpu_mask & (cpu_mask >> 1) & 0x5555555555555555ULL;

	/* Tier 2: uniform stride-N — precomputed shift + mask */
	if (static_branch_likely(&sched_poc_smt_uniform))
		return cpu_mask & (cpu_mask >> sd_share->poc_smt_shift)
				& sd_share->poc_primary_mask;

	/* Tier 3: exotic - derive idle cores from the per-CPU SMT sibling masks */
	u64 cores = 0;
	u64 t = cpu_mask;

	while (t) {
		int b = POC_CTZ64(t);

		if ((cpu_mask & sd_share->poc_smt_mask[b]) ==
				sd_share->poc_smt_mask[b])
			cores |= 1ULL << b;
		t &= t - 1;
	}
	return cores;
}
#endif /* CONFIG_SCHED_SMT */

/* Called on idle-loop entry/exit. The domain remains alive under RCU. */
void __set_cpu_idle_state_poc(int cpu, bool idle)
{
	struct poc_domain *sd_share;
	int bit;

	rcu_read_lock();
	sd_share = poc_shared(rcu_dereference(per_cpu(sd_llc_shared, cpu)));
	if (!sd_share || !sd_share->poc_fast_eligible)
		goto out;
	bit = cpu - sd_share->poc_cpu_base;
	if ((unsigned int)bit >= 64)
		goto out;
	if (idle)
		atomic64_andnot(BIT_ULL(bit), &sd_share->poc_busy_mask);
	else
		atomic64_or(BIT_ULL(bit), &sd_share->poc_busy_mask);
out:
	rcu_read_unlock();
}

/**************************************************************
 * Idle CPU selection helpers:
 */

/* Test whether a single CPU is idle in a POC bitmap snapshot.
 * Assumes cpu_mask is in scope.
 */
#define POC_IDLE_CPU(bit)	(cpu_mask & (1ULL << (bit)))
/* Scope-free validity checks — usable in any function. */
#define POC_CPU_VALID(cpu)	((cpu) >= 0)
#define POC_CPU_IN_LLC(bit)	((unsigned int)(bit) < 64)

static __always_inline int poc_select_rr_improved(int base, u64 mask, u32 counter)
{
	return base + poc_pick_rr(mask, counter, true);
}

static __always_inline int poc_select_rr(int base, u64 mask, u32 counter)
{
	return base + poc_pick_rr(mask, counter,
				  static_branch_likely(&sched_poc_rr_improved));
}

/*
 * poc_cluster_search - Search for an idle CPU within the target's L2 cluster
 * @base: poc_cpu_base (smallest CPU ID in this LLC)
 * @tgt_bit: target CPU's POC-relative bit position
 * @sd_share: per-LLC shared data containing cluster geometry
 * @mask: snapshot of idle bitmask (cores or cpus, caller decides)
 *
 * Uses pre-computed cluster mask for O(1) lookup via CTZ.
 * Returns: idle CPU number if found within cluster, -1 otherwise.
 */
static __always_inline int poc_cluster_search(int base, int tgt_bit,
	struct poc_domain *sd_share, u64 mask)
{
	u64 cls_idle = mask & sd_share->poc_cluster_mask[tgt_bit];

	if (!cls_idle)
		return -1;

	if (static_branch_likely(&sched_poc_rr_improved)) {
		/* Improved path: inc counter here so LV3 fallback sees fresh value */
		unsigned int counter = __this_cpu_inc_return(poc_rr_counter);

		return poc_select_rr_improved(base, cls_idle, counter);
	}

	/* Current strategy: ctz lowest-bit (no RR), unchanged */
	return base + POC_CTZ64(cls_idle);
}

#ifdef CONFIG_SCHED_SMT
/*
 * poc_smt_sibling_mask - Get SMT sibling bitmask for a given CPU
 * @bit: POC-relative bit position
 * @sd_share: per-LLC shared data
 *
 * Three-tier computation matching poc_idle_core_mask():
 *
 *   Tier 1 (consecutive): 3ULL << (bit & ~1) — shift only, zero loads.
 *
 *   Tier 2 (uniform stride-N): determine sibling via poc_smt_shift
 *   and poc_primary_mask.  Avoids poc_smt_mask[] array lookup.
 *
 *   Tier 3 (exotic): loads from pre-computed poc_smt_mask[] table.
 */
static __always_inline u64 poc_smt_sibling_mask(int bit,
	struct poc_domain *sd_share)
{
	if (static_branch_likely(&sched_poc_smt_consecutive))
		return 3ULL << (bit & ~1);

	if (static_branch_likely(&sched_poc_smt_uniform)) {
		u8 shift = sd_share->poc_smt_shift;
		int sib = (sd_share->poc_primary_mask & (1ULL << bit))
				? bit + shift : bit - shift;
		if (unlikely(sib < 0 || sib >= 64))
			return 1ULL << bit;
		return (1ULL << bit) | (1ULL << sib);
	}

	return sd_share->poc_smt_mask[bit];
}

/*
 * poc_find_idle_smt_sibling - Find an idle CPU among target and its SMT siblings
 * @base: poc_cpu_base (smallest CPU ID in this LLC)
 * @tgt_bit: target CPU's POC-relative bit position
 * @cpu_mask: snapshot of idle CPU bitmask
 * @smt_mask: pre-computed SMT sibling mask for target (includes self)
 *
 * Searches target itself and its SMT siblings for an idle CPU.
 * Target is checked first for cache locality.
 * Returns: idle CPU number if found, -1 otherwise
 */
static __always_inline int poc_find_idle_smt_sibling(
	int base, int tgt_bit, u64 cpu_mask, u64 smt_mask)
{
	/* Check target first for cache locality */
	if (POC_IDLE_CPU(tgt_bit))
		return base + tgt_bit;

	u64 idle_sibs = cpu_mask & smt_mask;

	if (idle_sibs)
		return base + POC_CTZ64(idle_sibs);

	return -1;
}
/*
 * poc_try_idle_smt - Find an idle CPU among a CPU and its SMT siblings
 * @base: poc_cpu_base (smallest CPU ID in this LLC)
 * @cpu: the CPU to check (and its SMT siblings)
 * @cpu_mask: snapshot of idle CPU bitmask
 * @sd_share: per-LLC shared data
 *
 * Checks if the given CPU or any of its SMT siblings is idle.
 * Caller is responsible for poc_count() and poc_commit_selection().
 * Returns: idle CPU number if found, -1 otherwise
 */
static __always_inline int poc_try_idle_smt(int base, int cpu,
	u64 cpu_mask, struct poc_domain *sd_share)
{
	int bit = cpu - base;

	if (sd_share->poc_llc_members & (1ULL << bit)) {
		int smt_cpu = poc_find_idle_smt_sibling(base, bit,
			cpu_mask, poc_smt_sibling_mask(bit, sd_share));
		if (POC_CPU_VALID(smt_cpu))
			return smt_cpu;
	}
	return -1;
}

#endif /* CONFIG_SCHED_SMT */

/* Reserve a chosen idle CPU before another waker reads the shared bitmap. */
static void poc_commit_selection(int cpu, struct poc_domain *sd_share)
{
	int bit = cpu - sd_share->poc_cpu_base;

	if ((unsigned int)bit < 64)
		atomic64_or(BIT_ULL(bit), &sd_share->poc_busy_mask);
}

/*
 * POC_IDLE_CORE  - Test whether a CPU's core is fully idle.
 * POC_IDLE_SMT   - Find an idle CPU among @cpu and its SMT siblings.
 *
 * These assume core_mask, base, sd_share are in scope
 * (only used inside select_idle_cpu_poc).
 */
#define POC_IDLE_CORE(bit)	(core_mask & poc_smt_sibling_mask((bit), sd_share))
#define POC_IDLE_SMT(cpu)	poc_try_idle_smt(base, (cpu), cpu_mask, sd_share)

static int poc_selected(int cpu, enum poc_level level, struct poc_domain *sd_share)
{
	poc_count(level);
	poc_commit_selection(cpu, sd_share);
	return cpu;
}

/**************************************************************
 * Fast path dispatcher:
 */

/*
 * select_idle_cpu_poc - Fast idle CPU selector (atomic64 bitmap path)
 * @target: CPU chosen by wake_affine (Level 1 preferred CPU;
 *          search origin for L2/L3/L5/L6)
 * @prev: task's previous CPU (Level 4 cache locality preference)
 * @recent: task's recent_used_cpu (-1 if none; pre-filtered by caller)
 * @sd_share: per-LLC shared data (caller provides; never NULL)
 * @allowed: task's cpumask (p->cpus_ptr) for affinity filtering
 *
 * Two operating modes (sysctl kernel.sched_poc_smt_fallback):
 *
 *   smt_fallback=0 (default): POC handles all idle CPU
 *   selection itself, including SMT siblings.  Prioritizes
 *   prev's SMT sibling for cache locality.  With greedy_search=0,
 *   uses CFS's nr_idle_scan (SIS_UTIL) to gate Level 5/6 under
 *   overload.
 *
 *   smt_fallback=1: Bails out to CFS when has_idle_cores is
 *   false.  CFS handles SMT sibling selection via
 *   select_idle_smt(prev) and nr_idle_scan-limited
 *   select_idle_cpu().
 *
 * Selection levels (Level 1r, recent's idle core, and Level 1t, target's
 * idle core, are taken in select_idle_sibling() before POC is entered):
 *
 *   Level 0s:  Saturation check -- no idle CPUs → return -1
 *              (smt_fallback: also when has_idle_cores == false)
 *   Level 1s:  Target CPU idle in bitmap → return target (L1/TLB affinity;
 *              target_sticky=1, SMT only)
 *   Level 1p:  Prev's core is fully idle → return prev (prev != target)
 *   --- core_mask != 0: search idle-core bitmap ---
 *   Level 2:   Idle core in L2 cluster (CTZ)
 *   Level 3:   Idle core across LLC (RR PTSELECT)
 *   --- core_mask == 0: search idle-CPU bitmap ---
 *   Level 4p:  Prev's SMT sibling (cache locality)
 *   Level 4t:  Target's SMT sibling
 *   Level 4r:  Recent's SMT sibling (warm cache, always)
 *   [greedy_search=0: SIS_UTIL gate, nr_idle_scan == 0 → return -2]
 *   Level 5:   Idle CPU in L2 cluster (CTZ)
 *   Level 6:   Idle CPU across LLC (RR PTSELECT)
 *
 * Non-SMT: Level 1t → 1p → Level 2 → Level 3 (core = CPU).
 *
 * Returns: idle CPU number if found, -1 if not found (CFS may retry),
 *          -2 if SIS_UTIL overload with greedy_search=0 (GKI retries CFS)
 */

static __always_inline int select_idle_cpu_poc(int target, int prev,
				int recent,
				struct poc_domain *sd_share,
	const struct cpumask *allowed)
{
	int base = sd_share->poc_cpu_base;
	int rct_bit __maybe_unused = recent - base;
	int tgt_bit = target - base;
	int prv_bit = prev   - base;
#ifdef CONFIG_SCHED_SMT
	u64 core_mask __maybe_unused;
#endif
	u64 affinity;
	u64 cpu_mask;
	int level_offset = 0;

#ifdef CONFIG_SCHED_SMT
	/* SMT fallback: bail to CFS for SMT sibling selection */
	if (sched_smt_active() &&
			static_branch_unlikely(&sched_poc_smt_fallback) &&
			!READ_ONCE(sd_share->shared.has_idle_cores))
		return -1;
#endif

	prefetch(&sd_share->poc_busy_mask);
#ifdef CONFIG_SCHED_SMT
	if (sched_smt_active()) {
		if (!static_branch_likely(&sched_poc_smt_uniform)) {
			if (POC_CPU_IN_LLC(rct_bit))
				prefetch(&sd_share->poc_smt_mask[rct_bit]);
			prefetch(&sd_share->poc_smt_mask[tgt_bit]);
			if (POC_CPU_IN_LLC(prv_bit))
				prefetch(&sd_share->poc_smt_mask[prv_bit]);
		}
	}
#endif
	if (static_branch_likely(&sched_cluster_active))
		prefetch(&sd_share->poc_cluster_mask[tgt_bit]);

	affinity = poc_cpumask_to_u64(allowed, sd_share);
	cpu_mask = poc_idle_cpu_mask(affinity, sd_share);

	/* Level 0s: Saturation — no idle CPU */
	if (!cpu_mask)
		return -1;

#ifdef CONFIG_SCHED_SMT
	if (sched_smt_active()) {
		core_mask = poc_idle_core_mask(cpu_mask, sd_share);

		/* Level 1s: target CPU sticky — L1/TLB affinity shortcut */
		if (static_branch_unlikely(&sched_poc_target_sticky) && POC_IDLE_CPU(tgt_bit))
			return poc_selected(target, POC_LV1S, sd_share);

		if (core_mask) {
			/*
			 * Idle core path.  An idle recent or target core was
			 * already taken in select_idle_sibling() (Level 1r/1t).
			 */

			/* Level 1p: prev's core is idle (task's L1/L2 warm) */
			if (prev != target && POC_CPU_IN_LLC(prv_bit) && POC_IDLE_CORE(prv_bit))
				return poc_selected(prev, POC_LV1P, sd_share);

			cpu_mask = core_mask;
		} else {
			int cpu;

			/*
			 * No-idle-core path: P → T → R order.
			 * Prioritize task's own cache (prev, recent) over
			 * waker locality (target and its sibling). This port
			 * selects only idle CPUs and does not predict WF_SYNC handoffs.
			 */

			/* Level 4p: prev's SMT sibling (cache locality) */
			if (prev != target && POC_CPU_IN_LLC(prv_bit)) {
				cpu = POC_IDLE_SMT(prev);
				if (cpu >= 0)
					return poc_selected(cpu, POC_LV4P, sd_share);
			}

			/* Level 4t: target's SMT sibling */
			cpu = POC_IDLE_SMT(target);
			if (cpu >= 0)
				return poc_selected(cpu, POC_LV4T, sd_share);

			/* Level 4r: recent's SMT sibling (warm cache) */
			if (POC_CPU_IN_LLC(rct_bit)) {
				cpu = POC_IDLE_SMT(recent);
				if (cpu >= 0)
					return poc_selected(cpu, POC_LV4R, sd_share);
			}

			/* SIS_UTIL overload gate for Level 5/6 (greedy_search=0) */
			if (!static_branch_likely(&sched_poc_greedy_search) &&
			    sched_feat(SIS_UTIL) && !READ_ONCE(sd_share->shared.nr_idle_scan))
				return -2;

			level_offset = POC_SMT_LEVEL_OFFSET;
		}
	} else
#endif
	{
		/* Level 1t: target CPU is idle → return (non-SMT) */
		if (POC_IDLE_CPU(tgt_bit))
			return poc_selected(target, POC_LV1T, sd_share);
		/* Level 1p: prev CPU is idle (non-SMT) */
		if (prev != target && POC_CPU_IN_LLC(prv_bit) && POC_IDLE_CPU(prv_bit))
			return poc_selected(prev, POC_LV1P, sd_share);
	}

	if (static_branch_likely(&sched_poc_packed)) {
		/*
		 * Level 2+3 / 5+6: packed priority search (≤32 CPUs/LLC)
		 *
		 * Packs cluster candidates (high priority) into lower 32 bits
		 * and all LLC candidates (low priority) into upper 32 bits.
		 * A single TZCNT resolves the highest-priority idle CPU.
		 * Level discrimination: (raw >> 5) yields 0 (cluster) or 1 (LLC).
		 *
		 * rr_improved=ON: rotation amount via golden-ratio scramble.
		 * rr_improved=OFF: rotation amount is (counter & 31).
		 */
		u32 cluster = sd_share->poc_cluster_valid ?
			      sd_share->poc_cluster_mask[tgt_bit] : 0;
		u32 counter = __this_cpu_inc_return(poc_rr_counter);
		int level;
		int bit = poc_pick_packed(cpu_mask, cluster, counter,
			static_branch_likely(&sched_poc_rr_improved), &level);

		return poc_selected(base + bit, POC_LV2 + level + level_offset, sd_share);
	}
	/* Level 2/5: idle core/cpu in target's L2 cluster */
	if (static_branch_likely(&sched_cluster_active)
			&& sd_share->poc_cluster_valid) {
		int cpu = poc_cluster_search(
			base, tgt_bit, sd_share, cpu_mask);
		if (POC_CPU_VALID(cpu))
			return poc_selected(cpu, POC_LV2 + level_offset, sd_share);
	}

	/* Level 3/6: idle core/cpu across LLC via RR */
	{
		unsigned int counter = __this_cpu_inc_return(poc_rr_counter);
		int rr_cpu = poc_select_rr(base, cpu_mask, counter);

		return poc_selected(rr_cpu, POC_LV3 + level_offset, sd_share);
	}
}

/* Metadata is initialized before sd_llc_shared publishes this allocation. */
#ifdef CONFIG_SCHED_SMT
static void poc_init_smt(struct poc_domain *pd, const struct cpumask *span)
{
	bool uniform = true, consecutive = true;
	int cpu, stride = -1;
	u64 primary = 0;

	for_each_cpu(cpu, span) {
		int bit = cpu - pd->poc_cpu_base;
		int sibling, lo, hi;
		u64 mask = 0;

		for_each_cpu(sibling, cpu_smt_mask(cpu)) {
			int sib_bit = sibling - pd->poc_cpu_base;

			if ((unsigned int)sib_bit < 64)
				mask |= BIT_ULL(sib_bit);
		}
		pd->poc_smt_mask[bit] = mask;
		if (hweight64(mask) != 2) {
			uniform = false;
			consecutive = false;
			continue;
		}
		lo = poc_ctz64(mask);
		hi = fls64(mask) - 1;
		primary |= BIT_ULL(lo);
		if ((lo & 1) || mask != (3ULL << lo))
			consecutive = false;
		if (stride < 0)
			stride = hi - lo;
		else if (stride != hi - lo)
			uniform = false;
	}
	if (!consecutive)
		static_branch_disable_cpuslocked(&sched_poc_smt_consecutive);
	if (uniform && stride > 0) {
		pd->poc_smt_shift = stride;
		pd->poc_primary_mask = primary;
	} else {
		static_branch_disable_cpuslocked(&sched_poc_smt_consecutive);
		static_branch_disable_cpuslocked(&sched_poc_smt_uniform);
	}
}
#endif

#ifdef CONFIG_SCHED_CLUSTER
static void poc_init_clusters(struct poc_domain *pd, const struct cpumask *span)
{
	int base = pd->poc_cpu_base;
	int size = cpumask_weight(cpu_clustergroup_mask(base));
	int cpu;

	if (size <= cpumask_weight(cpu_smt_mask(base)) || !is_power_of_2(size))
		return;
	for_each_cpu(cpu, span) {
		const struct cpumask *cluster = cpu_clustergroup_mask(cpu);
		int first = cpumask_first(cluster);
		int member;
		u64 mask = 0;

		if (cpumask_weight(cluster) != size || ((first - base) & (size - 1)))
			return;
		for_each_cpu(member, cluster) {
			int bit = member - base;

			if (member != cpu && (unsigned int)bit < 64)
				mask |= BIT_ULL(bit);
		}
		pd->poc_cluster_mask[cpu - base] = mask & pd->poc_llc_members;
	}
	pd->poc_cluster_valid = true;
}
#endif

void poc_sd_shared_init(struct sched_domain *sd, int sd_id)
{
	const struct cpumask *span = sched_domain_span(sd);
	struct poc_domain *pd = poc_shared(sd->shared);
	int range = cpumask_last(span) - sd_id + 1;
	u64 members = 0, busy = 0;
	int cpu;

	pd->poc_cpu_base = sd_id;
	pd->poc_fast_eligible = range > 0 && range <= 64;
	if (range > 32)
		static_branch_disable_cpuslocked(&sched_poc_packed);
	if (!pd->poc_fast_eligible)
		return;
	for_each_cpu(cpu, span) {
		int bit = cpu - sd_id;

		members |= BIT_ULL(bit);
		if (!available_idle_cpu(cpu))
			busy |= BIT_ULL(bit);
	}
	pd->poc_llc_members = members;
	atomic64_set(&pd->poc_busy_mask, busy);
#ifdef CONFIG_SCHED_SMT
	poc_init_smt(pd, span);
#endif
#ifdef CONFIG_SCHED_CLUSTER
	poc_init_clusters(pd, span);
#endif
}

/* The existing select_idle_sibling() remains the complete fallback. */
static bool poc_is_idle_core(int cpu)
{
	int sibling;

	if (!available_idle_cpu(cpu))
		return false;
#ifdef CONFIG_SCHED_SMT
	if (sched_smt_active()) {
		for_each_cpu(sibling, cpu_smt_mask(cpu))
			if (!available_idle_cpu(sibling))
				return false;
	}
#else
	(void)sibling;
#endif
	return true;
}

static bool poc_candidate_allowed(struct task_struct *p, int cpu)
{
	return (unsigned int)cpu < nr_cpu_ids && cpu_active(cpu) &&
	       cpumask_test_cpu(cpu, p->cpus_ptr);
}

static bool poc_snapshot_idle(struct poc_domain *pd, u64 mask, int cpu)
{
	unsigned int bit = cpu - pd->poc_cpu_base;

	return bit < 64 && (mask & BIT_ULL(bit));
}

static int poc_select_wake_cpu(struct task_struct *p, int prev, int target)
{
	struct poc_domain *sd_share;
	int recent = p->recent_used_cpu;
	u64 idle_mask;
	int cpu;

	if (!static_branch_unlikely(&poc_selector_active) ||
	    sched_asym_cpucap_active())
		return select_idle_sibling(p, prev, target);
	sd_share = poc_shared(rcu_dereference(per_cpu(sd_llc_shared, target)));
	if (!sd_share || !sd_share->poc_fast_eligible)
		goto fallback;

	idle_mask = poc_idle_cpu_mask(poc_cpumask_to_u64(p->cpus_ptr, sd_share), sd_share);
	/* Idle prev/recent cores precede target; affinity and online state apply. */
	if (poc_candidate_allowed(p, prev) && cpus_share_cache(prev, target) &&
	    poc_snapshot_idle(sd_share, idle_mask, prev) &&
	    poc_is_idle_core(prev)) {
		cpu = prev;
		poc_count(POC_LV1P);
		goto commit;
	}
	if (poc_candidate_allowed(p, recent) && cpus_share_cache(recent, target) &&
	    poc_snapshot_idle(sd_share, idle_mask, recent) &&
	    poc_is_idle_core(recent)) {
		cpu = recent;
		poc_count(POC_LV1R);
		goto commit;
	}
	if (poc_candidate_allowed(p, target) &&
	    poc_snapshot_idle(sd_share, idle_mask, target) &&
	    poc_is_idle_core(target)) {
		cpu = target;
		poc_count(POC_LV1T);
		goto commit;
	}
	if (!poc_candidate_allowed(p, recent) || !cpus_share_cache(recent, target))
		recent = -1;
	cpu = select_idle_cpu_poc(target, prev, recent, sd_share, p->cpus_ptr);
	/* The cache is a hint: recheck current affinity, hotplug and idle state. */
	if (poc_candidate_allowed(p, cpu) && available_idle_cpu(cpu)) {
		p->recent_used_cpu = prev;
		return cpu;
	}
	/* A stale hint or saturation must retain the standard scheduler search. */
fallback:
	poc_count(POC_FALLBACK);
	cpu = select_idle_sibling(p, prev, target);
	if (sd_share && sd_share->poc_fast_eligible && cpu == target &&
	    prev != target && poc_candidate_allowed(p, prev) &&
	    rt_task(READ_ONCE(cpu_rq(target)->curr)) &&
	    !rt_task(READ_ONCE(cpu_rq(prev)->curr)))
		return prev;
	return cpu;
commit:
	poc_commit_selection(cpu, sd_share);
	p->recent_used_cpu = prev;
	return cpu;
}

/* Control paths hold cpus_read_lock followed by poc_control_lock. */
static void poc_resync_idle_state(void)
{
	int cpu;

	for_each_online_cpu(cpu)
		__set_cpu_idle_state_poc(cpu, available_idle_cpu(cpu));
}

static void poc_reevaluate_active(void)
{
	bool want = sched_poc_selector && !poc_scx_active;

	if (want == static_branch_unlikely(&poc_selector_active))
		return;
	if (want) {
		static_branch_enable_cpuslocked(&poc_selector_active);
		poc_resync_idle_state();
	} else {
		static_branch_disable_cpuslocked(&poc_selector_active);
	}
}

void poc_notify_scx(bool active)
{
	cpus_read_lock();
	mutex_lock(&poc_control_lock);
	poc_scx_active = active;
	poc_reevaluate_active();
	mutex_unlock(&poc_control_lock);
	cpus_read_unlock();
}

#ifdef CONFIG_SYSCTL
static int poc_selector_sysctl(const struct ctl_table *table, int write,
			       void *buffer, size_t *lenp, loff_t *ppos)
{
	unsigned int val = READ_ONCE(sched_poc_selector);
	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE,
	};
	int ret = proc_douintvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		cpus_read_lock();
		mutex_lock(&poc_control_lock);
		WRITE_ONCE(sched_poc_selector, !!val);
		poc_reevaluate_active();
		mutex_unlock(&poc_control_lock);
		cpus_read_unlock();
	}
	return ret;
}

static int poc_key_sysctl(const struct ctl_table *table, int write,
			  void *buffer, size_t *lenp, loff_t *ppos)
{
	struct static_key *key = table->data;
	unsigned int val = static_key_enabled(key);
	struct ctl_table tmp = {
		.data = &val,
		.maxlen = sizeof(val),
		.extra1 = SYSCTL_ZERO,
		.extra2 = SYSCTL_ONE,
	};
	int ret = proc_douintvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		cpus_read_lock();
		mutex_lock(&poc_control_lock);
		if (val)
			static_key_enable_cpuslocked(key);
		else
			static_key_disable_cpuslocked(key);
		mutex_unlock(&poc_control_lock);
		cpus_read_unlock();
	}
	return ret;
}

#define POC_SYSCTL(name, setting) { \
	.procname = "sched_poc_" name, \
	.data = &(setting).key, \
	.maxlen = sizeof(unsigned int), \
	.mode = 0644, \
	.proc_handler = poc_key_sysctl, \
}

static struct ctl_table poc_sysctls[] = {
	{
		.procname = "sched_poc_selector",
		.maxlen = sizeof(unsigned int),
		.mode = 0644,
		.proc_handler = poc_selector_sysctl,
	},
	POC_SYSCTL("smt_fallback", sched_poc_smt_fallback),
	POC_SYSCTL("rr_improved", sched_poc_rr_improved),
	POC_SYSCTL("target_sticky", sched_poc_target_sticky),
	POC_SYSCTL("greedy_search", sched_poc_greedy_search),
	POC_SYSCTL("count", sched_poc_count_enabled),
};
#endif

static int __init sched_poc_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		per_cpu(poc_rr_counter, cpu) = cpu;
#ifdef CONFIG_SYSCTL
	register_sysctl_init("kernel", poc_sysctls);
#endif
	cpus_read_lock();
	mutex_lock(&poc_control_lock);
	poc_reevaluate_active();
	mutex_unlock(&poc_control_lock);
	cpus_read_unlock();
	pr_info("POC Selector %s (private GKI state, atomic bitmap)\n",
		SCHED_POC_SELECTOR_VERSION);
	return 0;
}
late_initcall(sched_poc_init);

/**************************************************************
 * Status: sysfs interface (always available)
 *
 * Exported at /sys/kernel/poc_selector/status/ for runtime status queries.
 * Reports whether POC is actually active (combining all conditions).
 */

#ifdef CONFIG_SYSFS

/* Root kobject shared with debug section */
static struct kobject *kobj_poc_root;

static bool poc_check_all_llc_eligible(void)
{
	bool found = false, eligible = true;
	int cpu;

	cpus_read_lock();
	rcu_read_lock();
	for_each_online_cpu(cpu) {
		struct poc_domain *pd;

		pd = poc_shared(rcu_dereference(per_cpu(sd_llc_shared, cpu)));
		if (!pd || !pd->poc_fast_eligible) {
			eligible = false;
			break;
		}
		found = true;
	}
	rcu_read_unlock();
	cpus_read_unlock();
	return found && eligible;
}

static ssize_t active_show(struct kobject *kobj,
			   struct kobj_attribute *attr, char *buf)
{
	bool active = static_branch_unlikely(&poc_selector_active) &&
		      !sched_asym_cpucap_active() &&
		      poc_check_all_llc_eligible();
	return sysfs_emit(buf, "%d\n", active ? 1 : 0);
}

static ssize_t symmetric_cpucap_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", sched_asym_cpucap_active() ? 0 : 1);
}

static ssize_t all_llc_eligible_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", poc_check_all_llc_eligible() ? 1 : 0);
}

static ssize_t version_show(struct kobject *kobj,
			    struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", SCHED_POC_SELECTOR_VERSION);
}

static struct kobj_attribute poc_status_active_attr = __ATTR_RO(active);
static struct kobj_attribute poc_status_asym_attr = __ATTR_RO(symmetric_cpucap);
static struct kobj_attribute poc_status_eligible_attr = __ATTR_RO(all_llc_eligible);
static struct kobj_attribute poc_status_version_attr = __ATTR_RO(version);

static struct attribute *poc_status_attrs[] = {
	&poc_status_active_attr.attr,
	&poc_status_asym_attr.attr,
	&poc_status_eligible_attr.attr,
	&poc_status_version_attr.attr,
	NULL,
};

static const struct attribute_group poc_status_group = {
	.name = "status",
	.attrs = poc_status_attrs,
};

/* --- hw_accel: expose which hardware acceleration is in use --- */

#define DEFINE_POC_HW_ATTR(fname, namestr) \
static ssize_t poc_hw_##fname##_show(struct kobject *kobj, \
		struct kobj_attribute *attr, char *buf) \
{ \
	return sysfs_emit(buf, "%s\n", namestr); \
} \
static struct kobj_attribute poc_hw_attr_##fname = { \
	.attr = { .name = #fname, .mode = 0444 }, \
	.show = poc_hw_##fname##_show, \
}

DEFINE_POC_HW_ATTR(ctz, POC_CTZ64_NAME);
DEFINE_POC_HW_ATTR(ptselect, POC_PTSELECT_NAME);

/* popcnt: x86 uses runtime alternatives, detect via boot_cpu_has */
static ssize_t poc_hw_popcnt_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
#if defined(__x86_64__)
	return sysfs_emit(buf, "%s\n",
		boot_cpu_has(X86_FEATURE_POPCNT) ? "HW (POPCNT)" : "SW");
#elif defined(__aarch64__)
	return sysfs_emit(buf, "SW (hweight64)\n");
#elif defined(__riscv) && defined(__riscv_zbb)
	return sysfs_emit(buf, "HW (cpop)\n");
#else
	return sysfs_emit(buf, "SW\n");
#endif
}

static struct kobj_attribute poc_hw_attr_popcnt = {
	.attr = { .name = "popcnt", .mode = 0444 },
	.show = poc_hw_popcnt_show,
};

static struct attribute *poc_hw_attrs[] = {
	&poc_hw_attr_popcnt.attr,
	&poc_hw_attr_ctz.attr,
	&poc_hw_attr_ptselect.attr,
	NULL,
};

static const struct attribute_group poc_hw_group = {
	.name = "hw_accel",
	.attrs = poc_hw_attrs,
};

/* --- count: per-level hit counters (sysctl kernel.sched_poc_count) --- */

static unsigned long poc_sum_level(enum poc_level lvl)
{
	unsigned long sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += READ_ONCE(per_cpu(poc_debug_cnt[lvl], cpu));
	return sum;
}

#define DEFINE_POC_COUNT_ATTR(fname, level)				\
static ssize_t poc_count_##fname##_show(struct kobject *kobj,	\
		struct kobj_attribute *attr, char *buf)			\
{									\
	return sysfs_emit(buf, "%lu\n", poc_sum_level(level));		\
}									\
static struct kobj_attribute poc_count_##fname##_attr = {		\
	.attr = { .name = #fname, .mode = 0444 },			\
	.show = poc_count_##fname##_show,				\
}

DEFINE_POC_COUNT_ATTR(l1s, POC_LV1S);
DEFINE_POC_COUNT_ATTR(l1t, POC_LV1T);
DEFINE_POC_COUNT_ATTR(l1p, POC_LV1P);
DEFINE_POC_COUNT_ATTR(l1r, POC_LV1R);
DEFINE_POC_COUNT_ATTR(l2, POC_LV2);
DEFINE_POC_COUNT_ATTR(l3, POC_LV3);
DEFINE_POC_COUNT_ATTR(l4p, POC_LV4P);
DEFINE_POC_COUNT_ATTR(l4r, POC_LV4R);
DEFINE_POC_COUNT_ATTR(l4t, POC_LV4T);
DEFINE_POC_COUNT_ATTR(l5, POC_LV5);
DEFINE_POC_COUNT_ATTR(l6, POC_LV6);
DEFINE_POC_COUNT_ATTR(fallback, POC_FALLBACK);

static ssize_t poc_count_reset_store(struct kobject *kobj,
		struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	int cpu, level;
	unsigned int reset;

	if (kstrtouint(buf, 0, &reset) || reset != 1)
		return -EINVAL;
	for_each_possible_cpu(cpu)
		for (level = 0; level < POC_NR_LEVELS; level++)
			WRITE_ONCE(per_cpu(poc_debug_cnt[level], cpu), 0);
	return count;
}

static struct kobj_attribute poc_count_reset_attr = {
	.attr = { .name = "reset", .mode = 0200 },
	.store = poc_count_reset_store,
};

static struct attribute *poc_count_attrs[] = {
	&poc_count_l1s_attr.attr,
	&poc_count_l1t_attr.attr,
	&poc_count_l1p_attr.attr,
	&poc_count_l1r_attr.attr,
	&poc_count_l2_attr.attr,
	&poc_count_l3_attr.attr,
	&poc_count_l4p_attr.attr,
	&poc_count_l4r_attr.attr,
	&poc_count_l4t_attr.attr,
	&poc_count_l5_attr.attr,
	&poc_count_l6_attr.attr,
	&poc_count_fallback_attr.attr,
	&poc_count_reset_attr.attr,
	NULL,
};

static const struct attribute_group poc_count_group = {
	.name = "count",
	.attrs = poc_count_attrs,
};

static int __init sched_poc_status_init(void)
{
	int ret;

	kobj_poc_root = kobject_create_and_add("poc_selector", kernel_kobj);
	if (!kobj_poc_root)
		return -ENOMEM;

	ret = sysfs_create_group(kobj_poc_root, &poc_status_group);
	if (ret)
		goto err_status;

	ret = sysfs_create_group(kobj_poc_root, &poc_hw_group);
	if (ret)
		goto err_hw;

	ret = sysfs_create_group(kobj_poc_root, &poc_count_group);
	if (ret)
		goto err_selected;

	return 0;

err_selected:
	sysfs_remove_group(kobj_poc_root, &poc_hw_group);
err_hw:
	sysfs_remove_group(kobj_poc_root, &poc_status_group);
err_status:
	kobject_put(kobj_poc_root);
	kobj_poc_root = NULL;
	return ret;
}
late_initcall(sched_poc_status_init);

#endif /* CONFIG_SYSFS */


#endif /* CONFIG_SCHED_POC_SELECTOR */
