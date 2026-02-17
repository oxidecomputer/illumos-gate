/*
 * CDDL HEADER START
 *
 * The contents of this file are subject to the terms of the
 * Common Development and Distribution License (the "License").
 * You may not use this file except in compliance with the License.
 *
 * You can obtain a copy of the license at usr/src/OPENSOLARIS.LICENSE
 * or http://www.opensolaris.org/os/licensing.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 *
 * When distributing Covered Code, include this CDDL HEADER in each
 * file and include the License file at usr/src/OPENSOLARIS.LICENSE.
 * If applicable, add the following below this CDDL HEADER, with the
 * fields enclosed by brackets "[]" replaced with your own identifying
 * information: Portions Copyright [yyyy] [name of copyright owner]
 *
 * CDDL HEADER END
 */
/*
 * Copyright (c) 2008, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2018 Joyent, Inc.
 * Copyright 2020 RackTop Systems.
 * Copyright 2026 Oxide Computer Company
 */

#include <sys/types.h>
#include <sys/callb.h>
#include <sys/cpupart.h>
#include <sys/pool.h>
#include <sys/pool_pset.h>
#include <sys/sdt.h>
#include <sys/strsubr.h>
#include <sys/strsun.h>
#include <sys/vlan.h>
#include <inet/ipsec_impl.h>
#include <inet/ip_impl.h>
#include <inet/sadb.h>
#include <inet/ipsecesp.h>
#include <inet/ipsecah.h>

#include <sys/mac_impl.h>
#include <sys/mac_client_impl.h>
#include <sys/mac_client_priv.h>
#include <sys/mac_soft_ring.h>
#include <sys/mac_flow_impl.h>
#include <sys/mac_stat.h>

static void mac_srs_soft_rings_signal(mac_soft_ring_set_t *,
    const mac_soft_ring_state_t);
static void mac_srs_update_fanout_list(mac_soft_ring_set_t *);
static void mac_srs_poll_unbind(mac_soft_ring_set_t *);
static void mac_srs_worker_unbind(mac_soft_ring_set_t *);
static void mac_srs_soft_rings_quiesce(mac_soft_ring_set_t *,
    const mac_soft_ring_state_t);
static void mac_soft_ring_signal_client(mac_soft_ring_t *,
    const mac_soft_ring_set_state_t);

static void mac_tx_srs_setup(mac_client_impl_t *, flow_entry_t *);

static int mac_srs_cpu_setup(cpu_setup_t, int, void *);
static void mac_srs_worker_bind(mac_soft_ring_set_t *, processorid_t);
static void mac_srs_poll_bind(mac_soft_ring_set_t *, processorid_t);
static void mac_srs_threads_unbind(mac_soft_ring_set_t *);
static void mac_srs_add_glist(mac_soft_ring_set_t *);
static void mac_srs_remove_glist(mac_soft_ring_set_t *);
static void mac_srs_fanout_list_free(mac_soft_ring_set_t *);
static void mac_soft_ring_remove(mac_soft_ring_set_t *, mac_soft_ring_t *);
static void mac_srs_notify_add(mac_soft_ring_set_t *, uint16_t);
static void mac_srs_notify_rebind(mac_soft_ring_set_t *);

static int mac_compute_soft_ring_count(flow_entry_t *, int, int);
static void mac_walk_srs_and_bind(int);
static void mac_walk_srs_and_unbind(int);

static int mac_flow_baked_tree_create(const flow_tree_node_t *,
    mac_soft_ring_set_t *);
static void mac_flow_baked_tree_destroy(flow_tree_baked_t *);

enum mac_srs_create_type {
	SCT_RX,
	SCT_TX,
	SCT_LOGICAL,
};

struct mac_srs_create_params {
	enum mac_srs_create_type	msc_ty;
	union {
		struct {
			mac_ring_t *ring;
		} msc_rx;
		struct {
			mac_soft_ring_set_t *head_srs;
			mac_bw_ctl_t **bw_list;
			size_t bw_list_len;
			flow_entry_t *act_as;
			mac_soft_ring_set_t *give_to;
		} msc_logical;
	};
};

static mac_soft_ring_set_t *mac_srs_create(mac_client_impl_t *, flow_entry_t *,
    const mac_soft_ring_set_type_t, const struct mac_srs_create_params *);

extern boolean_t mac_latency_optimize;

static kmem_cache_t *mac_srs_cache;
kmem_cache_t *mac_soft_ring_cache;

/*
 * The duration in msec we wait before signalling the soft ring
 * worker thread in case packets get queued.
 */
uint32_t mac_soft_ring_worker_wait = 0;

/*
 * A global tunable for turning polling on/off. By default, dynamic
 * polling is always on and is always very beneficial. It should be
 * turned off with absolute care and for the rare workload (very
 * low latency sensitive traffic).
 */
boolean_t mac_poll_enable = B_TRUE;

/*
 * Need to set mac_soft_ring_max_q_cnt based on bandwidth and perhaps latency.
 * Large values could end up in consuming lot of system memory and cause
 * system hang.
 */
uint32_t mac_soft_ring_max_q_cnt = 1024;
uint32_t mac_soft_ring_min_q_cnt = 256;
uint32_t mac_soft_ring_poll_thres = 16;

boolean_t mac_tx_serialize = B_FALSE;

/*
 * mac_tx_srs_hiwat is the queue depth threshold at which callers of
 * mac_tx() will be notified of flow control condition.
 *
 * TCP does not honour flow control condition sent up by mac_tx().
 * Thus provision is made for TCP to allow more packets to be queued
 * in SRS upto a maximum of mac_tx_srs_max_q_cnt.
 *
 * Note that mac_tx_srs_hiwat is always be lesser than
 * mac_tx_srs_max_q_cnt.
 */
uint32_t mac_tx_srs_max_q_cnt = 100000;
uint32_t mac_tx_srs_hiwat = 1000;

/*
 * mac_rx_soft_ring_count, mac_soft_ring_10gig_count:
 *
 * Global tunables that determines the number of soft rings to be used for
 * fanning out incoming traffic on a link. These count will be used only
 * when no explicit set of CPUs was assigned to the data-links.
 *
 * mac_rx_soft_ring_count tunable will come into effect only if
 * mac_soft_ring_enable is set. mac_soft_ring_enable is turned on by
 * default only for sun4v platforms.
 *
 * mac_rx_soft_ring_10gig_count will come into effect if you are running on a
 * 10Gbps link and is not dependent upon mac_soft_ring_enable.
 *
 * The number of soft rings for fanout for a link or a flow is determined
 * by mac_compute_soft_ring_count() routine. This routine will take into
 * account mac_soft_ring_enable, mac_rx_soft_ring_count and
 * mac_rx_soft_ring_10gig_count to determine the soft ring count for a link.
 *
 * If a bandwidth is specified, the determination of the number of soft
 * rings is based on specified bandwidth, CPU speed and number of CPUs in
 * the system.
 */
uint_t mac_rx_soft_ring_count = 8;
uint_t mac_rx_soft_ring_10gig_count = 8;

/*
 * Every Tx and Rx mac_soft_ring_set_t (mac_srs) created gets added
 * to mac_srs_g_list and mac_srs_g_lock protects mac_srs_g_list. The
 * list is used to walk the list of all MAC threads when a CPU is
 * coming online or going offline.
 */
static mac_soft_ring_set_t *mac_srs_g_list = NULL;
static krwlock_t mac_srs_g_lock;

/*
 * Whether the SRS threads should be bound, or not.
 */
boolean_t mac_srs_thread_bind = B_TRUE;

/*
 * Whether Rx/Tx interrupts should be re-targeted. Disabled by default.
 * dladm command would override this.
 */
boolean_t mac_tx_intr_retarget = B_FALSE;
boolean_t mac_rx_intr_retarget = B_FALSE;

/*
 * If cpu bindings are specified by user, then Tx SRS and its soft
 * rings should also be bound to the CPUs specified by user. The
 * CPUs for Tx bindings are at the end of the cpu list provided by
 * the user. If enough CPUs are not available (for Tx and Rx
 * SRSes), then the CPUs are shared by both Tx and Rx SRSes.
 */
#define	BIND_TX_SRS_AND_SOFT_RINGS(mac_tx_srs, mrp) {			\
	processorid_t cpuid;						\
	mac_soft_ring_t *softring;					\
	mac_cpus_t *srs_cpu;						\
									\
	srs_cpu = &mac_tx_srs->srs_cpu;					\
	cpuid = srs_cpu->mc_tx_fanout_cpus[0];				\
	mac_srs_worker_bind(mac_tx_srs, cpuid);				\
	if (MAC_TX_SOFT_RINGS(mac_tx_srs)) {				\
		for (uint16_t i = 0;					\
		    i < mac_tx_srs->srs_soft_ring_count; i++) {		\
			cpuid = srs_cpu->mc_tx_fanout_cpus[i];		\
			softring = mac_tx_srs->srs_soft_rings[i];	\
			if (cpuid != -1) {				\
				(void) mac_soft_ring_bind(softring,	\
				    cpuid);				\
			}						\
		}							\
	}								\
}

/*
 * Re-targeting is allowed only for exclusive group or for primary.
 */
#define	RETARGETABLE_CLIENT(group, mcip)				\
	((((group) != NULL) &&						\
	    ((group)->mrg_state == MAC_GROUP_STATE_RESERVED)) ||	\
	    mac_is_primary_client(mcip))

#define	MAC_RING_RETARGETABLE(ring)					\
	(((ring) != NULL) &&						\
	    ((ring)->mr_info.mri_intr.mi_ddi_handle != NULL) &&		\
	    !((ring)->mr_info.mri_intr.mi_ddi_shared))


/* INIT and FINI ROUTINES */

void
mac_soft_ring_init(void)
{
	mac_soft_ring_cache = kmem_cache_create("mac_soft_ring_cache",
	    sizeof (mac_soft_ring_t), 64, NULL, NULL, NULL, NULL, NULL, 0);

	mac_srs_cache = kmem_cache_create("mac_srs_cache",
	    sizeof (mac_soft_ring_set_t),
	    64, NULL, NULL, NULL, NULL, NULL, 0);

	rw_init(&mac_srs_g_lock, NULL, RW_DEFAULT, NULL);
	mutex_enter(&cpu_lock);
	register_cpu_setup_func(mac_srs_cpu_setup, NULL);
	mutex_exit(&cpu_lock);
}

void
mac_soft_ring_finish(void)
{
	mutex_enter(&cpu_lock);
	unregister_cpu_setup_func(mac_srs_cpu_setup, NULL);
	mutex_exit(&cpu_lock);
	rw_destroy(&mac_srs_g_lock);
	kmem_cache_destroy(mac_soft_ring_cache);
	kmem_cache_destroy(mac_srs_cache);
}

static void
mac_srs_soft_rings_free(mac_soft_ring_set_t *mac_srs)
{
	mac_soft_ring_t	*softring, *next, *head;

	/*
	 * Synchronize with mac_walk_srs_bind/unbind which are callbacks from
	 * DR. The callbacks from DR are called with cpu_lock held, and hence
	 * can't wait to grab the mac perimeter. The soft ring list is hence
	 * protected for read access by srs_lock. Changing the soft ring list
	 * needs the mac perimeter and the srs_lock.
	 */
	mutex_enter(&mac_srs->srs_lock);

	head = mac_srs->srs_soft_ring_head;
	mac_srs->srs_soft_ring_head = NULL;
	mac_srs->srs_soft_ring_tail = NULL;
	mac_srs->srs_soft_ring_count = 0;

	mutex_exit(&mac_srs->srs_lock);

	for (softring = head; softring != NULL; softring = next) {
		next = softring->s_ring_next;
		mac_soft_ring_free(softring);
	}
}

static void
mac_srs_add_glist(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(mac_srs->srs_next == NULL && mac_srs->srs_prev == NULL);
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));

	rw_enter(&mac_srs_g_lock, RW_WRITER);
	mutex_enter(&mac_srs->srs_lock);

	VERIFY3U((mac_srs->srs_state & SRS_IN_GLIST), ==, 0);

	if (mac_srs_g_list == NULL) {
		mac_srs_g_list = mac_srs;
	} else {
		mac_srs->srs_next = mac_srs_g_list;
		mac_srs_g_list->srs_prev = mac_srs;
		mac_srs->srs_prev = NULL;
		mac_srs_g_list = mac_srs;
	}
	mac_srs->srs_state |= SRS_IN_GLIST;

	mutex_exit(&mac_srs->srs_lock);
	rw_exit(&mac_srs_g_lock);
}

static void
mac_srs_remove_glist(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));

	rw_enter(&mac_srs_g_lock, RW_WRITER);
	mutex_enter(&mac_srs->srs_lock);

	VERIFY((mac_srs->srs_state & SRS_IN_GLIST) != 0);

	if (mac_srs == mac_srs_g_list) {
		mac_srs_g_list = mac_srs->srs_next;
		if (mac_srs_g_list != NULL)
			mac_srs_g_list->srs_prev = NULL;
	} else {
		mac_srs->srs_prev->srs_next = mac_srs->srs_next;
		if (mac_srs->srs_next != NULL)
			mac_srs->srs_next->srs_prev = mac_srs->srs_prev;
	}
	mac_srs->srs_state &= ~SRS_IN_GLIST;

	mac_srs->srs_prev = NULL;
	mac_srs->srs_next = NULL;

	mutex_exit(&mac_srs->srs_lock);
	rw_exit(&mac_srs_g_lock);
}

/* POLLING SETUP AND TEAR DOWN ROUTINES */

/*
 * Enable or disable poll capability of the SRS on the underlying Rx ring.
 *
 * There is a need to enable or disable the poll capability of an SRS over an
 * Rx ring depending on the number of mac clients sharing the ring and also
 * whether user flows are configured on it. However the poll state is actively
 * manipulated by the SRS worker and poll threads and uncoordinated changes by
 * yet another thread to the underlying capability can surprise them leading
 * to assert failures. Instead we quiesce the SRS, make the changes and then
 * restart the SRS.
 */
static void
mac_srs_poll_state_change(mac_soft_ring_set_t *mac_srs,
    boolean_t turn_off_poll_capab)
{
	boolean_t	need_restart = B_FALSE;
	mac_srs_rx_t	*srs_rx = &mac_srs->srs_rx;
	mac_ring_t	*ring = srs_rx->sr_ring;

	VERIFY(!mac_srs_is_logical(mac_srs));

	if (!SRS_QUIESCED(mac_srs)) {
		mac_rx_srs_quiesce(mac_srs, SRS_QUIESCE);
		need_restart = B_TRUE;
	}

	if ((ring != NULL) &&
	    (ring->mr_classify_type == MAC_HW_CLASSIFIER)) {
		if (turn_off_poll_capab)
			mac_srs->srs_state &= ~SRS_POLLING_CAPAB;
		else if (mac_poll_enable)
			mac_srs->srs_state |= SRS_POLLING_CAPAB;
	}

	if (need_restart)
		mac_rx_srs_restart(mac_srs);
}

/* CPU RECONFIGURATION AND FANOUT COMPUTATION ROUTINES */

/*
 * Return the next CPU to be used to bind a MAC kernel thread.
 * If a cpupart is specified, the cpu chosen must be from that
 * cpu partition.
 */
static processorid_t
mac_next_bind_cpu(cpupart_t *cpupart)
{
	static cpu_t		*cp = NULL;
	cpu_t			*cp_start;

	ASSERT(MUTEX_HELD(&cpu_lock));

	if (cp == NULL)
		cp = cpu_list;

	cp = cp->cpu_next_onln;
	cp_start = cp;

	do {
		if ((cpupart == NULL) || (cp->cpu_part == cpupart))
			return (cp->cpu_id);

	} while ((cp = cp->cpu_next_onln) != cp_start);

	return (-1);	/* No matching CPU found online */
}

/* ARGSUSED */
static int
mac_srs_cpu_setup(cpu_setup_t what, int id, void *arg)
{
	ASSERT(MUTEX_HELD(&cpu_lock));
	switch (what) {
	case CPU_CONFIG:
	case CPU_ON:
	case CPU_CPUPART_IN:
		mac_walk_srs_and_bind(id);
		break;

	case CPU_UNCONFIG:
	case CPU_OFF:
	case CPU_CPUPART_OUT:
		mac_walk_srs_and_unbind(id);
		break;

	default:
		break;
	}
	return (0);
}

/*
 * mac_compute_soft_ring_count():
 *
 * This routine computes the number of soft rings needed to handle incoming
 * load given a flow_entry.
 *
 * The routine does the following:
 * 1) soft rings will be created if mac_soft_ring_enable is set.
 * 2) If the underlying link is a 10Gbps link, then soft rings will be
 * created even if mac_soft_ring_enable is not set. The number of soft
 * rings, so created,  will equal mac_rx_soft_ring_10gig_count.
 * 3) On a sun4v platform (i.e., mac_soft_ring_enable is set), 2 times the
 * mac_rx_soft_ring_10gig_count number of soft rings will be created for a
 * 10Gbps link.
 *
 * If a bandwidth limit is specified, the number that gets computed is
 * dependent upon CPU speed, the number of Rx rings configured, and
 * the bandwidth limit.
 * If more Rx rings are available, less number of soft rings is needed.
 *
 * mac_use_bw_heuristic is another "hidden" variable that can be used to
 * override the default use of soft ring count computation. Depending upon
 * the usefulness of it, mac_use_bw_heuristic can later be made into a
 * data-link property or removed altogether.
 *
 * TODO: Cleanup and tighten some of the assumptions.
 */
boolean_t mac_check_overlay = B_TRUE;
boolean_t mac_use_bw_heuristic = B_TRUE;
static int
mac_compute_soft_ring_count(flow_entry_t *flent, int rx_srs_cnt, int maxcpus)
{
	uint64_t cpu_speed, bw = 0;
	int srings = 0;
	boolean_t bw_enabled = B_FALSE;
	mac_client_impl_t *mcip = flent->fe_mcip;

	ASSERT(!(flent->fe_type & FLOW_SUBFLOW));
	if (flent->fe_resource_props.mrp_mask & MRP_MAXBW &&
	    mac_use_bw_heuristic) {
		/* bandwidth enabled */
		bw_enabled = B_TRUE;
		bw = flent->fe_resource_props.mrp_maxbw;
	}
	if (!bw_enabled) {
		/* No bandwidth enabled */
		if (mac_soft_ring_enable)
			srings = mac_rx_soft_ring_count;

		/* Is this a 10Gig link? */
		flent->fe_nic_speed = mac_client_stat_get(
		    (mac_client_handle_t)flent->fe_mcip, MAC_STAT_IFSPEED);
		/* convert to Mbps */
		if (((flent->fe_nic_speed)/1000000) > 1000 &&
		    mac_rx_soft_ring_10gig_count > 0) {
			/* This is a 10Gig link */
			srings = mac_rx_soft_ring_10gig_count;
			/*
			 * Use 2 times mac_rx_soft_ring_10gig_count for
			 * sun4v systems.
			 */
			if (mac_soft_ring_enable)
				srings = srings * 2;
		} else if (mac_check_overlay) {
			/* Is this an overlay device? */
			mac_handle_t mh = (mac_handle_t)mcip->mci_mip;
			if (mac_is_overlay(mh)) {
				srings = mac_rx_soft_ring_10gig_count;
			}
		}


	} else {
		/*
		 * Soft ring computation using CPU speed and specified
		 * bandwidth limit.
		 */
		/* Assumption: all CPUs have the same frequency */
		cpu_speed = (uint64_t)CPU->cpu_type_info.pi_clock;

		/* cpu_speed is in MHz; make bw in units of Mbps.  */
		bw = bw/1000000;

		if (bw >= 1000) {
			/*
			 * bw is greater than or equal to 1Gbps.
			 * The number of soft rings required is a function
			 * of bandwidth and CPU speed. To keep this simple,
			 * let's use this rule: 1GHz CPU can handle 1Gbps.
			 * If bw is less than 1 Gbps, then there is no need
			 * for soft rings. Assumption is that CPU speeds
			 * (on modern systems) are at least 1GHz.
			 */
			srings = bw/cpu_speed;
			if (srings <= 1 && mac_soft_ring_enable) {
				/*
				 * Give at least 2 soft rings
				 * for sun4v systems
				 */
				srings = 2;
			}
		}
	}
	/*
	 * If the flent has multiple Rx SRSs, then each SRS need not
	 * have that many soft rings on top of it. The number of
	 * soft rings for each Rx SRS is found by dividing srings by
	 * rx_srs_cnt.
	 */
	if (rx_srs_cnt > 1) {
		int remainder;

		remainder = srings%rx_srs_cnt;
		srings = srings/rx_srs_cnt;
		if (remainder != 0)
			srings++;
		/*
		 * Fanning out to 1 soft ring is not very useful.
		 * Set it as well to 0 and mac_srs_fanout_init()
		 * will take care of creating a single soft ring
		 * for proto fanout.
		 */
		if (srings == 1)
			srings = 0;
	}
	/* Do some more massaging */
	srings = min(srings, maxcpus);
	srings = min(srings, MAX_SR_FANOUT);
	return (srings);
}

/*
 * mac_tx_cpu_init:
 * set up CPUs for Tx interrupt re-targeting and Tx worker
 * thread binding
 */
static void
mac_tx_cpu_init(flow_entry_t *flent, mac_resource_props_t *mrp,
    cpupart_t *cpupart)
{
	mac_soft_ring_set_t *tx_srs = flent->fe_tx_srs;
	mac_srs_tx_t *srs_tx = &tx_srs->srs_tx;
	mac_cpus_t *srs_cpu = &tx_srs->srs_cpu;
	boolean_t retargetable_client = B_FALSE;

	if (RETARGETABLE_CLIENT((mac_group_t *)flent->fe_tx_ring_group,
	    flent->fe_mcip)) {
		retargetable_client = B_TRUE;
	}

	if (MAC_TX_SOFT_RINGS(tx_srs)) {
		int j = (mrp != NULL) ? mrp->mrp_ncpus - 1 : -1;
		for (uint16_t i = 0; i < tx_srs->srs_soft_ring_count; i++) {
			processorid_t worker_cpuid;
			if (mrp != NULL) {
				if (j < 0)
					j = mrp->mrp_ncpus - 1;
				worker_cpuid = mrp->mrp_cpu[j];
			} else {
				/*
				 * Bind interrupt to the next CPU available
				 * and leave the worker unbound.
				 */
				worker_cpuid = -1;
			}
			mac_soft_ring_t *sringp = tx_srs->srs_soft_rings[i];
			mac_ring_t *ring = (mac_ring_t *)sringp->s_ring_tx_arg2;
			srs_cpu->mc_tx_fanout_cpus[i] = worker_cpuid;
			if (MAC_RING_RETARGETABLE(ring) &&
			    retargetable_client) {
				mutex_enter(&cpu_lock);
				srs_cpu->mc_tx_intr_cpu[i] =
				    (mrp != NULL) ? mrp->mrp_cpu[j] :
				    (mac_tx_intr_retarget ?
				    mac_next_bind_cpu(cpupart) : -1);
				mutex_exit(&cpu_lock);
			} else {
				srs_cpu->mc_tx_intr_cpu[i] = -1;
			}
			if (mrp != NULL)
				j--;
		}
	} else {
		/* Tx mac_ring_handle_t is stored in st_arg2 */
		srs_cpu->mc_tx_fanout_cpus[0] =
		    (mrp != NULL) ? mrp->mrp_cpu[mrp->mrp_ncpus - 1] : -1;
		mac_ring_t *ring = (mac_ring_t *)srs_tx->st_arg2;
		if (MAC_RING_RETARGETABLE(ring) && retargetable_client) {
			mutex_enter(&cpu_lock);
			srs_cpu->mc_tx_intr_cpu[0] = (mrp != NULL) ?
			    mrp->mrp_cpu[mrp->mrp_ncpus - 1] :
			    (mac_tx_intr_retarget ?
			    mac_next_bind_cpu(cpupart) : -1);
			mutex_exit(&cpu_lock);
		} else {
			srs_cpu->mc_tx_intr_cpu[0] = -1;
		}
	}
}

/*
 * Set the fanout init state on a given complete SRS and any attached logical
 * SRSes.
 */
static void
mac_srs_set_fanout_state(mac_soft_ring_set_t *mac_srs,
    mac_srs_fanout_state_t state)
{
	/*
	 * srs_fanout_state is protected solely by the MAC perimeter, and is
	 * read/written exclusively during `mac_fanout_setup`.
	 */
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));
	VERIFY(!mac_srs_is_logical(mac_srs));

	/*
	 * This currently assumes that all attached logicals must be
	 * reinitialised. This is the case today because we do not honour custom
	 * CPU bindings for subflows, and always assign them the same CPU
	 * bindings as their parent SRS. When we _do_ implement this, we need
	 * to update `srs_fanout_state` on only the logical SRSes which actually
	 * inherit from the link.
	 */
	rw_enter(&mac_srs->srs_logical_lock, RW_READER);
	mac_srs->srs_fanout_state = state;
	for (mac_soft_ring_set_t *curr = mac_srs->srs_logical_next;
	    curr != NULL; curr = curr->srs_logical_next) {
		curr->srs_fanout_state = state;
	}
	rw_exit(&mac_srs->srs_logical_lock);
}

/*
 * Assignment of user specified CPUs to a link.
 *
 * Minimum CPUs required to get an optimal assignment:
 * For each Rx SRS, at least two CPUs are needed if mac_latency_optimize
 * flag is set -- one for polling, one for fanout soft ring.
 * If mac_latency_optimize is not set, then 3 CPUs are needed -- one
 * for polling, one for SRS worker thread and one for fanout soft ring.
 *
 * The CPUs needed for Tx side is equal to the number of Tx rings
 * the link is using.
 *
 * mac_flow_user_cpu_init() categorizes the CPU assignment depending
 * upon the number of CPUs in 3 different buckets.
 *
 * In the first bucket, the most optimal case is handled. The user has
 * passed enough number of CPUs and every thread gets its own CPU.
 *
 * The second and third are the sub-optimal cases. Enough CPUs are not
 * available.
 *
 * The second bucket handles the case where atleast one distinct CPU is
 * is available for each of the Rx rings (Rx SRSes) and Tx rings (Tx
 * SRS or soft rings).
 *
 * In the third case (worst case scenario), specified CPU count is less
 * than the Rx rings configured for the link. In this case, we round
 * robin the CPUs among the Rx SRSes and Tx SRS/soft rings.
 */
static void
mac_flow_user_cpu_init(flow_entry_t *flent, mac_resource_props_t *mrp)
{
	mac_soft_ring_set_t *rx_srs, *tx_srs;
	int i, srs_cnt;
	mac_cpus_t *srs_cpu;
	int no_of_cpus, cpu_cnt;
	int rx_srs_cnt, reqd_rx_cpu_cnt;
	int fanout_cpu_cnt, reqd_tx_cpu_cnt;
	int reqd_poll_worker_cnt, fanout_cnt_per_srs;
	mac_resource_props_t *emrp = &flent->fe_effective_props;

	ASSERT(mrp->mrp_fanout_mode == MCM_CPUS);
	/*
	 * The check for nbc_ncpus to be within limits for
	 * the user specified case was done earlier and if
	 * not within limits, an error would have been
	 * returned to the user.
	 */
	ASSERT(mrp->mrp_ncpus > 0);

	no_of_cpus = mrp->mrp_ncpus;

	if (mrp->mrp_rx_intr_cpu != -1) {
		/*
		 * interrupt has been re-targetted. Poll
		 * thread needs to be bound to interrupt
		 * CPU.
		 *
		 * Find where in the list is the intr
		 * CPU and swap it with the first one.
		 * We will be using the first CPU in the
		 * list for poll.
		 */
		for (i = 0; i < no_of_cpus; i++) {
			if (mrp->mrp_cpu[i] == mrp->mrp_rx_intr_cpu)
				break;
		}
		mrp->mrp_cpu[i] = mrp->mrp_cpu[0];
		mrp->mrp_cpu[0] = mrp->mrp_rx_intr_cpu;
	}

	/*
	 * Requirements:
	 * The number of CPUs that each Rx ring needs is dependent
	 * upon mac_latency_optimize flag.
	 * 1) If set, atleast 2 CPUs are needed -- one for
	 * polling, one for fanout soft ring.
	 * 2) If not set, then atleast 3 CPUs are needed -- one
	 * for polling, one for srs worker thread, and one for
	 * fanout soft ring.
	 */
	rx_srs_cnt = (flent->fe_rx_srs_cnt > 1) ?
	    (flent->fe_rx_srs_cnt - 1) : flent->fe_rx_srs_cnt;
	reqd_rx_cpu_cnt = mac_latency_optimize ?
	    (rx_srs_cnt * 2) : (rx_srs_cnt * 3);

	/* How many CPUs are needed for Tx side? */
	tx_srs = flent->fe_tx_srs;
	reqd_tx_cpu_cnt = MAC_TX_SOFT_RINGS(tx_srs) ?
	    tx_srs->srs_soft_ring_count : 1;

	/* CPUs needed for Rx SRSes poll and worker threads */
	reqd_poll_worker_cnt = mac_latency_optimize ?
	    rx_srs_cnt : rx_srs_cnt * 2;

	/* Has the user provided enough CPUs? */
	if (no_of_cpus >= (reqd_rx_cpu_cnt + reqd_tx_cpu_cnt)) {
		/*
		 * Best case scenario. There is enough CPUs. All
		 * Rx rings will get their own set of CPUs plus
		 * Tx soft rings will get their own.
		 */
		/*
		 * fanout_cpu_cnt is the number of CPUs available
		 * for Rx side fanout soft rings.
		 */
		fanout_cpu_cnt = no_of_cpus -
		    reqd_poll_worker_cnt - reqd_tx_cpu_cnt;

		/*
		 * Divide fanout_cpu_cnt by rx_srs_cnt to find
		 * out how many fanout soft rings each Rx SRS
		 * can have.
		 */
		fanout_cnt_per_srs = fanout_cpu_cnt/rx_srs_cnt;

		/* fanout_cnt_per_srs should not be > MAX_SR_FANOUT */
		fanout_cnt_per_srs = min(fanout_cnt_per_srs, MAX_SR_FANOUT);

		/* Do the assignment for the default Rx ring */
		cpu_cnt = 0;
		rx_srs = flent->fe_rx_srs[0];
		VERIFY3P(rx_srs->srs_rx.sr_ring, ==, NULL);
		if (rx_srs->srs_fanout_state == SRS_FANOUT_INIT) {
			mac_srs_set_fanout_state(rx_srs, SRS_FANOUT_REINIT);
		}
		srs_cpu = &rx_srs->srs_cpu;
		srs_cpu->mc_ncpus = no_of_cpus;
		bcopy(mrp->mrp_cpu,
		    srs_cpu->mc_cpus, sizeof (srs_cpu->mc_cpus));
		srs_cpu->mc_rx_fanout_cnt = fanout_cnt_per_srs;
		srs_cpu->mc_rx_pollid = mrp->mrp_cpu[cpu_cnt++];
		/* Retarget the interrupt to the same CPU as the poll */
		srs_cpu->mc_rx_intr_cpu = srs_cpu->mc_rx_pollid;
		srs_cpu->mc_rx_workerid = (mac_latency_optimize ?
		    srs_cpu->mc_rx_pollid : mrp->mrp_cpu[cpu_cnt++]);
		for (i = 0; i < fanout_cnt_per_srs; i++)
			srs_cpu->mc_rx_fanout_cpus[i] = mrp->mrp_cpu[cpu_cnt++];

		/* Do the assignment for h/w Rx SRSes */
		if (flent->fe_rx_srs_cnt > 1) {
			cpu_cnt = 0;
			for (srs_cnt = 1;
			    srs_cnt < flent->fe_rx_srs_cnt; srs_cnt++) {
				rx_srs = flent->fe_rx_srs[srs_cnt];
				VERIFY3P(rx_srs->srs_rx.sr_ring, !=,
				    NULL);
				if (rx_srs->srs_fanout_state ==
				    SRS_FANOUT_INIT) {
					mac_srs_set_fanout_state(rx_srs,
					    SRS_FANOUT_REINIT);
				}
				srs_cpu = &rx_srs->srs_cpu;
				srs_cpu->mc_ncpus = no_of_cpus;
				bcopy(mrp->mrp_cpu, srs_cpu->mc_cpus,
				    sizeof (srs_cpu->mc_cpus));
				srs_cpu->mc_rx_fanout_cnt = fanout_cnt_per_srs;
				/* The first CPU in the list is the intr CPU */
				srs_cpu->mc_rx_pollid = mrp->mrp_cpu[cpu_cnt++];
				srs_cpu->mc_rx_intr_cpu = srs_cpu->mc_rx_pollid;
				srs_cpu->mc_rx_workerid =
				    (mac_latency_optimize ?
				    srs_cpu->mc_rx_pollid :
				    mrp->mrp_cpu[cpu_cnt++]);
				for (i = 0; i < fanout_cnt_per_srs; i++) {
					srs_cpu->mc_rx_fanout_cpus[i] =
					    mrp->mrp_cpu[cpu_cnt++];
				}
				VERIFY3U(cpu_cnt, <=, no_of_cpus);
			}
		}
		goto tx_cpu_init;
	}

	/*
	 * Sub-optimal case.
	 * We have the following information:
	 * no_of_cpus - no. of cpus that user passed.
	 * rx_srs_cnt - no. of rx rings.
	 * reqd_rx_cpu_cnt = mac_latency_optimize?rx_srs_cnt*2:rx_srs_cnt*3
	 * reqd_tx_cpu_cnt - no. of cpus reqd. for Tx side.
	 * reqd_poll_worker_cnt = mac_latency_optimize?rx_srs_cnt:rx_srs_cnt*2
	 */
	/*
	 * If we bind the Rx fanout soft rings to the same CPUs
	 * as poll/worker, would that be enough?
	 */
	if (no_of_cpus >= (rx_srs_cnt + reqd_tx_cpu_cnt)) {
		boolean_t worker_assign = B_FALSE;

		/*
		 * If mac_latency_optimize is not set, are there
		 * enough CPUs to assign a CPU for worker also?
		 */
		if (no_of_cpus >= (reqd_poll_worker_cnt + reqd_tx_cpu_cnt))
			worker_assign = B_TRUE;
		/*
		 * Zero'th Rx SRS is the default Rx ring. It is not
		 * associated with h/w Rx ring.
		 */
		rx_srs = flent->fe_rx_srs[0];
		VERIFY3P(rx_srs->srs_rx.sr_ring, ==, NULL);
		if (rx_srs->srs_fanout_state == SRS_FANOUT_INIT) {
			mac_srs_set_fanout_state(rx_srs, SRS_FANOUT_REINIT);
		}
		cpu_cnt = 0;
		srs_cpu = &rx_srs->srs_cpu;
		srs_cpu->mc_ncpus = no_of_cpus;
		bcopy(mrp->mrp_cpu,
		    srs_cpu->mc_cpus, sizeof (srs_cpu->mc_cpus));
		srs_cpu->mc_rx_fanout_cnt = 1;
		srs_cpu->mc_rx_pollid = mrp->mrp_cpu[cpu_cnt++];
		/* Retarget the interrupt to the same CPU as the poll */
		srs_cpu->mc_rx_intr_cpu = srs_cpu->mc_rx_pollid;
		srs_cpu->mc_rx_workerid =
		    ((!mac_latency_optimize && worker_assign) ?
		    mrp->mrp_cpu[cpu_cnt++] : srs_cpu->mc_rx_pollid);

		srs_cpu->mc_rx_fanout_cpus[0] = mrp->mrp_cpu[cpu_cnt];

		/* Do CPU bindings for SRSes having h/w Rx rings */
		if (flent->fe_rx_srs_cnt > 1) {
			cpu_cnt = 0;
			for (srs_cnt = 1;
			    srs_cnt < flent->fe_rx_srs_cnt; srs_cnt++) {
				rx_srs = flent->fe_rx_srs[srs_cnt];
				VERIFY3P(rx_srs->srs_rx.sr_ring, !=,
				    NULL);
				if (rx_srs->srs_fanout_state ==
				    SRS_FANOUT_INIT) {
					mac_srs_set_fanout_state(rx_srs,
					    SRS_FANOUT_REINIT);
				}
				srs_cpu = &rx_srs->srs_cpu;
				srs_cpu->mc_ncpus = no_of_cpus;
				bcopy(mrp->mrp_cpu, srs_cpu->mc_cpus,
				    sizeof (srs_cpu->mc_cpus));
				srs_cpu->mc_rx_pollid =
				    mrp->mrp_cpu[cpu_cnt];
				srs_cpu->mc_rx_intr_cpu = srs_cpu->mc_rx_pollid;
				srs_cpu->mc_rx_workerid =
				    ((!mac_latency_optimize && worker_assign) ?
				    mrp->mrp_cpu[++cpu_cnt] :
				    srs_cpu->mc_rx_pollid);
				srs_cpu->mc_rx_fanout_cnt = 1;
				srs_cpu->mc_rx_fanout_cpus[0] =
				    mrp->mrp_cpu[cpu_cnt];
				cpu_cnt++;
				VERIFY3U(cpu_cnt, <=, no_of_cpus);
			}
		}
		goto tx_cpu_init;
	}

	/*
	 * Real sub-optimal case. Not enough CPUs for poll and
	 * Tx soft rings. Do a round robin assignment where
	 * each Rx SRS will get the same CPU for poll, worker
	 * and fanout soft ring.
	 */
	cpu_cnt = 0;
	for (srs_cnt = 0; srs_cnt < flent->fe_rx_srs_cnt; srs_cnt++) {
		rx_srs = flent->fe_rx_srs[srs_cnt];
		srs_cpu = &rx_srs->srs_cpu;
		if (rx_srs->srs_fanout_state == SRS_FANOUT_INIT) {
			mac_srs_set_fanout_state(rx_srs, SRS_FANOUT_REINIT);
		}
		srs_cpu->mc_ncpus = no_of_cpus;
		bcopy(mrp->mrp_cpu,
		    srs_cpu->mc_cpus, sizeof (srs_cpu->mc_cpus));
		srs_cpu->mc_rx_fanout_cnt = 1;
		srs_cpu->mc_rx_pollid = mrp->mrp_cpu[cpu_cnt];
		/* Retarget the interrupt to the same CPU as the poll */
		srs_cpu->mc_rx_intr_cpu = srs_cpu->mc_rx_pollid;
		srs_cpu->mc_rx_workerid = mrp->mrp_cpu[cpu_cnt];
		srs_cpu->mc_rx_fanout_cpus[0] = mrp->mrp_cpu[cpu_cnt];
		if (++cpu_cnt >= no_of_cpus)
			cpu_cnt = 0;
	}

tx_cpu_init:
	mac_tx_cpu_init(flent, mrp, NULL);

	/*
	 * Copy the user specified CPUs to the effective CPUs
	 */
	for (i = 0; i < mrp->mrp_ncpus; i++) {
		emrp->mrp_cpu[i] = mrp->mrp_cpu[i];
	}
	emrp->mrp_ncpus = mrp->mrp_ncpus;
	emrp->mrp_mask = mrp->mrp_mask;
	bzero(emrp->mrp_pool, MAXPATHLEN);
}

/*
 * mac_flow_cpu_init():
 *
 * Each SRS has a mac_cpu_t structure, srs_cpu. This routine fills in
 * the CPU binding information in srs_cpu for all Rx SRSes associated
 * with a flent.
 */
static void
mac_flow_cpu_init(flow_entry_t *flent, cpupart_t *cpupart)
{
	mac_soft_ring_set_t *rx_srs;
	processorid_t cpuid;
	int i, j, k, srs_cnt, maxcpus, soft_ring_cnt = 0;
	mac_cpus_t *srs_cpu;
	mac_resource_props_t *emrp = &flent->fe_effective_props;

	/*
	 * The maximum number of CPUs available can either be
	 * the number of CPUs in the pool or the number of CPUs
	 * in the system.
	 */
	maxcpus = (cpupart != NULL) ? cpupart->cp_ncpus : ncpus;
	/*
	 * We cannot exceed the hard limit imposed by data structures.
	 * Leave space for polling CPU and the SRS worker thread when
	 * "mac_latency_optimize" is not set.
	 */
	maxcpus = MIN(maxcpus, MRP_NCPUS - 2);

	/*
	 * Compute the number of soft rings needed on top for each Rx
	 * SRS. "rx_srs_cnt-1" indicates the number of Rx SRS
	 * associated with h/w Rx rings. Soft ring count needed for
	 * each h/w Rx SRS is computed and the same is applied to
	 * software classified Rx SRS. The first Rx SRS in fe_rx_srs[]
	 * is the software classified Rx SRS.
	 */
	soft_ring_cnt = mac_compute_soft_ring_count(flent,
	    flent->fe_rx_srs_cnt - 1, maxcpus);
	if (soft_ring_cnt == 0) {
		/*
		 * Even when soft_ring_cnt is 0, we still need
		 * to create a soft ring for TCP, UDP and
		 * OTHER. So set it to 1.
		 */
		soft_ring_cnt = 1;
	}

	emrp->mrp_ncpus = 0;
	for (srs_cnt = 0; srs_cnt < flent->fe_rx_srs_cnt &&
	    emrp->mrp_ncpus < MRP_NCPUS; srs_cnt++) {
		rx_srs = flent->fe_rx_srs[srs_cnt];
		srs_cpu = &rx_srs->srs_cpu;
		if (rx_srs->srs_fanout_state == SRS_FANOUT_INIT) {
			mac_srs_set_fanout_state(rx_srs, SRS_FANOUT_REINIT);
		}
		srs_cpu->mc_ncpus = soft_ring_cnt;
		srs_cpu->mc_rx_fanout_cnt = soft_ring_cnt;
		mutex_enter(&cpu_lock);
		for (j = 0; j < soft_ring_cnt; j++) {
			cpuid = mac_next_bind_cpu(cpupart);
			srs_cpu->mc_cpus[j] = cpuid;
			srs_cpu->mc_rx_fanout_cpus[j] = cpuid;
		}
		cpuid = mac_next_bind_cpu(cpupart);
		srs_cpu->mc_rx_pollid = cpuid;
		srs_cpu->mc_rx_intr_cpu = (mac_rx_intr_retarget ?
		    srs_cpu->mc_rx_pollid : -1);
		/* increment ncpus to account for polling cpu */
		srs_cpu->mc_ncpus++;
		srs_cpu->mc_cpus[j++] = cpuid;
		if (!mac_latency_optimize) {
			cpuid = mac_next_bind_cpu(cpupart);
			srs_cpu->mc_ncpus++;
			srs_cpu->mc_cpus[j++] = cpuid;
		}
		srs_cpu->mc_rx_workerid = cpuid;
		mutex_exit(&cpu_lock);

		/*
		 * Copy fanout CPUs to fe_effective_props without duplicates.
		 */
		for (i = 0; i < srs_cpu->mc_ncpus &&
		    emrp->mrp_ncpus < MRP_NCPUS; i++) {
			for (j = 0; j < emrp->mrp_ncpus; j++) {
				if (emrp->mrp_cpu[j] == srs_cpu->mc_cpus[i])
					break;
			}
			if (j == emrp->mrp_ncpus) {
				emrp->mrp_cpu[emrp->mrp_ncpus++] =
				    srs_cpu->mc_cpus[i];
			}
		}
	}

	mac_tx_cpu_init(flent, NULL, cpupart);
}

/*
 * DATAPATH SETUP ROUTINES
 * (setup SRS and set/update FANOUT, B/W and PRIORITY)
 */

/*
 * mac_srs_fanout_list_alloc:
 *
 * The underlying device can expose upto MAX_RINGS_PER_GROUP worth of
 * rings to a client. In such a case, MAX_RINGS_PER_GROUP worth of
 * array space is needed to store Tx soft rings. Thus we allocate so
 * much array space for srs_tx_soft_rings.
 *
 * And when it is an aggr, again we allocate MAX_RINGS_PER_GROUP worth
 * of space to st_soft_rings. This array is used for quick access to
 * soft ring associated with a pseudo Tx ring based on the pseudo
 * ring's index (mr_index).
 */
static void
mac_srs_fanout_list_alloc(mac_soft_ring_set_t *mac_srs)
{
	const mac_client_impl_t *mcip = mac_srs->srs_mcip;

	if (mac_srs_is_tx(mac_srs)) {
		mac_srs->srs_soft_rings = (mac_soft_ring_t **)
		    kmem_zalloc(sizeof (mac_soft_ring_t *) *
		    MAX_RINGS_PER_GROUP, KM_SLEEP);
		if (mcip->mci_state_flags & MCIS_IS_AGGR_CLIENT) {
			mac_srs_tx_t *tx = &mac_srs->srs_tx;

			tx->st_soft_rings = (mac_soft_ring_t **)
			    kmem_zalloc(sizeof (mac_soft_ring_t *) *
			    MAX_RINGS_PER_GROUP, KM_SLEEP);
		}
	} else {
		mac_srs->srs_soft_rings = (mac_soft_ring_t **)
		    kmem_zalloc(sizeof (mac_soft_ring_t *) * MAX_SR_FANOUT,
		    KM_SLEEP);
	}
}

static void
mac_srs_worker_bind(mac_soft_ring_set_t *mac_srs, processorid_t cpuid)
{
	cpu_t *cp;
	boolean_t clear = B_FALSE;

	ASSERT(MUTEX_HELD(&cpu_lock));

	if (!mac_srs_thread_bind)
		return;

	cp = cpu_get(cpuid);
	if (cp == NULL || !cpu_is_online(cp))
		return;

	mutex_enter(&mac_srs->srs_lock);
	mac_srs->srs_state |= SRS_WORKER_BOUND;
	if (mac_srs->srs_worker_cpuid != -1)
		clear = B_TRUE;
	mac_srs->srs_worker_cpuid = cpuid;
	mutex_exit(&mac_srs->srs_lock);

	if (clear)
		thread_affinity_clear(mac_srs->srs_worker);

	thread_affinity_set(mac_srs->srs_worker, cpuid);
	DTRACE_PROBE1(worker__CPU, processorid_t, cpuid);
}

static void
mac_srs_poll_bind(mac_soft_ring_set_t *mac_srs, processorid_t cpuid)
{
	mac_srs_rx_t *srs_rx = &mac_srs->srs_rx;

	VERIFY(MUTEX_HELD(&cpu_lock));

	if (!mac_srs_thread_bind || mac_srs_is_tx(mac_srs) ||
	    srs_rx->sr_poll_thr == NULL)
		return;

	cpu_t *cp = cpu_get(cpuid);
	if (cp == NULL || !cpu_is_online(cp))
		return;

	mutex_enter(&mac_srs->srs_lock);
	mac_srs->srs_state |= SRS_POLL_BOUND;
	boolean_t clear = srs_rx->sr_poll_cpuid != -1;
	srs_rx->sr_poll_cpuid = cpuid;
	mutex_exit(&mac_srs->srs_lock);

	if (clear)
		thread_affinity_clear(srs_rx->sr_poll_thr);

	thread_affinity_set(srs_rx->sr_poll_thr, cpuid);
	DTRACE_PROBE1(poll__CPU, processorid_t, cpuid);
}

/*
 * Re-target interrupt to the passed CPU. If re-target is successful,
 * set mc_rx_intr_cpu to the re-targeted CPU. Otherwise set it to -1.
 */
void
mac_rx_srs_retarget_intr(mac_soft_ring_set_t *mac_srs, processorid_t cpuid)
{
	cpu_t *cp;
	mac_ring_t *ring = mac_srs->srs_rx.sr_ring;
	mac_intr_t *mintr = &ring->mr_info.mri_intr;
	flow_entry_t *flent = mac_srs->srs_flent;
	boolean_t primary = mac_is_primary_client(mac_srs->srs_mcip);

	ASSERT(MUTEX_HELD(&cpu_lock));

	/*
	 * Don't re-target the interrupt for these cases:
	 * 1) ring is NULL
	 * 2) the interrupt is shared (mi_ddi_shared)
	 * 3) ddi_handle is NULL and !primary
	 * 4) primary, ddi_handle is NULL but fe_rx_srs_cnt > 2
	 * Case 3 & 4 are because of mac_client_intr_cpu() routine.
	 * This routine will re-target fixed interrupt for primary
	 * mac client if the client has only one ring. In that
	 * case, mc_rx_intr_cpu will already have the correct value.
	 */
	if (ring == NULL || mintr->mi_ddi_shared || cpuid == -1 ||
	    (mintr->mi_ddi_handle == NULL && !primary) || (primary &&
	    mintr->mi_ddi_handle == NULL && flent->fe_rx_srs_cnt > 2)) {
		mac_srs->srs_cpu.mc_rx_intr_cpu = -1;
		return;
	}

	if (mintr->mi_ddi_handle == NULL)
		return;

	cp = cpu_get(cpuid);
	if (cp == NULL || !cpu_is_online(cp))
		return;

	/* Drop the cpu_lock as set_intr_affinity() holds it */
	mutex_exit(&cpu_lock);
	if (set_intr_affinity(mintr->mi_ddi_handle, cpuid) == DDI_SUCCESS)
		mac_srs->srs_cpu.mc_rx_intr_cpu = cpuid;
	else
		mac_srs->srs_cpu.mc_rx_intr_cpu = -1;
	mutex_enter(&cpu_lock);
}

/*
 * Re-target Tx interrupts
 */
void
mac_tx_srs_retarget_intr(mac_soft_ring_set_t *mac_srs)
{
	cpu_t *cp;
	mac_ring_t *ring;
	mac_intr_t *mintr;
	mac_soft_ring_t *sringp;
	mac_cpus_t *srs_cpu;
	processorid_t cpuid;

	ASSERT(MUTEX_HELD(&cpu_lock));

	srs_cpu = &mac_srs->srs_cpu;
	if (MAC_TX_SOFT_RINGS(mac_srs)) {
		for (uint16_t i = 0; i < mac_srs->srs_soft_ring_count; i++) {
			sringp = mac_srs->srs_soft_rings[i];
			ring = (mac_ring_t *)sringp->s_ring_tx_arg2;
			cpuid = srs_cpu->mc_tx_intr_cpu[i];
			cp = cpu_get(cpuid);
			if (cp == NULL || !cpu_is_online(cp) ||
			    !MAC_RING_RETARGETABLE(ring)) {
				srs_cpu->mc_tx_retargeted_cpu[i] = -1;
				continue;
			}
			mintr = &ring->mr_info.mri_intr;
			/*
			 * Drop the cpu_lock as set_intr_affinity()
			 * holds it
			 */
			mutex_exit(&cpu_lock);
			if (set_intr_affinity(mintr->mi_ddi_handle,
			    cpuid) == DDI_SUCCESS) {
				srs_cpu->mc_tx_retargeted_cpu[i] = cpuid;
			} else {
				srs_cpu->mc_tx_retargeted_cpu[i] = -1;
			}
			mutex_enter(&cpu_lock);
		}
	} else {
		mac_srs_tx_t *srs_tx = &mac_srs->srs_tx;
		cpuid = srs_cpu->mc_tx_intr_cpu[0];
		cp = cpu_get(cpuid);
		if (cp == NULL || !cpu_is_online(cp)) {
			srs_cpu->mc_tx_retargeted_cpu[0] = -1;
			return;
		}
		ring = (mac_ring_t *)srs_tx->st_arg2;
		if (MAC_RING_RETARGETABLE(ring)) {
			mintr = &ring->mr_info.mri_intr;
			mutex_exit(&cpu_lock);
			if ((set_intr_affinity(mintr->mi_ddi_handle,
			    cpuid) == DDI_SUCCESS)) {
				srs_cpu->mc_tx_retargeted_cpu[0] = cpuid;
			} else {
				srs_cpu->mc_tx_retargeted_cpu[0] = -1;
			}
			mutex_enter(&cpu_lock);
		}
	}
}

/*
 * When a CPU comes back online, bind the MAC kernel threads which
 * were previously bound to that CPU, and had to be unbound because
 * the CPU was going away.
 *
 * These functions are called with cpu_lock held and hence we can't
 * cv_wait to grab the mac perimeter. Since these functions walk the soft
 * ring list of an SRS without being in the perimeter, the list itself
 * is protected by the SRS lock.
 */
static void
mac_walk_srs_and_bind(int cpuid)
{
	mac_soft_ring_set_t *mac_srs;
	mac_soft_ring_t *soft_ring;

	rw_enter(&mac_srs_g_lock, RW_READER);

	if ((mac_srs = mac_srs_g_list) == NULL)
		goto done;

	for (; mac_srs != NULL; mac_srs = mac_srs->srs_next) {
		if (mac_srs->srs_worker_cpuid == -1 &&
		    mac_srs->srs_worker_cpuid_save == cpuid) {
			mac_srs->srs_worker_cpuid_save = -1;
			mac_srs_worker_bind(mac_srs, cpuid);
		}

		if (!mac_srs_is_tx(mac_srs)) {
			if (mac_srs->srs_rx.sr_poll_cpuid == -1 &&
			    mac_srs->srs_rx.sr_poll_cpuid_save == cpuid) {
				mac_srs->srs_rx.sr_poll_cpuid_save = -1;
				mac_srs_poll_bind(mac_srs, cpuid);
			}
		}

		/* Next tackle the soft rings associated with the srs */
		mutex_enter(&mac_srs->srs_lock);
		for (soft_ring = mac_srs->srs_soft_ring_head; soft_ring != NULL;
		    soft_ring = soft_ring->s_ring_next) {
			if (soft_ring->s_ring_cpuid == -1 &&
			    soft_ring->s_ring_cpuid_save == cpuid) {
				soft_ring->s_ring_cpuid_save = -1;
				(void) mac_soft_ring_bind(soft_ring, cpuid);
			}
		}
		mutex_exit(&mac_srs->srs_lock);
	}
done:
	rw_exit(&mac_srs_g_lock);
}

/*
 * Change the priority of the SRS's poll and worker thread. Additionally,
 * update the priority of the worker threads for the SRS's soft rings.
 * Need to modify any associated squeue threads.
 */
void
mac_update_srs_priority(mac_soft_ring_set_t *mac_srs, pri_t prival)
{
	mac_soft_ring_t		*ringp;

	mac_srs->srs_pri = prival;
	thread_lock(mac_srs->srs_worker);
	(void) thread_change_pri(mac_srs->srs_worker, mac_srs->srs_pri, 0);
	thread_unlock(mac_srs->srs_worker);
	if (!mac_srs_is_tx(mac_srs) &&
	    mac_srs->srs_rx.sr_poll_thr != NULL) {
		thread_lock(mac_srs->srs_rx.sr_poll_thr);
		(void) thread_change_pri(mac_srs->srs_rx.sr_poll_thr,
		    mac_srs->srs_pri, 0);
		thread_unlock(mac_srs->srs_rx.sr_poll_thr);
	}
	if ((ringp = mac_srs->srs_soft_ring_head) == NULL)
		return;
	while (ringp != mac_srs->srs_soft_ring_tail) {
		thread_lock(ringp->s_ring_worker);
		(void) thread_change_pri(ringp->s_ring_worker,
		    mac_srs->srs_pri, 0);
		thread_unlock(ringp->s_ring_worker);
		ringp = ringp->s_ring_next;
	}
	VERIFY3P(ringp, ==, mac_srs->srs_soft_ring_tail);
	thread_lock(ringp->s_ring_worker);
	(void) thread_change_pri(ringp->s_ring_worker, mac_srs->srs_pri, 0);
	thread_unlock(ringp->s_ring_worker);
}

/*
 * Update a bandwidth control to reflect its new state, clearing any existing
 * usage if moving from disabled to active.
 */
static void
mac_bw_ctl_set_state(mac_bw_ctl_t *bw, const bool do_enable,
    const mac_resource_props_t *mrp)
{
	VERIFY(MUTEX_HELD(&bw->mac_bw_lock));
	if (do_enable) {
		const bool was_disabled = !mac_bw_ctl_is_enabled(bw);

		/* Set/Modify bandwidth limit */
		bw->mac_bw_state |= BW_ENABLED;
		bw->mac_bw_limit = FLOW_BYTES_PER_TICK(mrp->mrp_maxbw);
		/*
		 * Give twice the queuing capability before
		 * dropping packets. The unit is bytes/tick.
		 */
		bw->mac_bw_drop_threshold = bw->mac_bw_limit << 1;

		/*
		 * Don't clear any expended bytes if we are moving between two
		 * bandwidth limits, but attempt to clear enforcement status if
		 * we've increased the limit.
		 */
		if (was_disabled) {
			bw->mac_bw_state &= ~BW_ENFORCED;
			bw->mac_bw_curr_time = gethrtime();
			bw->mac_bw_used = 0;
			bw->mac_bw_sz = 0;
		} else if (bw->mac_bw_used < bw->mac_bw_limit) {
			bw->mac_bw_state &= ~BW_ENFORCED;
		}
	} else {
		/*
		 * As there is no bandwidth limit, there is nothing to enforce.
		 */
		bw->mac_bw_state &= ~(BW_ENABLED | BW_ENFORCED);
	}
}

/*
 * Chooses the correct `mac_srs_drain_proc_t` for `srs` dependent on whether
 * it has a bandwidth limit configured and any subflows. This allows for the SRS
 * drain to perform logic for each case unconditionally.
 *
 * If this method is called on an active SRS, this must be done under either
 * quiescence or srs_lock.
 */
static void
mac_srs_update_drain_proc(mac_soft_ring_set_t *srs)
{
	const bool is_tx = mac_srs_is_tx(srs);
	const bool is_forward = (srs->srs_type & SRST_FORWARD) != 0;
	const bool bw_ctld = mac_srs_is_bw_controlled(srs);
	const bool has_subflows = srs->srs_flowtree.ftb_subtree != NULL;
	const bool subflows_are_bw = srs->srs_flowtree.ftb_bw_count != 0;

	mac_srs_drain_proc_t drain_fn = NULL;
	if (is_forward) {
		drain_fn = mac_srs_drain_forward;
	} else if (is_tx) {
		drain_fn = mac_tx_srs_drain;
	} else if (bw_ctld) {
		if (has_subflows) {
			if (subflows_are_bw) {
				drain_fn = mac_rx_srs_drain_bw_subtree_bw;
			} else {
				drain_fn = mac_rx_srs_drain_bw_subtree;
			}
		} else {
			drain_fn = mac_rx_srs_drain_bw;
		}
	} else {
		if (has_subflows) {
			if (subflows_are_bw) {
				drain_fn = mac_rx_srs_drain_subtree_bw;
			} else {
				drain_fn = mac_rx_srs_drain_subtree;
			}
		} else {
			drain_fn = mac_rx_srs_drain;
		}
	}

	VERIFY3U(drain_fn, !=, NULL);

	srs->srs_drain_func = drain_fn;
}

/*
 * Return the number of active bandwidth controls on an SRS.
 *
 * Calling this function requires that the MAC perimeter is held. This
 * guarantees that the state of *all* bandwidth controls within the client
 * will remain consistent.
 */
static bool
mac_srs_any_active_bw(const mac_soft_ring_set_t *srs)
{
	VERIFY(mac_perim_held((mac_handle_t)srs->srs_mcip->mci_mip));

	mac_srs_bw_lock(srs);
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		if (mac_bw_ctl_is_enabled(srs->srs_bw[i])) {
			mac_srs_bw_unlock(srs);
			return (true);
		}
	}
	mac_srs_bw_unlock(srs);
	return (false);
}

/*
 * Change a complete Tx SRS's state to reflect whether it is bandwidth
 * controlled.
 */
static void
mac_tx_srs_update_bwlimit_state(mac_soft_ring_set_t *srs)
{
	uint32_t		ring_info = 0;
	mac_srs_tx_t		*srs_tx = &srs->srs_tx;
	mac_client_impl_t	*mcip = srs->srs_mcip;

	VERIFY(mac_srs_is_tx(srs) && !mac_srs_is_logical(srs));

	/*
	 * We need to quiesce/restart the client here because mac_tx() and
	 * srs->srs_tx.st_func do not hold srs->srs_lock while accessing
	 * st_mode and related fields, which are modified by the code below.
	 */
	mac_tx_client_quiesce((mac_client_handle_t)mcip);

	const bool is_enabled = mac_srs_any_active_bw(srs);

	mutex_enter(&srs->srs_lock);

	mac_tx_srs_mode_t tx_mode = srs_tx->st_mode;
	if (is_enabled) {
		if (tx_mode != SRS_TX_BW && tx_mode != SRS_TX_BW_FANOUT &&
		    tx_mode != SRS_TX_BW_AGGR) {
			if (tx_mode == SRS_TX_SERIALIZE ||
			    tx_mode == SRS_TX_DEFAULT) {
				srs_tx->st_mode = SRS_TX_BW;
			} else if (tx_mode == SRS_TX_FANOUT) {
				srs_tx->st_mode = SRS_TX_BW_FANOUT;
			} else if (tx_mode == SRS_TX_AGGR) {
				srs_tx->st_mode = SRS_TX_BW_AGGR;
			} else {
				panic("Unhandled BW->non-BW mode change: %d",
				    tx_mode);
			}
		}

		srs->srs_type |= SRST_BW_CONTROL;
	} else {
		if (tx_mode == SRS_TX_BW) {
			if (srs_tx->st_arg2 != NULL) {
				mac_ring_handle_t mrh =
				    (mac_ring_handle_t)srs_tx->st_arg2;
				ring_info = mac_hwring_getinfo(mrh);
			}
			if (mac_tx_serialize ||
			    (ring_info & MAC_RING_TX_SERIALIZE)) {
				srs_tx->st_mode = SRS_TX_SERIALIZE;
			} else {
				srs_tx->st_mode = SRS_TX_DEFAULT;
			}
		} else if (tx_mode == SRS_TX_BW_FANOUT) {
			srs_tx->st_mode = SRS_TX_FANOUT;
		} else if (tx_mode == SRS_TX_BW_AGGR) {
			srs_tx->st_mode = SRS_TX_AGGR;
		}

		srs->srs_type &= ~SRST_BW_CONTROL;
	}
	srs_tx->st_func = mac_tx_get_func(srs_tx->st_mode);

	mutex_exit(&srs->srs_lock);

	mac_tx_client_restart((mac_client_handle_t)mcip);
}

/*
 * Change a {logical, complete Rx} SRS's state to reflect whether it is
 * bandwidth controlled.
 */
static void
mac_srs_update_bwlimit_state(mac_soft_ring_set_t *srs)
{
	VERIFY(mac_srs_is_logical(srs) || !mac_srs_is_tx(srs));

	const bool is_enabled = mac_srs_any_active_bw(srs);

	mutex_enter(&srs->srs_lock);

	if (is_enabled) {
		srs->srs_type |= SRST_BW_CONTROL;
	} else {
		srs->srs_type &= ~SRST_BW_CONTROL;
	}

	mac_srs_update_drain_proc(srs);

	mutex_exit(&srs->srs_lock);
}

/*
 * Returns whether `bw` appears in the list of bandwidth limits assigned to
 * `mac_srs`.
 *
 * The bandwidth control list for any SRS is write-once, so this function is
 * to call as long as the lifetime of srs is guaranteed using, e.g., the MAC
 * perimeter.
 */
static bool
mac_srs_governed_by_bw(const mac_soft_ring_set_t *srs, const mac_bw_ctl_t *bw)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		if (srs->srs_bw[i] == bw) {
			return (true);
		}
	}

	return (false);
}

/*
 * Walks the logical SRSes under a complete SRS, adjusting the active bandwidth
 * count on the complete SRS's flowtree and the BW flag on each logical SRS.
 */
static void
mac_srs_update_bw_for_tree(mac_soft_ring_set_t *srs,
    const flow_entry_t *flent, const mac_bw_ctl_t *bw, const bool enable)
{
	VERIFY(!mac_srs_is_logical(srs));
	flow_tree_baked_t *root_tree = &srs->srs_flowtree;

	rw_enter(&srs->srs_logical_lock, RW_READER);
	mac_soft_ring_set_t *curr = srs->srs_logical_next;
	while (curr != NULL) {
		if (curr->srs_flent == flent) {
			if (enable) {
				atomic_inc_16(&root_tree->ftb_bw_count);
			} else {
				atomic_dec_16(&root_tree->ftb_bw_count);
			}
		}

		if (mac_srs_governed_by_bw(curr, bw)) {
			mac_srs_update_bwlimit_state(curr);
		}

		curr = curr->srs_logical_next;
	}
	rw_exit(&srs->srs_logical_lock);

	/*
	 * Once we have finalised changes to the root count, then we may
	 * need to add/remove the BW aspect of flowtree walking on the
	 * complete SRS.
	 */
	mutex_enter(&srs->srs_lock);
	mac_srs_update_drain_proc(srs);
	mutex_exit(&srs->srs_lock);
}

/*
 * Update the Tx and Rx bandwidth control on a target flent, then reconfigure
 * any downstream SRSes to use the correct drain/process methods to use or skip
 * bandwidth checking as required.
 */
void
mac_srs_update_bwlimit(flow_entry_t *flent, mac_resource_props_t *mrp)
{
	const bool enable = mrp->mrp_maxbw != MRP_MAXBW_RESETVAL;

	mutex_enter(&flent->fe_rx_bw.mac_bw_lock);
	const bool was_enabled = mac_bw_ctl_is_enabled(&flent->fe_rx_bw);
	const bool state_changed = enable != was_enabled;
	mac_bw_ctl_set_state(&flent->fe_rx_bw, enable, mrp);
	mutex_exit(&flent->fe_rx_bw.mac_bw_lock);

	for (uint16_t i = 0; i < flent->fe_rx_srs_cnt; i++) {
		mac_srs_update_bwlimit_state(flent->fe_rx_srs[i]);
	}

	/*
	 * Even if there are no associated SRSes with this flent, then make
	 * sure that the underlying mac_bw_ctl_t is still updated.
	 */
	mutex_enter(&flent->fe_tx_bw.mac_bw_lock);
	mac_bw_ctl_set_state(&flent->fe_tx_bw, enable, mrp);
	mutex_exit(&flent->fe_tx_bw.mac_bw_lock);

	if (flent->fe_tx_srs != NULL) {
		mac_tx_srs_update_bwlimit_state(flent->fe_tx_srs);
	}

	if (!state_changed || (flent->fe_type & FLOW_SUBFLOW) == 0) {
		return;
	}

	/*
	 * `flent` is a subflow, so the SRSes which refer back to it will be
	 * reached through the client's flent. Propagate the state change to all
	 * SRSes whose flowtrees use this flow entry.
	 */
	const mac_client_impl_t *mcip = (mac_client_impl_t *)flent->fe_mcip;
	if (mcip == NULL) {
		return;
	}

	const flow_entry_t *client = mcip->mci_flent;

	for (uint16_t i = 0; i < client->fe_rx_srs_cnt; i++) {
		mac_soft_ring_set_t *root_srs = client->fe_rx_srs[i];
		mac_srs_update_bw_for_tree(client->fe_rx_srs[i], flent,
		    &flent->fe_rx_bw, enable);
	}
	if (client->fe_tx_srs != NULL) {
		mac_srs_update_bw_for_tree(client->fe_tx_srs, flent,
		    &flent->fe_tx_bw, enable);
	}
}

#define	ALL_DLS_DEBUG	(SRST_DLS_BYPASS_V4 | SRST_DLS_BYPASS_V6)

/*
 * Returns SRS flags representing the DLS bypass state of a MAC client. These
 * are used to easily show that a complete Rx SRS is performing DLS bypass.
 */
static mac_soft_ring_set_type_t
mac_client_srs_debug_flags(const mac_client_impl_t *mcip)
{
	mac_soft_ring_set_type_t debug_flags = 0;
	if (mcip->mci_v4_fastpath.mdrx != NULL) {
		debug_flags |= SRST_DLS_BYPASS_V4;
	}
	if (mcip->mci_v6_fastpath.mdrx != NULL) {
		debug_flags |= SRST_DLS_BYPASS_V6;
	}
	return (debug_flags);
}

/*
 * Destroy the baked flowtree and all logical SRSes attached to a complete SRS.
 */
static void
mac_srs_destroy_flowtree(mac_soft_ring_set_t *srs)
{
	VERIFY(srs->srs_mcip == NULL ||
	    mac_perim_held((mac_handle_t)srs->srs_mcip->mci_mip));
	VERIFY(MUTEX_HELD(&srs->srs_lock));
	VERIFY(!mac_srs_is_logical(srs));
	VERIFY(SRS_QUIESCED(srs));
	VERIFY(rw_write_held(&srs->srs_logical_lock));

	if (srs->srs_flowtree.ftb_subtree == NULL) {
		VERIFY3P(srs->srs_logical_next, ==, NULL);
		VERIFY3P(srs->srs_flowtree.ftb_scratch.fts_chains, ==, NULL);
		VERIFY3P(srs->srs_flowtree.ftb_scratch.fts_bw_refund, ==, NULL);
		return;
	}

	/*
	 * srs_logical_next *may* be NULL here, if all nodes in the flow tree
	 * correspond to drop actions.
	 */
	mac_flow_baked_tree_destroy(&srs->srs_flowtree);
	mac_soft_ring_set_t *child = srs->srs_logical_next;
	while (child != NULL) {
		mac_soft_ring_set_t *next = child->srs_logical_next;
		mac_srs_free(child);
		child = next;
	}
	srs->srs_logical_next = NULL;
}

/*
 * Destroy the exsting flowtree on `srs` and replace it with a new baked tree
 * built from `ft`.
 */
static void
mac_srs_rebuild_flowtree(mac_soft_ring_set_t *srs, const flow_tree_node_t *ft,
    const mac_soft_ring_set_type_t debug_flags)
{
	VERIFY3P(srs, !=, NULL);
	VERIFY(!mac_srs_is_logical(srs));

	rw_enter(&srs->srs_logical_lock, RW_WRITER);
	mutex_enter(&srs->srs_lock);
	mac_srs_destroy_flowtree(srs);
	srs->srs_type &= ~ALL_DLS_DEBUG;
	srs->srs_type |= debug_flags;
	VERIFY0(mac_flow_baked_tree_create(ft, srs));
	mutex_exit(&srs->srs_lock);
	rw_exit(&srs->srs_logical_lock);
}

/*
 * Destroy and rebuild the flowtree on every complete SRS belonging to `mcip`
 * in response to the addition/removal of a flow.
 */
void
mac_client_rebuild_flowtrees(mac_client_impl_t *mcip, const bool do_tx)
{
	flow_entry_t		*flent = mcip->mci_flent;
	mac_impl_t		*mip = mcip->mci_mip;
	uint16_t		rx_srs_cnt = flent->fe_rx_srs_cnt;

	/*
	 * Replicate the subflow table onto all spots required by the current
	 * DLS bypass configuration.
	 */
	mac_update_subflow_flowtree(mcip);

	const mac_soft_ring_set_type_t debug_flags =
	    mac_client_srs_debug_flags(mcip);

	VERIFY(mac_perim_held((mac_handle_t)mip));
	VERIFY0(debug_flags & ~ALL_DLS_DEBUG);

	for (uint16_t i = 0; i < rx_srs_cnt; i++) {
		mac_soft_ring_set_t *srs = flent->fe_rx_srs[i];
		mac_srs_rebuild_flowtree(srs, mcip->mci_rx_flow_tree,
		    debug_flags);

		/*
		 * Register all newly created softrings on logical SRSes with
		 * their clients, free of all locks save for the MAC perimeter.
		 *
		 * As in mac_fanout_setup(), holding the MAC perimeter
		 * guarantees the list of logical SRSes is stable.
		 */
		for (mac_soft_ring_set_t *curr = srs->srs_logical_next;
		    curr != NULL; curr = curr->srs_logical_next) {
			mac_srs_notify_add(curr, 0);
		}
	}

	if (do_tx && flent->fe_tx_srs != NULL) {
		mac_srs_rebuild_flowtree(flent->fe_tx_srs,
		    mcip->mci_tx_flow_tree, 0);
	}
}

/*
 * Destroy the flowtree on every complete SRS in a client.
 */
void
mac_client_destroy_flowtrees(mac_client_impl_t *mcip)
{
	flow_entry_t		*flent = mcip->mci_flent;
	mac_impl_t		*mip = mcip->mci_mip;
	uint16_t		rx_srs_cnt = flent->fe_rx_srs_cnt;

	VERIFY(mac_perim_held((mac_handle_t)mip));

	for (uint16_t i = 0; i < rx_srs_cnt; i++) {
		mac_soft_ring_set_t *srs = flent->fe_rx_srs[i];
		VERIFY3P(srs, !=, NULL);
		rw_enter(&srs->srs_logical_lock, RW_WRITER);
		mutex_enter(&srs->srs_lock);
		mac_srs_destroy_flowtree(srs);
		mutex_exit(&srs->srs_lock);
		rw_exit(&srs->srs_logical_lock);
	}
}

static void
mac_srs_update_fanout_list(mac_soft_ring_set_t *mac_srs)
{
	uint32_t count = 0;

	mac_soft_ring_t *softring = mac_srs->srs_soft_ring_head;
	if (softring == NULL) {
		VERIFY0(mac_srs->srs_soft_ring_count);
		return;
	}

	mutex_enter(&mac_srs->srs_lock);
	if ((mac_srs->srs_type & SRST_TX) != 0) {
		mac_srs->srs_type &= ~SRST_NO_SOFT_RINGS;
	}
	mutex_exit(&mac_srs->srs_lock);

	while (softring != NULL) {
		mac_srs->srs_soft_rings[count++] = softring;
		softring = softring->s_ring_next;
	}

	/*
	 * Complete Tx SRSes are the only case requiring adjustment here.
	 *
	 * `SRST_NO_SOFT_RINGS` is a static property of Rx SRSes, and determines
	 * their processing model. Adjust this only on Tx SRSes, where its
	 * meaning is something of a debug flag.
	 *
	 * An initialised Rx SRS will always have at least one soft
	 * ring to allow traffic to be dropped off, and logical Tx SRSes
	 * *must* be FORWARD|NO_SOFT_RINGS.
	 */
	if (!mac_srs_is_logical(mac_srs) && mac_srs_is_tx(mac_srs)) {
		if (MAC_TX_SOFT_RINGS(mac_srs)) {
			mac_srs->srs_type &= ~SRST_NO_SOFT_RINGS;
		} else {
			mac_srs->srs_type |= SRST_NO_SOFT_RINGS;
		}
	}

	VERIFY3U(mac_srs->srs_soft_ring_count, ==, count);
}

/*
 * SRS/softring action which discards any packets it receives.
 */
static void
mac_rx_discard(void *arg1 __unused, mac_resource_handle_t mrh __unused,
    mblk_t *mp_chain, mac_header_info_t *arg3 __unused)
{
	freemsgchain(mp_chain);
}

/*
 * Return the action that packets should be subject to on this Rx SRS (either
 * directly or via some layers of delegation).
 *
 * This action is guaranteed to have `MFA_FLAGS_ACTION` set.
 */
static const flow_action_impl_t *
mac_srs_rx_action(const mac_soft_ring_set_t *srs)
{
	VERIFY(!mac_srs_is_tx(srs));
	flow_entry_t *flent = (srs->srs_rx.sr_act_as != NULL) ?
	    srs->srs_rx.sr_act_as :
	    srs->srs_flent;
	VERIFY3U(flent->fe_action.fai_flags & MFA_FLAGS_ACTION, !=, 0);

	return (&flent->fe_action);
}

/*
 * Create a softring as part of an SRS, then inform registered clients of its
 * arrival.
 */
static void
mac_srs_create_rx_softring(uint16_t id, pri_t pri, mac_client_impl_t *mcip,
    mac_soft_ring_set_t *mac_srs, processorid_t cpuid)
{
	VERIFY(MUTEX_HELD(&cpu_lock));

	const flow_action_impl_t *act = mac_srs_rx_action(mac_srs);
	const bool process_packet = (act->fai_flags & MFA_FLAGS_ACTION) != 0;
	const mac_direct_rx_t rx_func = process_packet ? act->fai_rx_fn :
	    mac_rx_discard;
	void *x_arg1 = process_packet ? act->fai_rx_arg : NULL;

	mac_soft_ring_create_rx(id, mac_soft_ring_worker_wait, pri, mcip,
	    mac_srs, cpuid, rx_func, x_arg1);
}

/*
 * Inform a client that all softrings after from_index are newly added.
 */
static void
mac_srs_notify_add(mac_soft_ring_set_t *mac_srs, uint16_t from_index)
{
	VERIFY(!mac_srs_is_tx(mac_srs));
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));
	VERIFY(!MUTEX_HELD(&cpu_lock));
	VERIFY(!MUTEX_HELD(&mac_srs->srs_lock));

	if (mac_srs->srs_soft_ring_count == 0 ||
	    (mac_srs->srs_type & SRST_FORWARD) != 0)
		return;

	const flow_action_impl_t *act = mac_srs_rx_action(mac_srs);
	const bool notify_upstack = (act->fai_flags & MFA_FLAGS_RESOURCE) != 0;

	if (!notify_upstack)
		return;

	VERIFY3P(act->fai_resource.mrc_add, !=, NULL);
	VERIFY3P(act->fai_resource.mrc_arg, !=, NULL);

	mac_rx_fifo_t mrf = {
		.mrf_type = MAC_RX_FIFO,
		.mrf_ops = &mac_soft_ring_ops,
		.mrf_valid = 0,
		.mrf_flow_priority = mac_srs->srs_pri,

		/* mrf_arg and mrf_cpu_id will be filled in per-soft-ring. */
		.mrf_arg = NULL,
		.mrf_cpu_id = -1,
	};

	for (uint16_t i = from_index; i < mac_srs->srs_soft_ring_count; i++) {
		mac_soft_ring_t *softring = mac_srs->srs_soft_rings[i];

		/* This should only be called on *new softrings*. */
		VERIFY3P(softring->s_ring_rx_arg2, ==, NULL);

		/*
		 * Our goal is to call mrc_add() holding nothing but the MAC
		 * perimeter. If mac_srs_cpu_setup() is triggered, it can
		 * swap s_ring_cpuid with s_ring_cpuid_save using srs_lock
		 * for protection, but will never *change* this value. We can
		 * thus tell the client what CPU we believe we are bound to,
		 * and it may save this information until the CPU is brought
		 * online again.
		 */
		mutex_enter(&mac_srs->srs_lock);
		processorid_t cpuid = (softring->s_ring_cpuid != -1) ?
		    softring->s_ring_cpuid : softring->s_ring_cpuid_save;
		mutex_exit(&mac_srs->srs_lock);

		mrf.mrf_arg = (mac_rx_fifo_handle_t)softring;
		mrf.mrf_cpu_id = cpuid;

		softring->s_ring_rx_arg2 = act->fai_resource.mrc_add(
		    act->fai_resource.mrc_arg, (mac_resource_t *)&mrf);

		if (softring->s_ring_rx_arg2 != NULL) {
			mutex_enter(&softring->s_ring_lock);
			softring->s_ring_state |= ST_RING_POLLABLE;
			mutex_exit(&softring->s_ring_lock);
		}
	}
}

/*
 * Update clients about the current CPU binding of all softrings they know of.
 */
static void
mac_srs_notify_rebind(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(!mac_srs_is_tx(mac_srs));
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));
	VERIFY(!MUTEX_HELD(&cpu_lock));
	VERIFY(!MUTEX_HELD(&mac_srs->srs_lock));

	const flow_action_impl_t *act = mac_srs_rx_action(mac_srs);
	const bool notify_upstack = (act->fai_flags & MFA_FLAGS_RESOURCE) != 0;

	if (!notify_upstack)
		return;

	VERIFY3P(act->fai_resource.mrc_bind, !=, NULL);
	VERIFY3P(act->fai_resource.mrc_arg, !=, NULL);

	for (uint16_t i = 0; i < mac_srs->srs_soft_ring_count; i++) {
		const mac_soft_ring_t *softring = mac_srs->srs_soft_rings[i];

		/*
		 * See mac_srs_notify_add() for the rationale here.
		 */
		mutex_enter(&mac_srs->srs_lock);
		processorid_t cpuid = (softring->s_ring_cpuid != -1) ?
		    softring->s_ring_cpuid : softring->s_ring_cpuid_save;
		mutex_exit(&mac_srs->srs_lock);

		/*
		 * Only tell the client to rebind if we have a bound thread
		 * and the client already knows about this resource.
		 */
		if (cpuid == -1 || softring->s_ring_rx_arg2 == NULL)
			continue;

		act->fai_resource.mrc_bind(act->fai_resource.mrc_arg,
		    softring->s_ring_rx_arg2, cpuid);
	}
}

/*
 * This routine associates a CPU or a set of CPU to process incoming
 * traffic from a mac client. If multiple CPUs are specified, then
 * so many soft rings are created with each soft ring worker thread
 * bound to a CPU in the set. Each soft ring in turn will be
 * associated with an squeue and the squeue will be moved to the
 * same CPU as that of the soft ring's.
 */
static void
mac_srs_fanout_modify(mac_client_impl_t *mcip,
    mac_soft_ring_set_t *mac_rx_srs, mac_soft_ring_set_t *mac_tx_srs)
{
	/* New request */
	mac_cpus_t *srs_cpu = &mac_rx_srs->srs_cpu;
	VERIFY3U(srs_cpu->mc_rx_fanout_cnt, <=,
	    MAX(MAX_SR_FANOUT, MAX_RINGS_PER_GROUP));
	const bool is_logical = mac_srs_is_logical(mac_rx_srs);

	/*
	 * A forwarding SRS will never have any softrings.
	 */
	if ((mac_rx_srs->srs_type & SRST_FORWARD) != 0) {
		VERIFY(is_logical);
		return;
	}

	const uint16_t new_fanout_cnt = (uint16_t)srs_cpu->mc_rx_fanout_cnt;
	/* How many are present right now? */
	const uint16_t srings_present = mac_rx_srs->srs_soft_ring_count;

	/* fanout state is REINIT. Set it back to INIT */
	VERIFY3U(mac_rx_srs->srs_fanout_state, ==, SRS_FANOUT_REINIT);
	mac_rx_srs->srs_fanout_state = SRS_FANOUT_INIT;

	/*
	 * If the soft ring count is decreasing, inform upstack clients (IP,
	 * etc.) that these softrings are going away.
	 *
	 * Only the MAC perimeter is held for this call.
	 */
	for (uint16_t i = new_fanout_cnt; i < srings_present; i++) {
		mac_soft_ring_signal_client(mac_rx_srs->srs_soft_rings[i],
		    SRS_CONDEMNED);
	}

	mac_soft_ring_set_t *parent = mac_rx_srs->srs_complete_parent;

	/*
	 * We deliberately take srs_logical_lock on only the logical SRSes,
	 * _after_ modifying the fanout of the complete Rx SRS. Per-fanout-lane
	 * kstats live on the softrings of the complete SRS, and require a
	 * readlock on the logicals when requested. This ordering ensures kstat
	 * destruction can proceed, otherwise a kstat read could come in between
	 * taking the write lock and destroying the softring.
	 *
	 * We don't need this lock on the Tx SRS (if present) since a reinit
	 * does not alter anything to do with its flowtree or sofrting count.
	 */
	if (parent != NULL)
		rw_enter(&parent->srs_logical_lock, RW_WRITER);

	mutex_enter(&cpu_lock);
	if (new_fanout_cnt > srings_present) {
		/* soft rings increased */
		for (uint16_t i = srings_present; i < new_fanout_cnt; i++) {
			/*
			 * Create the protocol softrings and set the
			 * DLS bypass where possible.
			 */
			mac_srs_create_rx_softring(i, mac_rx_srs->srs_pri, mcip,
			    mac_rx_srs, -1);
		}
		mac_srs_update_fanout_list(mac_rx_srs);
	} else if (new_fanout_cnt < srings_present) {
		/* soft rings decreased */
		for (uint16_t i = new_fanout_cnt; i < srings_present; i++) {
			mac_soft_ring_t *softring =
			    mac_rx_srs->srs_soft_rings[i];
			mac_soft_ring_remove(mac_rx_srs, softring);
		}
		mac_srs_update_fanout_list(mac_rx_srs);
	}

	VERIFY3U(new_fanout_cnt, ==, mac_rx_srs->srs_soft_ring_count);
	for (uint16_t i = 0; i < mac_rx_srs->srs_soft_ring_count; i++) {
		mac_soft_ring_t *softring = mac_rx_srs->srs_soft_rings[i];
		const processorid_t cpuid = srs_cpu->mc_rx_fanout_cpus[i];

		/*
		 * If the bind request fails, then we _should_ unbind the
		 * softring and instruct the client to do the same. IP's squeues
		 * don't implement a ip_squeue_bind_ring function or similar.
		 * However, mac_soft_ring_bind will keep the original binding
		 * in place on an error, so it's valid to not tell the client
		 * because nothing has changed about the mapping. This will
		 * result in us renotifying the client that it is still bound
		 * to the prior ring in mac_srs_notify_rebind().
		 *
		 * Ideally, we pass a cpuid of -1 to the client on failure and
		 * us and the client both unbind the ring, but this might be
		 * hard to separate from a transient CPU offline state.
		 */
		mac_soft_ring_bind(softring, cpuid);
	}

	mac_srs_worker_bind(mac_rx_srs, srs_cpu->mc_rx_workerid);

	if (!is_logical) {
		mac_srs_poll_bind(mac_rx_srs, srs_cpu->mc_rx_pollid);
		mac_rx_srs_retarget_intr(mac_rx_srs, srs_cpu->mc_rx_intr_cpu);
	}

	/*
	 * Bind Tx srs and soft ring threads too. Let's bind tx
	 * srs to the last cpu in mrp list.
	 */
	if (mac_tx_srs != NULL) {
		BIND_TX_SRS_AND_SOFT_RINGS(mac_tx_srs, mrp);
		mac_tx_srs_retarget_intr(mac_tx_srs);
	}
	mutex_exit(&cpu_lock);

	if (parent != NULL)
		rw_exit(&parent->srs_logical_lock);

	/*
	 * Now that we have concluded all our modifications, tell the client
	 * about updated bindings for our rings, and any new rings if
	 * applicable.
	 *
	 * Again, we only hold the MAC perimeter for these updates.
	 */
	mac_srs_notify_rebind(mac_rx_srs);
	mac_srs_notify_add(mac_rx_srs, srings_present);

}

/*
 * Bind SRS threads and soft rings to CPUs/create fanout list.
 */
void
mac_srs_fanout_init(mac_client_impl_t *mcip, mac_resource_props_t *mrp,
    mac_soft_ring_set_t *mac_rx_srs, mac_soft_ring_set_t *mac_tx_srs,
    cpupart_t *cpupart)
{
	mac_cpus_t *srs_cpu = &mac_rx_srs->srs_cpu;
	VERIFY3U(srs_cpu->mc_rx_fanout_cnt, <=,
	    MAX(MAX_SR_FANOUT, MAX_RINGS_PER_GROUP));

	/*
	 * Ring count can be 0 if no fanout is required and no cpus
	 * were specified. Leave the SRS worker and poll thread
	 * unbound
	 */
	VERIFY3P(mrp, !=, NULL);
	const uint16_t soft_ring_cnt = srs_cpu->mc_rx_fanout_cnt;

	/*
	 * Remove the no soft ring flag and we will adjust it
	 * appropriately further down.
	 */
	mutex_enter(&mac_rx_srs->srs_lock);
	mac_rx_srs->srs_type &= ~SRST_NO_SOFT_RINGS;
	mutex_exit(&mac_rx_srs->srs_lock);

	VERIFY3P(mac_rx_srs->srs_soft_ring_head, ==, NULL);
	VERIFY(!mac_srs_is_logical(mac_rx_srs));
	VERIFY(mac_tx_srs == NULL || !mac_srs_is_logical(mac_tx_srs));

	VERIFY3U(mac_rx_srs->srs_fanout_state, ==, SRS_FANOUT_UNINIT);
	mac_rx_srs->srs_fanout_state = SRS_FANOUT_INIT;

	/* Step 1: bind cpu contains cpu list where threads need to bind */
	mutex_enter(&cpu_lock);
	if (soft_ring_cnt > 0) {
		for (uint16_t i = 0; i < soft_ring_cnt; i++) {
			processorid_t cpuid = srs_cpu->mc_rx_fanout_cpus[i];
			mac_srs_create_rx_softring(i, mac_rx_srs->srs_pri, mcip,
			    mac_rx_srs, cpuid);
		}
		mac_srs_worker_bind(mac_rx_srs, srs_cpu->mc_rx_workerid);
		mac_srs_poll_bind(mac_rx_srs, srs_cpu->mc_rx_pollid);
		mac_rx_srs_retarget_intr(mac_rx_srs,
		    srs_cpu->mc_rx_intr_cpu);
		/*
		 * Bind Tx srs and soft ring threads too.
		 * Let's bind tx srs to the last cpu in
		 * mrp list.
		 */
		if (mac_tx_srs != NULL) {
			BIND_TX_SRS_AND_SOFT_RINGS(mac_tx_srs, mrp);
			mac_tx_srs_retarget_intr(mac_tx_srs);
		}
	} else {
		processorid_t cpuid = mac_next_bind_cpu(cpupart);
		mac_srs_create_rx_softring(0, mac_rx_srs->srs_pri, mcip,
		    mac_rx_srs, cpuid);
		mac_srs_worker_bind(mac_rx_srs, mrp->mrp_rx_workerid);
		mac_srs_poll_bind(mac_rx_srs, mrp->mrp_rx_pollid);
	}
	mutex_exit(&cpu_lock);

	mac_srs_update_fanout_list(mac_rx_srs);
}

/*
 * Bind SRS threads and soft rings to CPUs/create fanout list.
 */
void
mac_srs_fanout_init_logical(mac_client_impl_t *mcip, mac_resource_props_t *mrp,
    mac_soft_ring_set_t *logical_srs, cpupart_t *cpupart)
{
	VERIFY3P(mrp, !=, NULL);
	VERIFY3P(logical_srs, !=, NULL);
	VERIFY(mac_srs_is_logical(logical_srs));

	mac_cpus_t *srs_cpu = &logical_srs->srs_cpu;

	VERIFY3P(logical_srs->srs_soft_ring_head, ==, NULL);

	VERIFY3U(logical_srs->srs_fanout_state, ==, SRS_FANOUT_UNINIT);
	logical_srs->srs_fanout_state = SRS_FANOUT_INIT;

	const bool is_tx = mac_srs_is_tx(logical_srs);
	const bool is_forward = (logical_srs->srs_type & SRST_FORWARD) != 0;
	const processorid_t worker_cpu = is_tx ? srs_cpu->mc_tx_fanout_cpus[0] :
	    mrp->mrp_rx_workerid;

	mutex_enter(&cpu_lock);
	if (is_tx || is_forward) {
		/*
		 * Tx logicals *must* forward to the underlying MCIP, since it
		 * gates access to the rings or underlying client.
		 */
		VERIFY(is_forward);
		goto alldone;
	}

	/*
	 * `mac_flow_baked_tree_create` will have adjusted the CPU binding for
	 * the case `soft_ring_cnt == 0` from the parent SRS to be present
	 * in `mrp`.
	 */
	uint16_t soft_ring_cnt = srs_cpu->mc_rx_fanout_cnt;
	VERIFY3U(soft_ring_cnt, >, 0);
	VERIFY3U(srs_cpu->mc_rx_fanout_cnt, <=,
	    MAX(MAX_SR_FANOUT, MAX_RINGS_PER_GROUP));

	for (uint16_t i = 0; i < soft_ring_cnt; i++) {
		const processorid_t cpuid = srs_cpu->mc_rx_fanout_cpus[i];
		mac_srs_create_rx_softring(i, logical_srs->srs_pri, mcip,
		    logical_srs, cpuid);
	}

	mutex_enter(&logical_srs->srs_lock);
	logical_srs->srs_type &= ~SRST_NO_SOFT_RINGS;
	mutex_exit(&logical_srs->srs_lock);

alldone:
	mac_srs_worker_bind(logical_srs, worker_cpu);
	mutex_exit(&cpu_lock);

	mac_srs_update_fanout_list(logical_srs);
}

/*
 * Calls mac_srs_fanout_init() or modify() depending upon whether
 * the SRS is getting initialized or re-initialized.
 */
void
mac_fanout_setup(mac_client_impl_t *mcip, flow_entry_t *flent,
    mac_resource_props_t *mrp, cpupart_t *cpupart)
{
	VERIFY(mac_perim_held((mac_handle_t)mcip->mci_mip));

	/*
	 * Aggr ports do not have SRSes. This function should never be
	 * called on an aggr port.
	 */
	VERIFY3U((mcip->mci_state_flags & MCIS_IS_AGGR_PORT), ==, 0);

	/*
	 * Set up the fanout on the tx side only once, with the
	 * first rx SRS. The CPU binding, fanout, and bandwidth
	 * criteria are common to both RX and TX, so
	 * initializing them together avoids redundant code.
	 */
	const uint16_t rx_srs_cnt = flent->fe_rx_srs_cnt;

	if ((mrp->mrp_mask & MRP_CPUS_USERSPEC) != 0) {
		mac_flow_user_cpu_init(flent, mrp);
	} else {
		mac_flow_cpu_init(flent, cpupart);
	}

	/*
	 * Set up fanout for both SW (0th SRS) and HW classified
	 * SRS (the rest of Rx SRSs in flent).
	 */
	for (uint16_t i = 0; i < rx_srs_cnt; i++) {
		mac_soft_ring_set_t *mac_rx_srs = flent->fe_rx_srs[i];
		mac_soft_ring_set_t *mac_tx_srs = NULL;
		if (i == 0) {
			mac_tx_srs = flent->fe_tx_srs;
			mrp->mrp_rx_fanout_cnt =
			    mac_rx_srs->srs_cpu.mc_rx_fanout_cnt;
		}

		VERIFY(!mac_srs_is_logical(mac_rx_srs));
		switch (mac_rx_srs->srs_fanout_state) {
		case SRS_FANOUT_UNINIT:
			mac_srs_fanout_init(mcip, mrp, mac_rx_srs, mac_tx_srs,
			    cpupart);
			rw_enter(&mac_rx_srs->srs_logical_lock, RW_WRITER);
			VERIFY0(mac_flow_baked_tree_create(
			    mcip->mci_rx_flow_tree, mac_rx_srs));
			rw_exit(&mac_rx_srs->srs_logical_lock);

			/*
			 * We don't take srs_logical_lock because we need to
			 * guarantee nothing is held other than the MAC
			 * perimeter when calling clients. The MAC perimeter
			 * guarantees no one else will mutate this list.
			 */
			for (mac_soft_ring_set_t *curr = mac_rx_srs;
			    curr != NULL; curr = curr->srs_logical_next) {
				mac_srs_notify_add(curr, 0);
			}

			if (mac_tx_srs != NULL) {
				rw_enter(&mac_tx_srs->srs_logical_lock,
				    RW_WRITER);
				VERIFY0(mac_flow_baked_tree_create(
				    mcip->mci_tx_flow_tree, mac_tx_srs));
				rw_exit(&mac_tx_srs->srs_logical_lock);
			}
			break;
		case SRS_FANOUT_INIT:
			break;
		case SRS_FANOUT_REINIT:
			mac_rx_srs_quiesce(mac_rx_srs, SRS_QUIESCE);
			mac_srs_fanout_modify(mcip, mac_rx_srs, mac_tx_srs);

			/*
			 * As above, we don't take srs_logical_lock. We
			 * take a write within mac_srs_fanout_modify() so that
			 * we can perform all client notification outside of
			 * this lock and cpu_lock.
			 */
			for (mac_soft_ring_set_t *curr =
			    mac_rx_srs->srs_logical_next; curr != NULL;
			    curr = curr->srs_logical_next) {
				/*
				 * This always copies the bindings of `mac_srs`.
				 * Not all flows will want to copy these,
				 * particularly user flows.
				 *
				 * When finishing per-flow CPU binding and
				 * priority assignment, this blueprint should be
				 * a property of the SRS.
				 */
				bcopy(&mac_rx_srs->srs_cpu, &curr->srs_cpu,
				    sizeof (mac_cpus_t));
				bcopy(curr->srs_cpu.mc_rx_fanout_cpus,
				    curr->srs_cpu.mc_cpus,
				    sizeof (curr->srs_cpu.mc_cpus));
				curr->srs_cpu.mc_ncpus =
				    curr->srs_cpu.mc_rx_fanout_cnt;
				curr->srs_cpu.mc_rx_intr_cpu = -1;
				mac_srs_fanout_modify(mcip, curr, NULL);
			}

			mac_rx_srs_restart(mac_rx_srs);
			break;
		default:
			VERIFY3U(mac_rx_srs->srs_fanout_state, <=,
			    SRS_FANOUT_REINIT);
			break;
		}
	}
}

static mac_soft_ring_set_t *
mac_srs_create_rx(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t srs_type, mac_ring_t *ring)
{
	VERIFY(mcip != NULL);
	VERIFY(flent != NULL);
	VERIFY3U(srs_type & (SRST_TX | SRST_LOGICAL), ==, 0);
	struct mac_srs_create_params p = { .msc_ty = SCT_RX };
	p.msc_rx.ring = ring;
	return (mac_srs_create(mcip, flent, srs_type, &p));
}

static mac_soft_ring_set_t *
mac_srs_create_tx(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t srs_type)
{
	VERIFY(mcip != NULL);
	VERIFY(flent != NULL);
	VERIFY3U(srs_type & (SRST_TX | SRST_LOGICAL), ==, 0);
	const struct mac_srs_create_params p = { .msc_ty = SCT_TX };
	return (mac_srs_create(mcip, flent, srs_type | SRST_TX, &p));
}

static mac_soft_ring_set_t *
mac_srs_create_rx_logical(flow_entry_t *flent, flow_entry_t *act_as,
    mac_soft_ring_set_t *entry_srs, mac_soft_ring_set_t *give_to,
    mac_bw_ctl_t **bw_list, size_t bw_list_len)
{
	VERIFY(flent != NULL);
	VERIFY(entry_srs != NULL);
	VERIFY(bw_list != NULL);
	VERIFY3U(bw_list_len, >, 0);

	struct mac_srs_create_params p = { .msc_ty = SCT_LOGICAL };
	p.msc_logical.head_srs = entry_srs;
	p.msc_logical.bw_list = bw_list;
	p.msc_logical.bw_list_len = bw_list_len;
	p.msc_logical.act_as = act_as;
	p.msc_logical.give_to = give_to;

	/*
	 * We aren't passing SRST_FLOW, so this SRS always takes MCIP's
	 * priority.
	 *
	 * Plumbing of priorities and custom CPU bindings in the flow tree
	 * is not yet functional.
	 */
	return (mac_srs_create(entry_srs->srs_mcip, flent, SRST_LOGICAL, &p));
}

static mac_soft_ring_set_t *
mac_srs_create_tx_logical(flow_entry_t *flent, mac_soft_ring_set_t *entry_srs,
    mac_bw_ctl_t **bw_list, size_t bw_list_len)
{
	VERIFY(flent != NULL);
	VERIFY(entry_srs != NULL);
	VERIFY(bw_list != NULL);
	VERIFY3U(bw_list_len, >, 0);

	struct mac_srs_create_params p = { .msc_ty = SCT_LOGICAL };
	p.msc_logical.head_srs = entry_srs;
	p.msc_logical.bw_list = bw_list;
	p.msc_logical.bw_list_len = bw_list_len;
	p.msc_logical.act_as = NULL;
	p.msc_logical.give_to = entry_srs;

	return (mac_srs_create(entry_srs->srs_mcip, flent,
	    SRST_LOGICAL | SRST_TX, &p));
}

/*
 * Create a mac_soft_ring_set_t (SRS). If soft_ring_fanout_type is
 * SRST_TX, an SRS for Tx side is created. Otherwise an SRS for Rx side
 * processing is created.
 *
 * Details on Rx SRS:
 * Create a SRS and also add the necessary soft rings based on fanout type and
 * count specified.
 *
 * mac_soft_ring_fanout, mac_srs_fanout_modify (?),
 * mac_soft_ring_stop_workers, mac_soft_ring_set_destroy, etc need
 * to be heavily modified.
 */
static mac_soft_ring_set_t *
mac_srs_create(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t srs_type,
    const struct mac_srs_create_params *p)
{
	const bool is_tx_srs = (srs_type & SRST_TX) != 0;
	const bool is_logical = p->msc_ty == SCT_LOGICAL;
	mac_soft_ring_set_t *mac_srs =
	    kmem_cache_alloc(mac_srs_cache, KM_SLEEP);
	bzero(mac_srs, sizeof (mac_soft_ring_set_t));

	mutex_init(&mac_srs->srs_lock, NULL, MUTEX_DEFAULT, NULL);
	rw_init(&mac_srs->srs_logical_lock, NULL, RW_DEFAULT, NULL);

	mac_srs_rx_t *srs_rx = &mac_srs->srs_rx;

	mutex_enter(&flent->fe_lock);
	rw_enter(&flent->fe_srs_list_lock, RW_WRITER);

	mac_srs->srs_flent = flent;
	mac_srs->srs_type = (srs_type | SRST_NO_SOFT_RINGS);
	mac_srs->srs_worker_cpuid = mac_srs->srs_worker_cpuid_save = -1;
	mac_srs->srs_mcip = mcip;

	/*
	 * Get the bandwidth control structure from the flent. Get
	 * rid of any residual values in the control structure for
	 * the tx bw struct and also for the rx, if the rx srs is
	 * the 1st one being brought up (the rx bw ctl struct may
	 * be shared by multiple SRSs)
	 */
	mac_bw_ctl_t *my_bw = is_tx_srs ? &flent->fe_tx_bw : &flent->fe_rx_bw;

	/* If we're the first Rx/Tx SRS, clear the bw structure */
	size_t * const srs_kind_cnt = is_tx_srs ? &flent->fe_srs_list_tx_cnt :
	    &flent->fe_srs_list_rx_cnt;
	if (*srs_kind_cnt == 0) {
		bzero(my_bw, sizeof (*my_bw));
	}
	(*srs_kind_cnt)++;

	if (is_tx_srs) {
		if (!is_logical) {
			flent->fe_tx_srs = mac_srs;
		}
	} else {
		if (is_logical) {
			mac_srs->srs_rx.sr_act_as = p->msc_logical.act_as;
		} else  {
			/*
			 * It is better to panic here rather than just assert
			 * because on a non-debug kernel we might end up
			 * corrupting memory and making it difficult to debug.
			 */
			if (flent->fe_rx_srs_cnt >= MAX_MAC_RX_SRS) {
				panic("Array Overrun detected due to MAC client"
				    " %p having more rings than %d",
				    (void *)mcip, MAX_RINGS_PER_GROUP);
			}
			flent->fe_rx_srs[flent->fe_rx_srs_cnt] = mac_srs;
			flent->fe_rx_srs_cnt++;
		}

		srs_rx->sr_poll_cpuid = srs_rx->sr_poll_cpuid_save = -1;
	}

	if (is_logical) {
		mac_srs->srs_bw = p->msc_logical.bw_list;
		mac_srs->srs_bw_len = p->msc_logical.bw_list_len;
		mac_srs->srs_give_to = p->msc_logical.give_to;

		/*
		 * There is no ordering constraint on the logical SRSes within
		 * the list, other than a complete SRS exists and is always at
		 * the head of the list. Accordingly we can always insert the
		 * new SRS as the second node.
		 */
		mac_soft_ring_set_t *parent = p->msc_logical.head_srs;
		VERIFY3P(parent, !=, NULL);
		VERIFY(rw_write_held(&parent->srs_logical_lock));
		if (parent->srs_logical_next != NULL) {
			mac_srs->srs_logical_next = parent->srs_logical_next;
		}
		parent->srs_logical_next = mac_srs;
		mac_srs->srs_complete_parent = parent;
	} else {
		mac_srs->srs_give_to = NULL;
		mac_srs->srs_bw = kmem_zalloc(sizeof (my_bw), KM_SLEEP);
		mac_srs->srs_bw[0] = my_bw;
		mac_srs->srs_bw_len = 1;
	}

	if (mac_srs->srs_give_to != NULL) {
		mac_srs->srs_type |= SRST_FORWARD;
	} else if (!is_tx_srs && (mac_srs_rx_action(mac_srs)->fai_flags &
	    MFA_FLAGS_RESOURCE) != 0)  {
		/*
		 * If this SRS has resource binding requirements for its
		 * softrings, then we need consistent hashing based on the
		 * flow tuple.
		 */
		mac_srs->srs_type |= SRST_CLIENT_POLL;
	}

	list_insert_tail(&flent->fe_srs_list, mac_srs);

	rw_exit(&flent->fe_srs_list_lock);
	mutex_exit(&flent->fe_lock);

	mac_srs_fanout_list_alloc(mac_srs);

	/*
	 * For a flow we use the underlying MAC client's priority range with
	 * the priority value to find an absolute priority value. For a MAC
	 * client we use the MAC client's maximum priority as the value.
	 */
	mac_resource_props_t *mrp = &flent->fe_effective_props;
	if ((mac_srs->srs_type & SRST_FLOW) != 0) {
		mac_srs->srs_pri = FLOW_PRIORITY(mcip->mci_min_pri,
		    mcip->mci_max_pri, mrp->mrp_priority);
	} else {
		mac_srs->srs_pri = mcip->mci_max_pri;
	}
	/*
	 * We need to insert the SRS in the global list before
	 * binding the SRS and SR threads. Otherwise there is a
	 * is a small window where the cpu reconfig callbacks
	 * may miss the SRS in the list walk and DR could fail
	 * as there are bound threads.
	 */
	mac_srs_add_glist(mac_srs);

	/* Initialize bw limit */
	if ((mrp->mrp_mask & MRP_MAXBW) != 0) {
		mutex_enter(&my_bw->mac_bw_lock);
		mac_bw_ctl_set_state(my_bw, true, mrp);
		mutex_exit(&my_bw->mac_bw_lock);
		mac_srs->srs_type |= SRST_BW_CONTROL;
	}
	mac_srs_update_drain_proc(mac_srs);

	/*
	 * We use the following policy to control Receive
	 * Side Dynamic Polling:
	 * 1) We switch to poll mode anytime the processing thread causes
	 *    a backlog to build up in SRS and its associated Soft Rings
	 *    (sr_poll_pkt_cnt > 0).
	 * 2) As long as the backlog stays under the low water mark
	 *    (sr_lowat), we poll the H/W for more packets.
	 * 3) If the backlog (sr_poll_pkt_cnt) exceeds low water mark, we
	 *    stay in poll mode but don't poll the H/W for more packets.
	 * 4) Anytime in polling mode, if we poll the H/W for packets and
	 *    find nothing plus we have an existing backlog
	 *    (sr_poll_pkt_cnt > 0), we stay in polling mode but don't poll
	 *    the H/W for packets anymore (let the polling thread go to sleep).
	 * 5) Once the backlog is relieved (packets are processed) we reenable
	 *    polling (by signalling the poll thread) only when the backlog
	 *    dips below sr_poll_thres.
	 * 6) sr_hiwat is used exclusively when we are not polling capable
	 *    and is used to decide when to drop packets so the SRS queue
	 *    length doesn't grow infinitely.
	 */
	if (!is_tx_srs) {
		srs_rx->sr_hiwat = mac_soft_ring_max_q_cnt;
		/* Low water mark needs to be less than high water mark */
		srs_rx->sr_lowat = mac_soft_ring_min_q_cnt <=
		    mac_soft_ring_max_q_cnt ? mac_soft_ring_min_q_cnt :
		    (mac_soft_ring_max_q_cnt >> 2);
		/* Poll threshold need to be half of low water mark or less */
		srs_rx->sr_poll_thres = mac_soft_ring_poll_thres <=
		    (srs_rx->sr_lowat >> 1) ? mac_soft_ring_poll_thres :
		    (srs_rx->sr_lowat >> 1);
		mac_srs->srs_type |= mac_latency_optimize ?
		    SRST_LATENCY_OPT : SRST_ENQUEUE;
	}

	/*
	 * Create the srs_worker with twice the stack of a normal kernel thread
	 * to reduce the likelihood of stack overflows in receive-side
	 * processing.  (The larger stacks are not the only precaution taken
	 * against stack overflows; see the use of mac_rx_srs_stack_needed
	 * in mac_sched.c).
	 */
	mac_srs->srs_worker = thread_create(NULL, default_stksize << 1,
	    mac_srs_worker, mac_srs, 0, &p0, TS_RUN, mac_srs->srs_pri);

	if (is_tx_srs) {
		mac_srs_tx_t *srs_tx = &mac_srs->srs_tx;

		/* Handle everything about Tx SRS and return */
		srs_tx->st_max_q_cnt = mac_tx_srs_max_q_cnt;
		srs_tx->st_hiwat =
		    (mac_tx_srs_hiwat > mac_tx_srs_max_q_cnt) ?
		    mac_tx_srs_max_q_cnt : mac_tx_srs_hiwat;
		srs_tx->st_arg1 = mcip;
		srs_tx->st_arg2 = NULL;
		goto done;
	}

	srs_rx->sr_lower_proc = mac_rx_srs_process;

	/*
	 * Allow for delivery to this SRS directly from an aggr device.
	 */
	const flow_action_impl_t *my_action =
	    (mac_srs->srs_give_to == NULL) ?
	    &flent->fe_action :
	    &mac_srs->srs_give_to->srs_flent->fe_action;
	VERIFY3U(my_action->fai_flags & MFA_FLAGS_ACTION, !=, 0);
	srs_rx->sr_func = my_action->fai_rx_fn;
	srs_rx->sr_arg1 = my_action->fai_rx_arg;

	if (!is_logical) {
		mac_ring_t *ring = p->msc_rx.ring;

		if (ring != NULL) {
			uint_t ring_info;

			/* Is the mac_srs created over the RX default group? */
			if (ring->mr_gh == (mac_group_handle_t)
			    MAC_DEFAULT_RX_GROUP(mcip->mci_mip)) {
				mac_srs->srs_type |= SRST_DEFAULT_GRP;
			}
			srs_rx->sr_ring = ring;
			ring->mr_srs = mac_srs;
			ring->mr_classify_type = MAC_HW_CLASSIFIER;
			ring->mr_flag |= MR_INCIPIENT;

			const bool mi_can_poll =
			    (mcip->mci_mip->mi_state_flags &
			    MIS_POLL_DISABLE) == 0;
			if (mi_can_poll && mac_poll_enable) {
				mac_srs->srs_state |= SRS_POLLING_CAPAB;
			}

			srs_rx->sr_poll_thr = thread_create(NULL, 0,
			    mac_rx_srs_poll_ring, mac_srs, 0, &p0, TS_RUN,
			    mac_srs->srs_pri);
			/*
			 * Some drivers require serialization and don't send
			 * packet chains in interrupt context. For such
			 * drivers, we should always queue in the soft ring
			 * so that we get a chance to switch into polling
			 * mode under backlog.
			 */
			ring_info = mac_hwring_getinfo((mac_ring_handle_t)ring);
			if (ring_info & MAC_RING_RX_ENQUEUE) {
				mac_srs->srs_type |= SRST_ENQUEUE;
			}
		}
	}
done:
	mac_srs_stat_create(mac_srs);
	return (mac_srs);
}

/*
 * Change a group from h/w to s/w classification.
 */
void
mac_rx_switch_grp_to_sw(mac_group_t *group)
{
	mac_ring_t		*ring;
	mac_soft_ring_set_t	*mac_srs;

	for (ring = group->mrg_rings; ring != NULL; ring = ring->mr_next) {
		if (ring->mr_classify_type == MAC_HW_CLASSIFIER) {
			/*
			 * Remove the SRS associated with the HW ring.
			 * As a result, polling will be disabled.
			 */
			mac_srs = ring->mr_srs;
			VERIFY(mac_srs != NULL);
			mac_rx_srs_remove(mac_srs);
			ring->mr_srs = NULL;
		}

		if (ring->mr_state != MR_INUSE)
			(void) mac_start_ring(ring);

		/*
		 * We need to perform SW classification
		 * for packets landing in these rings
		 */
		ring->mr_flag = 0;
		ring->mr_classify_type = MAC_SW_CLASSIFIER;
	}
}

/*
 * Create the Rx SRS for S/W classifier and for each ring in the
 * group (if exclusive group). Also create the Tx SRS.
 */
void
mac_srs_group_setup(mac_client_impl_t *mcip, flow_entry_t *flent,
    uint32_t link_type)
{
	cpupart_t		*cpupart;
	mac_resource_props_t	*mrp = MCIP_RESOURCE_PROPS(mcip);
	mac_resource_props_t	*emrp = MCIP_EFFECTIVE_PROPS(mcip);
	boolean_t		use_default = B_FALSE;

	mac_rx_srs_group_setup(mcip, flent, link_type);
	mac_tx_srs_group_setup(mcip, flent, link_type);

	/* Aggr ports don't have SRSes; thus there is no soft ring fanout. */
	if ((mcip->mci_state_flags & MCIS_IS_AGGR_PORT) != 0)
		return;

	pool_lock();
	cpupart = mac_pset_find(mrp, &use_default);
	mac_fanout_setup(mcip, flent, MCIP_RESOURCE_PROPS(mcip), cpupart);
	mac_set_pool_effective(use_default, cpupart, mrp, emrp);
	pool_unlock();
}

/*
 * Set up the Rx SRSes. If there is no group associated with the
 * client, then only setup SW classification. If the client has
 * exlusive (MAC_GROUP_STATE_RESERVED) use of the group, then create an
 * SRS for each HW ring. If the client is sharing a group, then make
 * sure to teardown the HW SRSes.
 */
void
mac_rx_srs_group_setup(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t link_type)
{
	mac_impl_t		*mip = mcip->mci_mip;
	mac_soft_ring_set_t	*mac_srs;
	mac_ring_t		*ring;
	mac_group_t		*rx_group = flent->fe_rx_ring_group;
	boolean_t		no_unicast;

	/*
	 * If this is an an aggr port, then don't setup Rx SRS and Rx
	 * soft rings as they won't be used. However, we still need to
	 * start the rings to receive data on them.
	 */
	if (mcip->mci_state_flags & MCIS_IS_AGGR_PORT) {
		if (rx_group == NULL)
			return;

		for (ring = rx_group->mrg_rings; ring != NULL;
		    ring = ring->mr_next) {
			if (ring->mr_state != MR_INUSE)
				(void) mac_start_ring(ring);
		}

		return;
	}

	/*
	 * Aggr ports should never have SRSes.
	 */
	VERIFY3U((mcip->mci_state_flags & MCIS_IS_AGGR_PORT), ==, 0);

	no_unicast = (mcip->mci_state_flags & MCIS_NO_UNICAST_ADDR) != 0;

	/* Create the SRS for SW classification if none exists */
	if (flent->fe_rx_srs[0] == NULL) {
		VERIFY0(flent->fe_rx_srs_cnt);
		mac_srs = mac_srs_create_rx(mcip, flent, link_type, NULL);
		mutex_enter(&flent->fe_lock);
		flent->fe_cb_fn = (flow_fn_t)mac_srs->srs_rx.sr_lower_proc;
		flent->fe_cb_arg1 = (void *)mip;
		flent->fe_cb_arg2 = (void *)mac_srs;
		mutex_exit(&flent->fe_lock);
	}

	if (rx_group == NULL)
		return;

	/*
	 * If the group is marked RESERVED then setup an SRS and
	 * fanout for each HW ring.
	 */
	switch (rx_group->mrg_state) {
	case MAC_GROUP_STATE_RESERVED:
		for (ring = rx_group->mrg_rings; ring != NULL;
		    ring = ring->mr_next) {
			uint16_t vid = i_mac_flow_vid(mcip->mci_flent);

			switch (ring->mr_state) {
			case MR_INUSE:
			case MR_FREE:
				if (ring->mr_srs != NULL)
					break;
				if (ring->mr_state != MR_INUSE)
					(void) mac_start_ring(ring);

				/*
				 * If a client requires SW VLAN
				 * filtering or has no unicast address
				 * then we don't create any HW ring
				 * SRSes.
				 */
				if ((!MAC_GROUP_HW_VLAN(rx_group) &&
				    vid != VLAN_ID_NONE) || no_unicast)
					break;

				/*
				 * When a client has exclusive use of
				 * a group, and that group's traffic
				 * is fully HW classified, we create
				 * an SRS for each HW ring in order to
				 * make use of dynamic polling of said
				 * HW rings.
				 */
				mac_srs = mac_srs_create_rx(mcip, flent,
				    link_type, ring);
				break;
			default:
				cmn_err(CE_PANIC,
				    "srs_setup: mcip = %p "
				    "trying to add UNKNOWN ring = %p\n",
				    (void *)mcip, (void *)ring);
				break;
			}
		}
		break;
	case MAC_GROUP_STATE_SHARED:
		/*
		 * When a group is shared by multiple clients, we must
		 * use SW classifiction to ensure packets are
		 * delivered to the correct client.
		 */
		mac_rx_switch_grp_to_sw(rx_group);
		break;
	default:
		ASSERT(B_FALSE);
		break;
	}
}

/*
 * Set up the TX SRS.
 */
void
mac_tx_srs_group_setup(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t link_type)
{
	/*
	 * If this is an exclusive client (e.g. an aggr port), then
	 * don't setup Tx SRS and Tx soft rings as they won't be used.
	 * However, we still need to start the rings to send data
	 * across them.
	 */
	if (mcip->mci_state_flags & MCIS_EXCLUSIVE) {
		mac_ring_t		*ring;
		mac_group_t		*grp;

		grp = (mac_group_t *)flent->fe_tx_ring_group;

		if (grp == NULL)
			return;

		for (ring = grp->mrg_rings; ring != NULL;
		    ring = ring->mr_next) {
			if (ring->mr_state != MR_INUSE)
				(void) mac_start_ring(ring);
		}

		return;
	}

	/*
	 * Aggr ports should never have SRSes.
	 */
	ASSERT3U((mcip->mci_state_flags & MCIS_IS_AGGR_PORT), ==, 0);

	if (flent->fe_tx_srs == NULL) {
		(void) mac_srs_create_tx(mcip, flent, link_type);
	}

	mac_tx_srs_setup(mcip, flent);
}

/*
 * Teardown all the Rx SRSes. Unless hwonly is set, then only teardown
 * the Rx HW SRSes and leave the SW SRS alone. The hwonly flag is set
 * when we wish to move a MAC client from one group to another. In
 * that case, we need to release the current HW SRSes but keep the SW
 * SRS for continued traffic classifiction.
 */
void
mac_rx_srs_group_teardown(flow_entry_t *flent, boolean_t hwonly)
{
	mac_soft_ring_set_t	*mac_srs;
	int			i;
	int			count = flent->fe_rx_srs_cnt;

	for (i = 0; i < count; i++) {
		if (i == 0 && hwonly)
			continue;
		mac_srs = flent->fe_rx_srs[i];
		mac_rx_srs_quiesce(mac_srs, SRS_CONDEMNED);
		mac_srs_free(mac_srs);
		flent->fe_rx_srs[i] = NULL;
		flent->fe_rx_srs_cnt--;
	}

	/*
	 * If we are only tearing down the HW SRSes then there must be
	 * one SRS left for SW classification. Otherwise we are tearing
	 * down both HW and SW and there should be no SRSes left.
	 */
	if (hwonly)
		VERIFY3U(flent->fe_rx_srs_cnt, ==, 1);
	else
		VERIFY0(flent->fe_rx_srs_cnt);
}

/*
 * Remove the TX SRS.
 */
void
mac_tx_srs_group_teardown(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t link_type)
{
	mac_soft_ring_set_t *tx_srs = flent->fe_tx_srs;

	if (tx_srs == NULL)
		return;

	mac_srs_tx_t *tx = &tx_srs->srs_tx;
	switch (link_type) {
	case SRST_FLOW:
		/*
		 * For flows, we need to work with passed
		 * flent to find the Rx/Tx SRS.
		 */
		mac_tx_srs_quiesce(tx_srs, SRS_CONDEMNED, false);
		break;
	case SRST_LINK:
		mac_tx_client_condemn((mac_client_handle_t)mcip);
		if (tx->st_arg2 != NULL) {
			VERIFY(mac_srs_is_tx(tx_srs));
			/*
			 * The ring itself will be stopped when
			 * we release the group or in the
			 * mac_datapath_teardown (for the default
			 * group)
			 */
			tx->st_arg2 = NULL;
		}
		break;
	default:
		ASSERT(B_FALSE);
		break;
	}
	mac_srs_free(tx_srs);
	flent->fe_tx_srs = NULL;
}

/*
 * This is the group state machine.
 *
 * The state of an Rx group is given by
 * the following table. The default group and its rings are started in
 * mac_start itself and the default group stays in SHARED state until
 * mac_stop at which time the group and rings are stopped and and it
 * reverts to the Registered state.
 *
 * Typically this function is called on a group after adding or removing a
 * client from it, to find out what should be the new state of the group.
 * If the new state is RESERVED, then the client that owns this group
 * exclusively is also returned. Note that adding or removing a client from
 * a group could also impact the default group and the caller needs to
 * evaluate the effect on the default group.
 *
 * Group type		# of clients	mi_nactiveclients	Group State
 *			in the group
 *
 * Non-default		0		N.A.			REGISTERED
 * Non-default		1		N.A.			RESERVED
 *
 * Default		0		N.A.			SHARED
 * Default		1		1			RESERVED
 * Default		1		> 1			SHARED
 * Default		> 1		N.A.			SHARED
 *
 * For a TX group, the following is the state table.
 *
 * Group type		# of clients	Group State
 *			in the group
 *
 * Non-default		0		REGISTERED
 * Non-default		1		RESERVED
 *
 * Default		0		REGISTERED
 * Default		1		RESERVED
 * Default		> 1		SHARED
 */
mac_group_state_t
mac_group_next_state(mac_group_t *grp, mac_client_impl_t **group_only_mcip,
    mac_group_t *defgrp, boolean_t rx_group)
{
	mac_impl_t		*mip = (mac_impl_t *)grp->mrg_mh;

	*group_only_mcip = NULL;

	/* Non-default group */

	if (grp != defgrp) {
		if (MAC_GROUP_NO_CLIENT(grp))
			return (MAC_GROUP_STATE_REGISTERED);

		*group_only_mcip = MAC_GROUP_ONLY_CLIENT(grp);
		if (*group_only_mcip != NULL)
			return (MAC_GROUP_STATE_RESERVED);

		return (MAC_GROUP_STATE_SHARED);
	}

	/* Default group */

	if (MAC_GROUP_NO_CLIENT(grp)) {
		if (rx_group)
			return (MAC_GROUP_STATE_SHARED);
		else
			return (MAC_GROUP_STATE_REGISTERED);
	}
	*group_only_mcip = MAC_GROUP_ONLY_CLIENT(grp);
	if (*group_only_mcip == NULL)
		return (MAC_GROUP_STATE_SHARED);

	if (rx_group && mip->mi_nactiveclients != 1)
		return (MAC_GROUP_STATE_SHARED);

	VERIFY3P(*group_only_mcip, !=, NULL);
	return (MAC_GROUP_STATE_RESERVED);
}

/*
 * OVERVIEW NOTES FOR DATAPATH
 * ===========================
 *
 * Create an SRS and setup the corresponding flow function and args.
 * Add a classification rule for the flow specified by 'flent' and program
 * the hardware classifier when applicable.
 *
 * Rx ring assignment, SRS, polling and B/W enforcement
 * ----------------------------------------------------
 *
 * We try to use H/W classification on NIC and assign traffic to a
 * MAC address to a particular Rx ring. There is a 1-1 mapping
 * between a SRS and a Rx ring. The SRS (short for soft ring set)
 * dynamically switches the underlying Rx ring between interrupt
 * and polling mode and enforces any specified B/W control.
 *
 * There is always a SRS created and tied to each H/W and S/W rule.
 * Whenever we create a H/W rule, we always add the the same rule to
 * S/W classifier and tie a SRS to it.
 *
 * In case a B/W control is specified, it is broken into bytes
 * per ticks and as soon as the quota for a tick is exhausted,
 * the underlying Rx ring is forced into poll mode for remaining
 * tick. The SRS poll thread only polls for bytes that are
 * allowed to come in the SRS. We typically let 2x the configured
 * B/W worth of packets to come in the SRS (to prevent unnecessary
 * drops due to bursts) but only process the specified amount.
 *
 * A Link (primary NIC, VNIC, VLAN or aggr) can have 1 or more
 * Rx rings (and corresponding SRSes) assigned to it. The SRS
 * in turn has softrings to do software based fanout. In case the NIC
 * has no Rx rings, we do S/W classification to the respective SRS.
 * The S/W classification rule is always set up and ready. This
 * allows the MAC layer to reassign Rx rings whenever needed
 * but packets still continue to flow via the default path and
 * getting S/W classified to correct SRS.
 *
 * When NICs and VNICs are plumbed, today we set up classification
 * flows for IPv4/v6 TCP and UDP traffic when DLS sets up its fastpath
 * capabilities. For each flow, we set up a _logical_ SRS on each ring's
 * SRS with the same degree of software fanout. These have actions which
 * forward packets straight to IP, and allow for IP to poll the softrings
 * of the SRS (but not the underlying ring or SRS itself).
 *
 * In future we will want to push some combination of the flows we have
 * been informed of down to individual rings on the NIC, based on the
 * classification capabilities of the underlying device. Whether we want
 * to do so for the DLS bypass flows in addition to user flows is an
 * open question (e.g., we could dedicate a ring and complete SRSes to
 * IPv4 TCP traffic etc.). In such a case we could allow clients to
 * poll the NIC directly.
 *
 * H/W and S/W based fanout and multiple Rx rings per Link
 * -------------------------------------------------------
 *
 * In case, fanout is requested (or determined automatically based
 * on Link speed and processor speed), we try to assign multiple
 * Rx rings per Link with their respective SRS. In this case
 * the NIC should be capable of fanning out incoming packets between
 * the assigned Rx rings (H/W based fanout). All the SRS
 * individually switch their Rx ring between interrupt and polling
 * mode but share a common B/W control counter in case of Link
 * level B/W is specified.
 *
 * If S/W based fanout is specified in lieu of H/W based fanout,
 * the Link SRS creates the specified number of softrings for
 * each protocol (TCP, UDP, OTH). Incoming packets are fanned
 * out to the correct softring based on their protocol and
 * protocol specific hash function.
 *
 * Primary and non primary MAC clients
 * -----------------------------------
 *
 * The NICs, VNICs, Vlans, and Aggrs are typically termed as Links
 * and are a Layer 2 construct.
 *
 * Primary NIC:
 *	The Link that owns the primary MAC address and typically
 *	is used as the data NIC in non virtualized cases. As such
 *	H/W resources are preferentially given to primary NIC. As
 *	far as code is concerned, there is no difference in the
 *	primary NIC vs VNICs. They are all treated as Links.
 *	At the very first call to mac_unicast_add() we program the S/W
 *	classifier for the primary MAC address, get a soft ring set
 *	(and soft rings based on 'ip_soft_ring_cnt')
 *	and a Rx ring assigned for polling to get enabled.
 *	When IP get plumbed and negotiates polling, we can
 *	let squeue do the polling on TCP softring.
 *
 * VNICs:
 *	Same as any other Link. As long as the H/W resource assignments
 *	are equal, the data path and setup for all Links is same.
 *
 * Flows:
 *	Can be configured on Links. Flows on a link are assembled
 *	together into a tree structure, allowing us to combine
 *	action specifiers, bandwidth controls. and CPU/priority
 *	allocations when any combination of flows applies to
 *	traffic. Flows typically deal with layer 3 and above and
 *	create an SRS for each node of the flow tree.
 *
 * By the time mac_datapath_setup() completes, we already have the
 * soft rings set, Rx rings, soft rings, etc figured out and both H/W
 * and S/W classifiers programmed. IP is not plumbed yet (and might
 * never be for Virtual Machines guest OS path). When IP is plumbed
 * (for both NIC and VNIC), we do a capability negotiation for polling
 * and upcall functions etc.
 *
 * Rx ring Assignement NOTES
 * -------------------------
 *
 * For NICs which have only 1 Rx ring (we treat NICs with no Rx rings
 * as NIC with a single default ring), we assign the only ring to
 * primary Link. The primary Link SRS can do polling on it as long as
 * it is the only link in use and we compare the MAC address for unicast
 * packets before accepting an incoming packet (there is no need for S/W
 * classification in this case). We disable polling on the only ring the
 * moment 2nd link gets created (the polling remains enabled even though
 * there are broadcast and * multicast flows created).
 *
 * If the NIC has more than 1 Rx ring, we assign the default ring (the
 * 1st ring) to deal with broadcast, multicast and traffic for other
 * NICs which needs S/W classification. We assign the primary mac
 * addresses to another ring by specifying a classification rule for
 * primary unicast MAC address to the selected ring. The primary Link
 * (and its SRS) can continue to poll the assigned Rx ring at all times
 * independently.
 *
 * For clients that don't have MAC address, but want to receive and
 * transmit packets (e.g, bpf, gvrp etc.), we need to setup the datapath.
 * For such clients (identified by the MCIS_NO_UNICAST_ADDR flag) we
 * always give the default group and use software classification (i.e.
 * even if this is the only client in the default group, we will
 * leave group as shared).
 */

int
mac_datapath_setup(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t link_type)
{
	mac_impl_t		*mip = mcip->mci_mip;
	mac_group_t		*rgroup = NULL;
	mac_group_t		*tgroup = NULL;
	mac_group_t		*default_rgroup;
	mac_group_t		*default_tgroup;
	int			err;
	uint16_t		vid;
	uint8_t			*mac_addr;
	mac_group_state_t	next_state;
	mac_client_impl_t	*group_only_mcip;
	mac_resource_props_t	*mrp = MCIP_RESOURCE_PROPS(mcip);
	mac_resource_props_t	*emrp = MCIP_EFFECTIVE_PROPS(mcip);
	boolean_t		rxhw;
	boolean_t		txhw;
	boolean_t		use_default = B_FALSE;
	cpupart_t		*cpupart;
	boolean_t		no_unicast;
	boolean_t		isprimary = flent->fe_type & FLOW_PRIMARY_MAC;
	mac_client_impl_t	*reloc_pmcip = NULL;
	boolean_t		use_hw;

	ASSERT(MAC_PERIM_HELD((mac_handle_t)mip));

	switch (link_type) {
	case SRST_FLOW:
		mac_srs_group_setup(mcip, flent, link_type);
		return (0);

	case SRST_LINK:
		no_unicast = mcip->mci_state_flags & MCIS_NO_UNICAST_ADDR;
		mac_addr = flent->fe_flow_desc.fd_dst_mac;

		/* Default RX group */
		default_rgroup = MAC_DEFAULT_RX_GROUP(mip);

		/* Default TX group */
		default_tgroup = MAC_DEFAULT_TX_GROUP(mip);

		if (no_unicast) {
			rgroup = default_rgroup;
			tgroup = default_tgroup;
			goto grp_found;
		}
		rxhw = (mrp->mrp_mask & MRP_RX_RINGS) &&
		    (mrp->mrp_nrxrings > 0 ||
		    (mrp->mrp_mask & MRP_RXRINGS_UNSPEC));
		txhw = (mrp->mrp_mask & MRP_TX_RINGS) &&
		    (mrp->mrp_ntxrings > 0 ||
		    (mrp->mrp_mask & MRP_TXRINGS_UNSPEC));

		/*
		 * All the rings initially belong to the default group
		 * under dynamic grouping. The primary client uses the
		 * default group when it is the only client. The
		 * default group is also used as the destination for
		 * all multicast and broadcast traffic of all clients.
		 * Therefore, the primary client loses its ability to
		 * poll the softrings on addition of a second client.
		 * To avoid a performance penalty, MAC will move the
		 * primary client to a dedicated group when it can.
		 *
		 * When using static grouping, the primary client
		 * begins life on a non-default group. There is
		 * no moving needed upon addition of a second client.
		 */
		if (!isprimary && mip->mi_nactiveclients == 2 &&
		    (group_only_mcip = mac_primary_client_handle(mip)) !=
		    NULL && mip->mi_rx_group_type == MAC_GROUP_TYPE_DYNAMIC) {
			reloc_pmcip = mac_check_primary_relocation(
			    group_only_mcip, rxhw);
		}

		/*
		 * Check to see if we can get an exclusive group for
		 * this mac address or if there already exists a
		 * group that has this mac address (case of VLANs).
		 * If no groups are available, use the default group.
		 */
		rgroup = mac_reserve_rx_group(mcip, mac_addr, B_FALSE);
		if (rgroup == NULL && rxhw) {
			err = ENOSPC;
			goto setup_failed;
		} else if (rgroup == NULL) {
			rgroup = default_rgroup;
		}

		/*
		 * If we are adding a second client to a
		 * non-default group then we need to move the
		 * existing client to the default group and
		 * add the new client to the default group as
		 * well.
		 */
		if (rgroup != default_rgroup &&
		    rgroup->mrg_state == MAC_GROUP_STATE_RESERVED) {
			group_only_mcip = MAC_GROUP_ONLY_CLIENT(rgroup);
			err = mac_rx_switch_group(group_only_mcip, rgroup,
			    default_rgroup);

			if (err != 0)
				goto setup_failed;

			rgroup = default_rgroup;
		}

		/*
		 * Check to see if we can get an exclusive group for
		 * this mac client. If no groups are available, use
		 * the default group.
		 */
		tgroup = mac_reserve_tx_group(mcip, B_FALSE);
		if (tgroup == NULL && txhw) {
			if (rgroup != NULL && rgroup != default_rgroup)
				mac_release_rx_group(mcip, rgroup);
			err = ENOSPC;
			goto setup_failed;
		} else if (tgroup == NULL) {
			tgroup = default_tgroup;
		}

		/*
		 * Some NICs don't support any Rx rings, so there may not
		 * even be a default group.
		 */
	grp_found:
		if (rgroup != NULL) {
			if (rgroup != default_rgroup &&
			    MAC_GROUP_NO_CLIENT(rgroup) &&
			    (rxhw || mcip->mci_share != 0)) {
				MAC_RX_GRP_RESERVED(mip);
				if (mip->mi_rx_group_type ==
				    MAC_GROUP_TYPE_DYNAMIC) {
					MAC_RX_RING_RESERVED(mip,
					    rgroup->mrg_cur_count);
				}
			}

			flent->fe_rx_ring_group = rgroup;
			/*
			 * Add the client to the group and update the
			 * group's state. If rgroup != default_group
			 * then the rgroup should only ever have one
			 * client and be in the RESERVED state. But no
			 * matter what, the default_rgroup will enter
			 * the SHARED state since it has to receive
			 * all broadcast and multicast traffic. This
			 * case is handled later in the function.
			 */
			mac_group_add_client(rgroup, mcip);
			next_state = mac_group_next_state(rgroup,
			    &group_only_mcip, default_rgroup, B_TRUE);
			mac_set_group_state(rgroup, next_state);
		}

		if (tgroup != NULL) {
			if (tgroup != default_tgroup &&
			    MAC_GROUP_NO_CLIENT(tgroup) &&
			    (txhw || mcip->mci_share != 0)) {
				MAC_TX_GRP_RESERVED(mip);
				if (mip->mi_tx_group_type ==
				    MAC_GROUP_TYPE_DYNAMIC) {
					MAC_TX_RING_RESERVED(mip,
					    tgroup->mrg_cur_count);
				}
			}
			flent->fe_tx_ring_group = tgroup;
			mac_group_add_client(tgroup, mcip);
			next_state = mac_group_next_state(tgroup,
			    &group_only_mcip, default_tgroup, B_FALSE);
			tgroup->mrg_state = next_state;
		}

		/* We are setting up minimal datapath only */
		if (no_unicast) {
			mac_srs_group_setup(mcip, flent, link_type);
			break;
		}

		/* Program software classification. */
		if ((err = mac_flow_add(mip->mi_flow_tab, flent)) != 0)
			goto setup_failed;

		/* Program hardware classification. */
		vid = i_mac_flow_vid(flent);
		use_hw = (mcip->mci_state_flags & MCIS_UNICAST_HW) != 0;
		err = mac_add_macaddr_vlan(mip, rgroup, mac_addr, vid, use_hw);

		if (err != 0)
			goto setup_failed;

		mcip->mci_unicast = mac_find_macaddr(mip, mac_addr);
		VERIFY(mcip->mci_unicast != NULL);
		if (vid != VLAN_ID_NONE) {
			flent->fe_ft_match.mfm_type = MFM_ALL;
			flent->fe_ft_match.mfm_list =
			    mac_flow_match_list_create(2);

			mac_flow_match_list_t *list =
			    flent->fe_ft_match.mfm_list;
			list->mfml_match[0].mfm_type = MFM_L2_DST;
			bcopy(&mcip->mci_unicast->ma_addr,
			    list->mfml_match[0].mfm_l2addr, ETHERADDRL);
			list->mfml_match[1].mfm_type = MFM_L2_VID;
			list->mfml_match[1].mfm_vid = vid;
		} else {
			flent->fe_ft_match.mfm_type = MFM_L2_DST;
			bcopy(&mcip->mci_unicast->ma_addr,
			    flent->fe_ft_match.mfm_l2addr, ETHERADDRL);
		}

		/*
		 * Setup the Rx and Tx SRSes. If the client has a
		 * reserved group, then mac_srs_group_setup() creates
		 * the required SRSes for the HW rings. If we have a
		 * shared group, mac_srs_group_setup() dismantles the
		 * HW SRSes of the previously exclusive group.
		 */
		mac_srs_group_setup(mcip, flent, link_type);

		/* (Re)init the v6 token & local addr used by link protection */
		mac_protect_update_mac_token(mcip);
		break;

	default:
		ASSERT(B_FALSE);
		break;
	}

	/*
	 * All broadcast and multicast traffic is received only on the default
	 * group. If we have setup the datapath for a non-default group above
	 * then move the default group to shared state to allow distribution of
	 * incoming broadcast traffic to the other groups and dismantle the
	 * SRSes over the default group.
	 */
	if (rgroup != NULL) {
		if (rgroup != default_rgroup) {
			if (default_rgroup->mrg_state ==
			    MAC_GROUP_STATE_RESERVED) {
				group_only_mcip = MAC_GROUP_ONLY_CLIENT(
				    default_rgroup);
				ASSERT(group_only_mcip != NULL &&
				    mip->mi_nactiveclients > 1);

				mac_set_group_state(default_rgroup,
				    MAC_GROUP_STATE_SHARED);
				mac_rx_srs_group_setup(group_only_mcip,
				    group_only_mcip->mci_flent, SRST_LINK);
				pool_lock();
				cpupart = mac_pset_find(mrp, &use_default);
				mac_fanout_setup(group_only_mcip,
				    group_only_mcip->mci_flent,
				    MCIP_RESOURCE_PROPS(group_only_mcip),
				    cpupart);
				mac_set_pool_effective(use_default, cpupart,
				    mrp, emrp);
				pool_unlock();
			}
			ASSERT(default_rgroup->mrg_state ==
			    MAC_GROUP_STATE_SHARED);
		}

		/*
		 * A VLAN MAC client on a reserved group still
		 * requires SW classification if the MAC doesn't
		 * provide VLAN HW filtering.
		 *
		 * Clients with no unicast address also require SW
		 * classification.
		 */
		if (rgroup->mrg_state == MAC_GROUP_STATE_RESERVED &&
		    ((!MAC_GROUP_HW_VLAN(rgroup) && vid != VLAN_ID_NONE) ||
		    no_unicast)) {
			mac_rx_switch_grp_to_sw(rgroup);
		}

	}

	mac_set_rings_effective(mcip);
	return (0);

setup_failed:
	/* Switch the primary back to default group */
	if (reloc_pmcip != NULL) {
		(void) mac_rx_switch_group(reloc_pmcip,
		    reloc_pmcip->mci_flent->fe_rx_ring_group, default_rgroup);
	}
	mac_datapath_teardown(mcip, flent, link_type);
	return (err);
}

void
mac_datapath_teardown(mac_client_impl_t *mcip, flow_entry_t *flent,
    const mac_soft_ring_set_type_t link_type)
{
	mac_impl_t		*mip = mcip->mci_mip;
	mac_group_t		*group = NULL;
	mac_client_impl_t	*grp_only_mcip;
	flow_entry_t		*group_only_flent;
	mac_group_t		*default_group;
	boolean_t		check_default_group = B_FALSE;
	mac_group_state_t	next_state;
	mac_resource_props_t	*mrp = MCIP_RESOURCE_PROPS(mcip);
	uint16_t		vid;

	ASSERT(MAC_PERIM_HELD((mac_handle_t)mip));

	switch (link_type) {
	case SRST_FLOW:
		mac_rx_srs_group_teardown(flent, B_FALSE);
		mac_tx_srs_group_teardown(mcip, flent, SRST_FLOW);
		return;

	case SRST_LINK:
		/* Stop sending packets */
		mac_tx_client_block(mcip);
		group = flent->fe_rx_ring_group;
		vid = i_mac_flow_vid(flent);

		/*
		 * Stop the packet flow from the hardware by disabling
		 * any hardware filters assigned to this client.
		 */
		if (mcip->mci_unicast != NULL) {
			int err;

			err = mac_remove_macaddr_vlan(mcip->mci_unicast, vid);

			if (err != 0) {
				cmn_err(CE_WARN, "%s: failed to remove a MAC HW"
				    " filters because of error 0x%x",
				    mip->mi_name, err);
			}

			mcip->mci_unicast = NULL;
		}

		/* Stop the packets coming from the S/W classifier */
		mac_flow_remove(mip->mi_flow_tab, flent, B_FALSE);
		mac_flow_wait(flent, FLOW_DRIVER_UPCALL);

		/* Quiesce and destroy all the SRSes. */
		mac_rx_srs_group_teardown(flent, B_FALSE);
		mac_tx_srs_group_teardown(mcip, flent, SRST_LINK);

		ASSERT3P(mcip->mci_flent, ==, flent);
		ASSERT3P(flent->fe_next, ==, NULL);

		/*
		 * Release our hold on the group as well. We need
		 * to check if the shared group has only one client
		 * left who can use it exclusively. Also, if we
		 * were the last client, release the group.
		 */
		default_group = MAC_DEFAULT_RX_GROUP(mip);
		if (group != NULL) {
			mac_group_remove_client(group, mcip);
			next_state = mac_group_next_state(group,
			    &grp_only_mcip, default_group, B_TRUE);

			if (next_state == MAC_GROUP_STATE_RESERVED) {
				/*
				 * Only one client left on this RX group.
				 */
				VERIFY(grp_only_mcip != NULL);
				mac_set_group_state(group,
				    MAC_GROUP_STATE_RESERVED);
				group_only_flent = grp_only_mcip->mci_flent;

				/*
				 * The only remaining client has exclusive
				 * access on the group. Allow it to
				 * dynamically poll the H/W rings etc.
				 */
				mac_rx_srs_group_setup(grp_only_mcip,
				    group_only_flent, SRST_LINK);
				mac_fanout_setup(grp_only_mcip,
				    group_only_flent,
				    MCIP_RESOURCE_PROPS(grp_only_mcip), NULL);
				mac_rx_group_unmark(group, MR_INCIPIENT);
				mac_set_rings_effective(grp_only_mcip);
			} else if (next_state == MAC_GROUP_STATE_REGISTERED) {
				/*
				 * This is a non-default group being freed up.
				 * We need to reevaluate the default group
				 * to see if the primary client can get
				 * exclusive access to the default group.
				 */
				VERIFY3P(group, !=, MAC_DEFAULT_RX_GROUP(mip));
				if (mrp->mrp_mask & MRP_RX_RINGS) {
					MAC_RX_GRP_RELEASED(mip);
					if (mip->mi_rx_group_type ==
					    MAC_GROUP_TYPE_DYNAMIC) {
						MAC_RX_RING_RELEASED(mip,
						    group->mrg_cur_count);
					}
				}
				mac_release_rx_group(mcip, group);
				mac_set_group_state(group,
				    MAC_GROUP_STATE_REGISTERED);
				check_default_group = B_TRUE;
			} else {
				VERIFY3S(next_state, ==,
				    MAC_GROUP_STATE_SHARED);
				mac_set_group_state(group,
				    MAC_GROUP_STATE_SHARED);
				mac_rx_group_unmark(group, MR_CONDEMNED);
			}
			flent->fe_rx_ring_group = NULL;
		}
		/*
		 * Remove the client from the TX group. Additionally, if
		 * this a non-default group, then we also need to release
		 * the group.
		 */
		group = flent->fe_tx_ring_group;
		default_group = MAC_DEFAULT_TX_GROUP(mip);
		if (group != NULL) {
			mac_group_remove_client(group, mcip);
			next_state = mac_group_next_state(group,
			    &grp_only_mcip, default_group, B_FALSE);
			if (next_state == MAC_GROUP_STATE_REGISTERED) {
				if (group != default_group) {
					if (mrp->mrp_mask & MRP_TX_RINGS) {
						MAC_TX_GRP_RELEASED(mip);
						if (mip->mi_tx_group_type ==
						    MAC_GROUP_TYPE_DYNAMIC) {
							MAC_TX_RING_RELEASED(
							    mip, group->
							    mrg_cur_count);
						}
					}
					mac_release_tx_group(mcip, group);
					/*
					 * If the default group is reserved,
					 * then we need to set the effective
					 * rings as we would have given
					 * back some rings when the group
					 * was released
					 */
					if (mip->mi_tx_group_type ==
					    MAC_GROUP_TYPE_DYNAMIC &&
					    default_group->mrg_state ==
					    MAC_GROUP_STATE_RESERVED) {
						grp_only_mcip =
						    MAC_GROUP_ONLY_CLIENT
						    (default_group);
						mac_set_rings_effective(
						    grp_only_mcip);
					}
				} else {
					mac_ring_t	*ring;
					int		cnt;
					int		ringcnt;

					/*
					 * Stop all the rings except the
					 * default ring.
					 */
					ringcnt = group->mrg_cur_count;
					ring = group->mrg_rings;
					for (cnt = 0; cnt < ringcnt; cnt++) {
						if (ring->mr_state ==
						    MR_INUSE && ring !=
						    (mac_ring_t *)
						    mip->mi_default_tx_ring) {
							mac_stop_ring(ring);
							ring->mr_flag = 0;
						}
						ring = ring->mr_next;
					}
				}
			} else if (next_state == MAC_GROUP_STATE_RESERVED) {
				mac_set_rings_effective(grp_only_mcip);
			}
			flent->fe_tx_ring_group = NULL;
			group->mrg_state = next_state;
		}
		break;
	default:
		ASSERT(B_FALSE);
		break;
	}

	/*
	 * The mac client using the default group gets exclusive access to the
	 * default group if and only if it is the sole client on the entire
	 * mip. If so set the group state to reserved, and set up the SRSes
	 * over the default group.
	 */
	if (check_default_group) {
		default_group = MAC_DEFAULT_RX_GROUP(mip);
		VERIFY3S(default_group->mrg_state, ==, MAC_GROUP_STATE_SHARED);
		next_state = mac_group_next_state(default_group,
		    &grp_only_mcip, default_group, B_TRUE);
		if (next_state == MAC_GROUP_STATE_RESERVED) {
			VERIFY(grp_only_mcip != NULL);
			VERIFY3U(mip->mi_nactiveclients, ==, 1);
			mac_set_group_state(default_group,
			    MAC_GROUP_STATE_RESERVED);
			mac_rx_srs_group_setup(grp_only_mcip,
			    grp_only_mcip->mci_flent, SRST_LINK);
			mac_fanout_setup(grp_only_mcip,
			    grp_only_mcip->mci_flent,
			    MCIP_RESOURCE_PROPS(grp_only_mcip), NULL);
			mac_rx_group_unmark(default_group, MR_INCIPIENT);
			mac_set_rings_effective(grp_only_mcip);
		}
	}

	/*
	 * If the primary is the only one left and the MAC supports
	 * dynamic grouping, we need to see if the primary needs to
	 * be moved to the default group so that it can use all the
	 * H/W rings.
	 */
	if (!(flent->fe_type & FLOW_PRIMARY_MAC) &&
	    mip->mi_nactiveclients == 1 &&
	    mip->mi_rx_group_type == MAC_GROUP_TYPE_DYNAMIC) {
		default_group = MAC_DEFAULT_RX_GROUP(mip);
		grp_only_mcip = mac_primary_client_handle(mip);
		if (grp_only_mcip == NULL)
			return;
		group_only_flent = grp_only_mcip->mci_flent;
		mrp = MCIP_RESOURCE_PROPS(grp_only_mcip);
		/*
		 * If the primary has an explicit property set, leave it
		 * alone.
		 */
		if (mrp->mrp_mask & MRP_RX_RINGS)
			return;
		/*
		 * Switch the primary to the default group.
		 */
		(void) mac_rx_switch_group(grp_only_mcip,
		    group_only_flent->fe_rx_ring_group, default_group);
	}
}

/* DATAPATH TEAR DOWN ROUTINES (SRS and FANOUT teardown) */

static void
mac_srs_fanout_list_free(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(mac_srs->srs_soft_rings != NULL);

	if (mac_srs_is_tx(mac_srs)) {
		mac_srs_tx_t *tx = &mac_srs->srs_tx;
		kmem_free(mac_srs->srs_soft_rings,
		    sizeof (mac_soft_ring_t *) * MAX_RINGS_PER_GROUP);
		if (tx->st_soft_rings != NULL) {
			kmem_free(tx->st_soft_rings,
			    sizeof (mac_soft_ring_t *) * MAX_RINGS_PER_GROUP);
		}
	} else {
		kmem_free(mac_srs->srs_soft_rings,
		    sizeof (mac_soft_ring_t *) * MAX_SR_FANOUT);
	}
	mac_srs->srs_soft_rings = NULL;
}

/*
 * An RX SRS is attached to at most one mac_ring.
 * A TX SRS has no rings.
 */
static void
mac_srs_ring_free(mac_soft_ring_set_t *mac_srs)
{
	mac_client_impl_t	*mcip;
	mac_ring_t		*ring;
	flow_entry_t		*flent;

	if (mac_srs_is_tx(mac_srs)) {
		return;
	}

	ring = mac_srs->srs_rx.sr_ring;

	if (ring == NULL)
		return;

	/*
	 * Broadcast flows don't have a client impl association, but they
	 * use only soft rings.
	 */
	flent = mac_srs->srs_flent;
	mcip = flent->fe_mcip;
	VERIFY(mcip != NULL);

	ring->mr_classify_type = MAC_NO_CLASSIFIER;
	ring->mr_srs = NULL;
}

/*
 * Physical unlink and free of the data structures happen below. This is
 * driven from mac_flow_destroy(), on the last refrele of a flow.
 *
 * Assumes a full Rx srs is 1-1 mapped with a ring.
 */
void
mac_srs_free(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(mac_srs->srs_mcip == NULL ||
	    mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));
	VERIFY3U(mac_srs->srs_state & (SRS_CONDEMNED | SRS_CONDEMNED_DONE |
	    SRS_PROC | SRS_PROC_FAST), ==, SRS_CONDEMNED | SRS_CONDEMNED_DONE);

	const bool is_complete_srs = !mac_srs_is_logical(mac_srs);
	const bool is_tx = mac_srs_is_tx(mac_srs);

	mac_drop_chain(mac_srs->srs_first, "SRS free");
	mac_srs->srs_first = NULL;
	mac_srs->srs_last = NULL;
	mac_srs->srs_count = 0;
	mac_srs->srs_size = 0;

	mac_srs_ring_free(mac_srs);
	mac_srs_soft_rings_free(mac_srs);
	mac_srs_fanout_list_free(mac_srs);
	mac_srs_stat_delete(mac_srs);

	if (is_complete_srs) {
		rw_enter(&mac_srs->srs_logical_lock, RW_WRITER);
		mutex_enter(&mac_srs->srs_lock);
		mac_srs_destroy_flowtree(mac_srs);
		mutex_exit(&mac_srs->srs_lock);
		rw_exit(&mac_srs->srs_logical_lock);
	}

	if (mac_srs->srs_bw != NULL) {
		kmem_free(mac_srs->srs_bw, mac_srs->srs_bw_len *
		    sizeof (mac_bw_ctl_t *));
	}
	mac_srs->srs_bw = NULL;
	mac_srs->srs_bw_len = 0;

	/*
	 * Fold any acquired stats into the flent, and remove ourself from
	 * its overall list.
	 */
	flow_entry_t *flent = mac_srs->srs_flent;
	rw_enter(&flent->fe_srs_list_lock, RW_WRITER);
	list_remove(&flent->fe_srs_list, mac_srs);
	if (is_tx) {
		flent->fe_srs_list_tx_cnt -= 1;
		atomic_add_64(&flent->fe_match_pkts_out,
		    mac_srs->srs_match_pkts);
		atomic_add_64(&flent->fe_match_bytes_out,
		    mac_srs->srs_match_bytes);
	} else {
		flent->fe_srs_list_rx_cnt -= 1;
		atomic_add_64(&flent->fe_match_pkts_in,
		    mac_srs->srs_match_pkts);
		atomic_add_64(&flent->fe_match_bytes_in,
		    mac_srs->srs_match_bytes);
	}
	rw_exit(&flent->fe_srs_list_lock);
	mac_srs->srs_match_bytes = 0;
	mac_srs->srs_match_pkts = 0;

	rw_destroy(&mac_srs->srs_logical_lock);
	mutex_destroy(&mac_srs->srs_lock);

	kmem_cache_free(mac_srs_cache, mac_srs);
}

static void
mac_srs_soft_rings_quiesce(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_state_t s_ring_flag)
{
	mac_soft_ring_t	*softring;

	ASSERT(MUTEX_HELD(&mac_srs->srs_lock));

	mac_srs_soft_rings_signal(mac_srs, s_ring_flag);
	if (s_ring_flag == S_RING_CONDEMNED) {
		while (mac_srs->srs_soft_ring_condemned_count !=
		    mac_srs->srs_soft_ring_count)
			cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);
	} else {
		while (mac_srs->srs_soft_ring_quiesced_count !=
		    mac_srs->srs_soft_ring_count)
			cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);
	}
	mutex_exit(&mac_srs->srs_lock);

	for (softring = mac_srs->srs_soft_ring_head; softring != NULL;
	    softring = softring->s_ring_next) {
		(void) untimeout(softring->s_ring_tid);
		softring->s_ring_tid = NULL;
	}

	(void) untimeout(mac_srs->srs_tid);
	mac_srs->srs_tid = NULL;

	mutex_enter(&mac_srs->srs_lock);
}

/*
 * The block comment above mac_rx_classify_flow_state_change explains the
 * background. At this point upcalls from the driver (both hardware classified
 * and software classified) have been cut off. We now need to quiesce the
 * SRS worker, poll, and softring threads. The SRS worker thread serves as
 * the master controller. The steps involved are described below in the function
 */
void
mac_srs_worker_quiesce(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(MUTEX_HELD(&mac_srs->srs_lock));
	VERIFY((mac_srs->srs_state & (SRS_CONDEMNED | SRS_QUIESCE)) != 0);
	const boolean_t condemn = (mac_srs->srs_state & SRS_CONDEMNED) != 0;
	const mac_soft_ring_state_t s_ring_flag = condemn ?
	    S_RING_CONDEMNED : S_RING_QUIESCE;
	const mac_soft_ring_set_state_t srs_poll_wait_flag = condemn ?
	    SRS_POLL_THR_EXITED : SRS_POLL_THR_QUIESCED;

	/*
	 * In the case of Rx SRS wait till the poll thread is done.
	 */
	if (!mac_srs_is_tx(mac_srs) &&
	    mac_srs->srs_rx.sr_poll_thr != NULL) {
		while (!(mac_srs->srs_state & srs_poll_wait_flag))
			cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);

		/*
		 * Turn off polling as part of the quiesce operation.
		 */
		MAC_SRS_POLLING_OFF(mac_srs);
		mac_srs->srs_state &= ~(SRS_POLLING | SRS_GET_PKTS);
	}

	/*
	 * Then signal the soft ring worker threads to quiesce or quit
	 * as needed and then wait till that happens.
	 */
	mac_srs_soft_rings_quiesce(mac_srs, s_ring_flag);
	mac_srs->srs_state |= SRS_QUIESCE_DONE;
	if (condemn) {
		mac_srs->srs_state |= SRS_CONDEMNED_DONE;
	}

	cv_signal(&mac_srs->srs_quiesce_done_cv);
}

/*
 * Inform any upstack polling clients (SRST_CLIENT_POLL) of a change in the
 * soft rings' state.
 *
 * While we are generally willing to accept `mac_rx_fifo_t` operations on a
 * soft ring which is quiesced, the ideal pattern of use is that we tell clients
 * _before_ a quiesce/condemn begins, and _after_ a restart completes such that
 * they will only interact with rings in a running state.
 */
static void
mac_soft_ring_signal_client(mac_soft_ring_t *ringp,
    const mac_soft_ring_set_state_t srs_flag)
{
	mac_soft_ring_set_t *srs = ringp->s_ring_set;
	VERIFY(mac_perim_held((mac_handle_t)srs->srs_mcip->mci_mip));
	VERIFY(srs_flag == SRS_QUIESCE || srs_flag == SRS_RESTART ||
	    srs_flag == SRS_CONDEMNED);

	/*
	 * The flags on the SRS read here are immutable or can only be changed
	 * under quiescence, so we do not need srs_lock. The MAC perimeter
	 * suffices here.
	 */
	if (mac_srs_is_tx(srs) ||
	    (srs->srs_type & SRST_CLIENT_POLL) == 0) {
		return;
	}
	const flow_action_impl_t *act = mac_srs_rx_action(srs);
	if (act == NULL || (act->fai_flags & MFA_FLAGS_RESOURCE) == 0) {
		return;
	}

	void *rs_arg = act->fai_resource.mrc_arg;
	const mac_resource_quiesce_t quiesce_notify_fn =
	    act->fai_resource.mrc_quiesce;
	const mac_resource_restart_t restart_notify_fn =
	    act->fai_resource.mrc_restart;
	const mac_resource_remove_t remove_notify_fn =
	    act->fai_resource.mrc_remove;
	VERIFY3P(rs_arg, !=, NULL);
	VERIFY3P(quiesce_notify_fn, !=, NULL);
	VERIFY3P(restart_notify_fn, !=, NULL);
	VERIFY3P(remove_notify_fn, !=, NULL);

	mutex_enter(&ringp->s_ring_lock);
	/*
	 * If S_RING_PROC is present, one or more threads could be
	 * calling up into the client with s_ring_rx_arg2 set. Allow
	 * them to finish, so that we can alter s_ring_rx_arg2.
	 */
	mac_soft_ring_await_locked(ringp);

	mac_resource_handle_t client_cookie = ringp->s_ring_rx_arg2;
	if ((ringp->s_ring_state & ST_RING_POLLABLE) == 0) {
		VERIFY3P(client_cookie, ==, NULL);
		mutex_exit(&ringp->s_ring_lock);
		return;
	}

	VERIFY3P(client_cookie, !=, NULL);

	/*
	 * Drop the soft ring lock before calling into the client. To make a
	 * client deadlock less likely (e.g., via an attempt to poll for
	 * leftover packets), we hold *only* the MAC perimeter.
	 */
	switch (srs_flag) {
	case SRS_QUIESCE:
		mutex_exit(&ringp->s_ring_lock);
		quiesce_notify_fn(rs_arg, client_cookie);
		break;
	case SRS_RESTART:
		mutex_exit(&ringp->s_ring_lock);
		restart_notify_fn(rs_arg, client_cookie);
		break;
	case SRS_CONDEMNED:
		ringp->s_ring_rx_arg2 = NULL;
		ringp->s_ring_state &= ~ST_RING_POLLABLE;
		mutex_exit(&ringp->s_ring_lock);
		remove_notify_fn(rs_arg, client_cookie);
		break;
	default:
		mutex_exit(&ringp->s_ring_lock);
		break;
	}
}

void
mac_srs_signal_client(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t srs_flag)
{
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));
	VERIFY(srs_flag == SRS_QUIESCE || srs_flag == SRS_RESTART ||
	    srs_flag == SRS_CONDEMNED);

	/*
	 * The flags on the SRS read here are immutable or can only be changed
	 * under quiescence, so we do not need srs_lock. The MAC perimeter
	 * suffices here.
	 */
	if (mac_srs_is_tx(mac_srs) ||
	    (mac_srs->srs_type & SRST_CLIENT_POLL) == 0) {
		return;
	}

	const flow_action_impl_t *act = mac_srs_rx_action(mac_srs);
	if (act == NULL || (act->fai_flags & MFA_FLAGS_RESOURCE) == 0) {
		return;
	}

	/*
	 * We hold the mac perimeter, and thus no other thread can modify the
	 * softrings of this SRS.
	 */
	for (mac_soft_ring_t *ringp = mac_srs->srs_soft_ring_head;
	    ringp != NULL; ringp = ringp->s_ring_next) {
		mac_soft_ring_signal_client(ringp, srs_flag);
	}
}

static void
mac_srs_signal_one(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t srs_flag)
{
	if (srs_flag == SRS_CONDEMNED) {
		/*
		 * The SRS is going away. We need to unbind the SRS and SR
		 * threads before removing from the global SRS list. Otherwise
		 * there is a small window where the cpu reconfig callbacks
		 * may miss the SRS in the list walk and DR could fail since
		 * there are still bound threads.
		 */
		mac_srs_threads_unbind(mac_srs);
		mac_srs_remove_glist(mac_srs);
	}
	/*
	 * Wakeup the SRS worker and poll threads.
	 */
	mutex_enter(&mac_srs->srs_lock);
	mac_srs->srs_state |= srs_flag;
	cv_signal(&mac_srs->srs_async);
	cv_signal(&mac_srs->srs_cv);
	mutex_exit(&mac_srs->srs_lock);
}

/*
 * Wait for the worker thread of an SRS to complete a quiesce/lifecycle
 * operation and to record `srs_flag`.
 */
void
mac_srs_quiesce_wait_one(mac_soft_ring_set_t *srs,
    const mac_soft_ring_set_state_t srs_flag)
{
	VERIFY(srs_flag == SRS_QUIESCE_DONE || srs_flag == SRS_CONDEMNED_DONE ||
	    srs_flag == SRS_RESTART_DONE);
	mutex_enter(&srs->srs_lock);
	while ((srs->srs_state & srs_flag) != srs_flag) {
		cv_wait(&srs->srs_quiesce_done_cv, &srs->srs_lock);
	}
	mutex_exit(&srs->srs_lock);
}

/*
 * Signal an SRS to start a temporary quiesce, or permanent removal, or restart
 * a quiesced SRS by setting the appropriate flags and signalling the SRS worker
 * or poll thread. This function is private and is called from the higher
 * level quiesce/condemn/restart functions on the SRS.
 */
void
mac_srs_signal(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t srs_flag)
{
	mac_srs_signal_diff(mac_srs, srs_flag, srs_flag);
}

/*
 * Send different signals to a complete SRS and any logical SRSes hanging off
 * it. This allows for the logical SRSes and flow tree to be torn down while
 * keeping the root SRS intact.
 */
void
mac_srs_signal_diff(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t complete_flag,
    const mac_soft_ring_set_state_t logical_flag)
{
	mac_ring_t *ring = mac_srs->srs_rx.sr_ring;

	/*
	 * Any HW rings which could call into this SRS, if it is an Rx SRS,
	 * should be quiesced.
	 */
	VERIFY(mac_srs_is_tx(mac_srs) || ring == NULL || ring->mr_refcnt == 0);
	VERIFY(!mac_srs_is_logical(mac_srs));
	VERIFY(rw_lock_held(&mac_srs->srs_logical_lock));

	mac_srs_signal_one(mac_srs, complete_flag);

	for (mac_soft_ring_set_t *curr = mac_srs->srs_logical_next;
	    curr != NULL; curr = curr->srs_logical_next) {
		mac_srs_signal_one(curr, logical_flag);
	}
}

/*
 * In the Rx side, the quiescing is done bottom up. After the Rx upcalls
 * from the driver are done, then the Rx SRS is quiesced and only then can
 * we signal the soft rings. Thus this function can't be called arbitrarily
 * without satisfying the prerequisites. On the Tx side, the threads from
 * top need to quiesced, then the Tx SRS and only then can we signal the
 * Tx soft rings.
 */
static void
mac_srs_soft_rings_signal(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_state_t sr_flag)
{
	for (mac_soft_ring_t *softring = mac_srs->srs_soft_ring_head;
	    softring != NULL; softring = softring->s_ring_next) {
		mac_soft_ring_signal(softring, sr_flag);
	}
}

/*
 * The block comment above mac_rx_classify_flow_state_change explains the
 * background. At this point the SRS is quiesced and we need to restart the
 * SRS worker, poll, and softring threads. The SRS worker thread serves as
 * the master controller. The steps involved are described below in the function
 */
void
mac_srs_worker_restart(mac_soft_ring_set_t *mac_srs)
{
	const bool	is_tx_srs = mac_srs_is_tx(mac_srs);
	mac_srs_rx_t	*srs_rx = &mac_srs->srs_rx;

	VERIFY(MUTEX_HELD(&mac_srs->srs_lock));
	/*
	 * Only complete Rx SRSes have a poll thread assigned.
	 */
	VERIFY3U(mac_srs->srs_state & (SRS_QUIESCE_DONE | SRS_QUIESCE),
	    ==, SRS_QUIESCE_DONE | SRS_QUIESCE);
	if (!is_tx_srs && srs_rx->sr_poll_thr != NULL) {
		VERIFY3U(mac_srs->srs_state & SRS_POLL_THR_QUIESCED,
		    ==, SRS_POLL_THR_QUIESCED);
	}

	/*
	 * Signal any quiesced soft ring workers to restart and wait for
	 * the soft ring down count to come down to zero.
	 *
	 * Not all softring workers may require quiescing at this time. If MAC
	 * has added any new softrings, these will already be in an operational
	 * state. We only need to restart the remainder.
	 */
	const uint16_t to_restart = mac_srs->srs_soft_ring_quiesced_count;
	if (to_restart != 0) {
		uint16_t restarts = 0;
		for (mac_soft_ring_t *softring = mac_srs->srs_soft_ring_head;
		    softring != NULL; softring = softring->s_ring_next) {
			if (!(softring->s_ring_state & S_RING_QUIESCE))
				continue;
			VERIFY(softring->s_ring_state & S_RING_QUIESCE_DONE);
			mac_soft_ring_signal(softring, S_RING_RESTART);
			restarts++;
		}
		VERIFY3U(restarts, ==, to_restart);
		while (mac_srs->srs_soft_ring_quiesced_count != 0)
			cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);
	}

	mac_srs->srs_state &= ~(SRS_QUIESCE_DONE | SRS_QUIESCE | SRS_RESTART);
	if (!is_tx_srs && mac_srs->srs_rx.sr_poll_thr != NULL) {
		/*
		 * Signal the poll thread and ask it to restart. Wait
		 * until it actually restarts and the SRS_POLL_THR_QUIESCED flag
		 * gets cleared.
		 */
		mac_srs->srs_state |= SRS_POLL_THR_RESTART;
		cv_signal(&mac_srs->srs_cv);
		while ((mac_srs->srs_state & SRS_POLL_THR_QUIESCED) != 0) {
			cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);
		}
		VERIFY3U(mac_srs->srs_state & SRS_POLL_THR_RESTART, ==, 0);
	}
	/* Wake up any waiter waiting for the restart to complete */
	mac_srs->srs_state |= SRS_RESTART_DONE;

	cv_signal(&mac_srs->srs_quiesce_done_cv);
}

static void
mac_srs_worker_unbind(mac_soft_ring_set_t *mac_srs)
{
	mutex_enter(&mac_srs->srs_lock);
	if (!(mac_srs->srs_state & SRS_WORKER_BOUND)) {
		VERIFY3S(mac_srs->srs_worker_cpuid, ==, -1);
		mutex_exit(&mac_srs->srs_lock);
		return;
	}

	mac_srs->srs_worker_cpuid = -1;
	mac_srs->srs_state &= ~SRS_WORKER_BOUND;
	thread_affinity_clear(mac_srs->srs_worker);
	mutex_exit(&mac_srs->srs_lock);
}

static void
mac_srs_poll_unbind(mac_soft_ring_set_t *mac_srs)
{
	mac_srs_rx_t	*srs_rx = &mac_srs->srs_rx;
	VERIFY(!mac_srs_is_tx(mac_srs));
	mutex_enter(&mac_srs->srs_lock);
	if (srs_rx->sr_poll_thr == NULL ||
	    (mac_srs->srs_state & SRS_POLL_BOUND) == 0) {
		VERIFY3S(srs_rx->sr_poll_cpuid, ==, -1);
		mutex_exit(&mac_srs->srs_lock);
		return;
	}

	srs_rx->sr_poll_cpuid = -1;
	mac_srs->srs_state &= ~SRS_POLL_BOUND;
	thread_affinity_clear(srs_rx->sr_poll_thr);
	mutex_exit(&mac_srs->srs_lock);
}

static void
mac_srs_threads_unbind(mac_soft_ring_set_t *mac_srs)
{
	VERIFY(mac_perim_held((mac_handle_t)mac_srs->srs_mcip->mci_mip));

	mutex_enter(&cpu_lock);
	mac_srs_worker_unbind(mac_srs);
	if (!mac_srs_is_tx(mac_srs)) {
		mac_srs_poll_unbind(mac_srs);
	}

	for (mac_soft_ring_t *soft_ring = mac_srs->srs_soft_ring_head;
	    soft_ring != NULL; soft_ring = soft_ring->s_ring_next) {
		mac_soft_ring_unbind(soft_ring);
	}
	mutex_exit(&cpu_lock);
}

/*
 * When a CPU is going away, unbind all MAC threads which are bound
 * to that CPU. The affinity of the thread to the CPU is saved to allow
 * the thread to be rebound to the CPU if it comes back online.
 */
static void
mac_walk_srs_and_unbind(int cpuid)
{
	mac_soft_ring_set_t *mac_srs;
	mac_soft_ring_t *soft_ring;

	rw_enter(&mac_srs_g_lock, RW_READER);

	if ((mac_srs = mac_srs_g_list) == NULL)
		goto done;

	for (; mac_srs != NULL; mac_srs = mac_srs->srs_next) {
		if (mac_srs->srs_worker_cpuid == cpuid) {
			mac_srs->srs_worker_cpuid_save = cpuid;
			mac_srs_worker_unbind(mac_srs);
		}

		if (!mac_srs_is_tx(mac_srs)) {
			if (mac_srs->srs_rx.sr_poll_cpuid == cpuid) {
				mac_srs->srs_rx.sr_poll_cpuid_save = cpuid;
				mac_srs_poll_unbind(mac_srs);
			}
		}

		/* Next tackle the soft rings associated with the srs */
		mutex_enter(&mac_srs->srs_lock);
		for (soft_ring = mac_srs->srs_soft_ring_head; soft_ring != NULL;
		    soft_ring = soft_ring->s_ring_next) {
			if (soft_ring->s_ring_cpuid == cpuid) {
				soft_ring->s_ring_cpuid_save = cpuid;
				mac_soft_ring_unbind(soft_ring);
			}
		}
		mutex_exit(&mac_srs->srs_lock);
	}
done:
	rw_exit(&mac_srs_g_lock);
}

/* TX SETUP and TEARDOWN ROUTINES */

/*
 * XXXHIO need to make sure the two mac_tx_srs_{add,del}_ring()
 * handle the case where the number of rings is one. I.e. there is
 * a ring pointed to by mac_srs->srs_tx_arg2.
 */
void
mac_tx_srs_add_ring(mac_soft_ring_set_t *mac_srs, mac_ring_t *tx_ring)
{
	mac_client_impl_t *mcip = mac_srs->srs_mcip;
	uint16_t count = mac_srs->srs_soft_ring_count;

	VERIFY(mac_srs_is_tx(mac_srs));
	VERIFY((mac_srs->srs_state & SRS_QUIESCE) != 0);

	const uint_t ring_info = mac_hwring_getinfo((mac_ring_handle_t)tx_ring);
	const mac_soft_ring_state_t soft_ring_type =
	    (mac_tx_serialize || (ring_info & MAC_RING_TX_SERIALIZE) != 0) ?
	    ST_RING_WORKER_ONLY : 0;
	VERIFY(mac_soft_ring_create_tx(count, 0, soft_ring_type, maxclsyspri,
	    mcip, mac_srs, -1, tx_ring) != NULL);
	mac_srs_update_fanout_list(mac_srs);

	/*
	 * The SRS is itself quiesced, but we do not need to move the new soft
	 * ring into the same state, as clients cannot proceed through mac_tx
	 * anyway. mac_srs_worker_restart() will correctly handle a mixture of
	 * quiesced and operational softrings.
	 */
}

static void
mac_soft_ring_remove(mac_soft_ring_set_t *mac_srs, mac_soft_ring_t *softring)
{
	/*
	 * Inform upstack clients (IP, etc.) that this softring is going away.
	 */
	if (!mac_srs_is_tx(mac_srs)) {
		mac_soft_ring_signal_client(softring, SRS_CONDEMNED);
	}

	mutex_enter(&mac_srs->srs_lock);
	mac_soft_ring_signal(softring, S_RING_CONDEMNED);

	VERIFY3U(mac_srs->srs_soft_ring_count, >, 0);
	VERIFY0(mac_srs->srs_soft_ring_condemned_count);
	while (mac_srs->srs_soft_ring_condemned_count != 1) {
		cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);
	}

	if (softring == mac_srs->srs_soft_ring_head) {
		mac_srs->srs_soft_ring_head = softring->s_ring_next;
		if (mac_srs->srs_soft_ring_head != NULL) {
			mac_srs->srs_soft_ring_head->s_ring_prev = NULL;
		} else {
			mac_srs->srs_soft_ring_tail = NULL;
		}
	} else {
		softring->s_ring_prev->s_ring_next =
		    softring->s_ring_next;
		if (softring->s_ring_next != NULL) {
			softring->s_ring_next->s_ring_prev =
			    softring->s_ring_prev;
		} else {
			mac_srs->srs_soft_ring_tail = softring->s_ring_prev;
		}
	}

	mac_srs->srs_soft_ring_count--;

	mac_srs->srs_soft_ring_condemned_count--;
	mutex_exit(&mac_srs->srs_lock);

	mac_soft_ring_free(softring);
}

void
mac_tx_srs_del_ring(mac_soft_ring_set_t *mac_srs, mac_ring_t *tx_ring)
{
	mac_client_impl_t *mcip = mac_srs->srs_mcip;

	VERIFY(mac_srs_is_tx(mac_srs));

	mutex_enter(&mac_srs->srs_lock);
	mac_soft_ring_t *remove_sring = NULL;
	for (uint16_t i = 0; i < mac_srs->srs_soft_ring_count; i++) {
		if (mac_srs->srs_soft_rings[i]->s_ring_tx_arg2 == tx_ring) {
			remove_sring = mac_srs->srs_soft_rings[i];
			break;
		}
	}
	mutex_exit(&mac_srs->srs_lock);
	VERIFY(remove_sring != NULL);
	/*
	 * In the case of aggr, the soft ring associated with a Tx ring
	 * is also stored in st_soft_rings[] array. That entry should
	 * be removed.
	 */
	if (mcip->mci_state_flags & MCIS_IS_AGGR_CLIENT) {
		mac_srs_tx_t *tx = &mac_srs->srs_tx;

		VERIFY3P(tx->st_soft_rings[tx_ring->mr_index], ==,
		    remove_sring);
		tx->st_soft_rings[tx_ring->mr_index] = NULL;
	}
	mac_soft_ring_remove(mac_srs, remove_sring);
	mac_srs_update_fanout_list(mac_srs);
}

/*
 * mac_tx_srs_setup():
 * Used to setup Tx rings. If no free Tx ring is available, then default
 * Tx ring is used.
 */
static void
mac_tx_srs_setup(mac_client_impl_t *mcip, flow_entry_t *flent)
{
	mac_impl_t		*mip = mcip->mci_mip;
	mac_soft_ring_set_t	*tx_srs = flent->fe_tx_srs;
	int			i;
	int			tx_ring_count = 0;
	mac_group_t		*grp = NULL;
	mac_ring_t		*ring;
	mac_srs_tx_t		*tx = &tx_srs->srs_tx;
	boolean_t		is_aggr;
	uint_t			ring_info = 0;

	is_aggr = (mcip->mci_state_flags & MCIS_IS_AGGR_CLIENT) != 0;
	grp = flent->fe_tx_ring_group;
	if (grp == NULL) {
		ring = (mac_ring_t *)mip->mi_default_tx_ring;
		goto no_group;
	}
	tx_ring_count = grp->mrg_cur_count;
	ring = grp->mrg_rings;
	/*
	 * An attempt is made to reserve 'tx_ring_count' number
	 * of Tx rings. If tx_ring_count is 0, default Tx ring
	 * is used. If it is 1, an attempt is made to reserve one
	 * Tx ring. In both the cases, the ring information is
	 * stored in Tx SRS. If multiple Tx rings are specified,
	 * then each Tx ring will have a Tx-side soft ring. All
	 * these soft rings will be hang off Tx SRS.
	 */
	switch (grp->mrg_state) {
		case MAC_GROUP_STATE_SHARED:
		case MAC_GROUP_STATE_RESERVED:
			if (tx_ring_count <= 1 && !is_aggr) {
no_group:
				if (ring != NULL &&
				    ring->mr_state != MR_INUSE) {
					(void) mac_start_ring(ring);
					ring_info = mac_hwring_getinfo(
					    (mac_ring_handle_t)ring);
				}
				tx->st_arg2 = ring;
				mac_tx_srs_stat_recreate(tx_srs, B_FALSE);
				if (mac_srs_is_bw_controlled(tx_srs)) {
					tx->st_mode = SRS_TX_BW;
				} else if (mac_tx_serialize ||
				    (ring_info & MAC_RING_TX_SERIALIZE)) {
					tx->st_mode = SRS_TX_SERIALIZE;
				} else {
					tx->st_mode = SRS_TX_DEFAULT;
				}
				break;
			}
			if (mac_srs_is_bw_controlled(tx_srs)) {
				tx->st_mode = is_aggr ?
				    SRS_TX_BW_AGGR : SRS_TX_BW_FANOUT;
			} else {
				tx->st_mode = is_aggr ? SRS_TX_AGGR :
				    SRS_TX_FANOUT;
			}
			for (i = 0; i < tx_ring_count; i++) {
				VERIFY(ring != NULL);
				mac_soft_ring_state_t soft_ring_type = 0;

				switch (ring->mr_state) {
				case MR_INUSE:
				case MR_FREE:
					VERIFY3P(ring->mr_srs, ==, NULL);

					if (ring->mr_state != MR_INUSE)
						(void) mac_start_ring(ring);
					ring_info = mac_hwring_getinfo(
					    (mac_ring_handle_t)ring);
					if (mac_tx_serialize || (ring_info &
					    MAC_RING_TX_SERIALIZE)) {
						soft_ring_type |=
						    ST_RING_WORKER_ONLY;
					}
					(void) mac_soft_ring_create_tx(i, 0,
					    soft_ring_type, maxclsyspri,
					    mcip, tx_srs, -1, ring);
					break;
				default:
					cmn_err(CE_PANIC,
					    "srs_setup: mcip = %p "
					    "trying to add UNKNOWN ring = %p\n",
					    (void *)mcip, (void *)ring);
					break;
				}
				ring = ring->mr_next;
			}
			mac_srs_update_fanout_list(tx_srs);
			break;
		default:
			ASSERT(B_FALSE);
			break;
	}
	tx->st_func = mac_tx_get_func(tx->st_mode);
	if (is_aggr) {
		VERIFY(i_mac_capab_get((mac_handle_t)mip, MAC_CAPAB_AGGR,
		    &tx->st_capab_aggr));
	}
	DTRACE_PROBE3(tx__srs___setup__return, mac_soft_ring_set_t *, tx_srs,
	    mac_tx_srs_mode_t, tx->st_mode,
	    uint16_t, tx_srs->srs_soft_ring_count);
}

/*
 * Update the fanout of a client if its recorded link speed doesn't match
 * its current link speed.
 */
void
mac_fanout_recompute_client(mac_client_impl_t *mcip, cpupart_t *cpupart)
{
	uint64_t link_speed;
	mac_resource_props_t *mcip_mrp;
	flow_entry_t *flent = mcip->mci_flent;
	mac_soft_ring_set_t *rx_srs;
	mac_cpus_t *srs_cpu;
	int soft_ring_count, maxcpus;

	ASSERT(MAC_PERIM_HELD((mac_handle_t)mcip->mci_mip));

	link_speed = mac_client_stat_get(
	    (mac_client_handle_t)mcip->mci_flent->fe_mcip, MAC_STAT_IFSPEED);

	if ((link_speed != 0) &&
	    (link_speed != mcip->mci_flent->fe_nic_speed)) {
		mcip_mrp = MCIP_RESOURCE_PROPS(mcip);
		/*
		 * Before calling mac_fanout_setup(), check to see if
		 * the SRSes already have the right number of soft
		 * rings. mac_fanout_setup() is a heavy duty operation
		 * where new cpu bindings are done for SRS and soft
		 * ring threads and interrupts re-targeted.
		 */
		maxcpus = (cpupart != NULL) ? cpupart->cp_ncpus : ncpus;
		soft_ring_count = mac_compute_soft_ring_count(flent,
		    flent->fe_rx_srs_cnt - 1, maxcpus);
		/*
		 * If soft_ring_count returned by
		 * mac_compute_soft_ring_count() is 0, bump it
		 * up by 1 because we always have atleast one
		 * TCP, UDP, and OTH soft ring associated with
		 * an SRS.
		 */
		soft_ring_count = (soft_ring_count == 0) ?
		    1 : soft_ring_count;
		rx_srs = flent->fe_rx_srs[0];
		srs_cpu = &rx_srs->srs_cpu;
		if (soft_ring_count != srs_cpu->mc_rx_fanout_cnt) {
			mac_fanout_setup(mcip, flent, mcip_mrp, cpupart);
		}
	}
}

/*
 * Walk through the list of MAC clients for the MAC.
 * For each active MAC client, recompute the number of soft rings
 * associated with every client, only if current speed is different
 * from the speed that was previously used for soft ring computation.
 * If the cable is disconnected whlie the NIC is started, we would get
 * notification with speed set to 0. We do not recompute in that case.
 */
void
mac_fanout_recompute(mac_impl_t *mip)
{
	mac_client_impl_t	*mcip;
	cpupart_t		*cpupart;
	boolean_t		use_default;
	mac_resource_props_t	*mrp, *emrp;

	i_mac_perim_enter(mip);
	if ((mip->mi_state_flags & MIS_IS_VNIC) != 0 ||
	    mip->mi_linkstate != LINK_STATE_UP) {
		i_mac_perim_exit(mip);
		return;
	}

	for (mcip = mip->mi_clients_list; mcip != NULL;
	    mcip = mcip->mci_client_next) {
		/* Aggr port clients don't have SRSes. */
		if ((mcip->mci_state_flags & MCIS_IS_AGGR_PORT) != 0)
			continue;

		if ((mcip->mci_state_flags & MCIS_SHARE_BOUND) != 0 ||
		    !MCIP_DATAPATH_SETUP(mcip))
			continue;
		mrp = MCIP_RESOURCE_PROPS(mcip);
		emrp = MCIP_EFFECTIVE_PROPS(mcip);
		use_default = B_FALSE;
		pool_lock();
		cpupart = mac_pset_find(mrp, &use_default);
		mac_fanout_recompute_client(mcip, cpupart);
		mac_set_pool_effective(use_default, cpupart, mrp, emrp);
		pool_unlock();
	}

	i_mac_perim_exit(mip);
}

/*
 * Given a MAC, change the polling state for all its MAC clients.  'enable' is
 * B_TRUE to enable polling or B_FALSE to disable.  Polling is enabled by
 * default.
 */
void
mac_poll_state_change(mac_handle_t mh, boolean_t enable)
{
	mac_impl_t *mip = (mac_impl_t *)mh;

	i_mac_perim_enter(mip);
	if (enable) {
		mip->mi_state_flags &= ~MIS_POLL_DISABLE;
	} else {
		mip->mi_state_flags |= MIS_POLL_DISABLE;
	}

	for (mac_client_impl_t *mcip = mip->mi_clients_list; mcip != NULL;
	    mcip = mcip->mci_client_next) {
		/*
		 * This loop visits all of the _complete_ Rx SRSes on this MCIP,
		 * which is to say those attached to the software classifier or
		 * an HW ring. While we have logical SRSes associated with each
		 * baked flowtree, we don't need to visit those since they do
		 * not have a poll thread.
		 */
		flow_entry_t *flent = mcip->mci_flent;
		for (uint16_t i = 0; i < flent->fe_rx_srs_cnt; i++) {
			VERIFY(flent->fe_rx_srs[i] != NULL);
			mac_srs_poll_state_change(flent->fe_rx_srs[i], !enable);
		}
	}
	i_mac_perim_exit(mip);
}

struct mac_delegate_entry {
	const flow_tree_node_t *mde_ft;
	mac_soft_ring_set_t *mde_srs;
};

/*
 * Determine whether a flow should deliver, drop, delegate to another flow.
 */
static mac_flow_action_type_t
mac_flow_action_type(const flow_action_impl_t *ac)
{
	VERIFY3P(ac, !=, NULL);
	if ((ac->fai_flags & MFA_FLAGS_ACTION) == 0) {
		return (MFA_TYPE_DELEGATE);
	}
	return ((ac->fai_rx_fn == NULL) ? MFA_TYPE_DROP : MFA_TYPE_DELIVER);
}

struct mac_ft_count {
	size_t	n_nodes;
	size_t	max_depth;
	size_t	bw_set_count;
	uint8_t	match_depth_limit;
	bool	match_too_deep;
	bool	is_tx;
};

/*
 * Return whether a mac_flow_match_t has a depth below or equal to a given
 * limit.
 */
static bool
mac_flow_match_test_depth(const mac_flow_match_t *ma, const uint8_t limit)
{
	/*
	 * Any matcher counts for a depth of at least 1.
	 */
	if (limit == 0)
		return (false);

	switch (ma->mfm_type) {

	/*
	 * All non-list types add no further depth.
	 */
	case MFM_NONE:
	case MFM_L3_PROTO:
	case MFM_L4_PROTO:
	case MFM_L2_DST:
	case MFM_L2_SRC:
	case MFM_L2_VID:
	case MFM_L4_DST:
	case MFM_L4_SRC:
	case MFM_L4_REMOTE:
	case MFM_L4_LOCAL:
	case MFM_SUBFLOW:
		break;

	/*
	 * List types.
	 */
	case MFM_ALL:
	case MFM_ANY: {
		mac_flow_match_list_t *in_list = ma->mfm_list;

		/*
		 * If the list has no body, then we won't go any deeper during
		 * processing. It will trivially return true or false,
		 * equivalent to the depth of a non-list type.
		 */
		if (in_list == NULL)
			return (true);

		const uint8_t child_limit = limit - 1;
		for (size_t i = 0; i < in_list->mfml_len; i++) {
			if (!mac_flow_match_test_depth(in_list->mfml_match + i,
			    child_limit)) {
				return (false);
			}
		}
		break;
	}

	default:
		panic("Unreachable case %d, all flow match types covered.",
		    ma->mfm_type);
	}

	return (true);
}

static void
mac_flow_tree_count_walker(void *arg, const mac_flow_tree_walker_ctx_t *ctx)
{
	struct mac_ft_count *count = arg;
	flow_tree_node_t *el = ctx->mftw_node;

	/*
	 * We're walking the *children* of a mac client's flow node.
	 */
	VERIFY3P(el->ft_parent, !=, NULL);

	if (ctx->mftw_is_enter) {
		count->n_nodes++;
		count->max_depth = MAX(count->max_depth, ctx->mftw_depth + 1);
		/*
		 * BW enabled state cannot change out from under us,
		 * since creating/modifying a client requires the MAC
		 * perimeter.
		 */
		const mac_bw_ctl_t *bw = count->is_tx ?
		    &el->ft_flent->fe_tx_bw :
		    &el->ft_flent->fe_rx_bw;
		if ((bw->mac_bw_state & BW_ENABLED) != 0) {
			count->bw_set_count++;
		}

		if (!count->match_too_deep) {
			count->match_too_deep = !mac_flow_match_test_depth(
			    &el->ft_flent->fe_ft_match,
			    count->match_depth_limit);
		}
	}
}

struct mac_ft_create {
	const mac_cpus_t		*mfc_fanout_blueprint;
	const flow_tree_node_t		*mfc_root_node;
	flow_tree_baked_node_t		*mfc_nodes;
	flow_tree_baked_node_t		*mfc_curr_node;
	uint32_t			*mfc_node_enters;
	struct mac_delegate_entry	mfc_delegate_to_root;
	struct mac_delegate_entry	*mfc_delegate_to;
	size_t				mfc_delegate_len;
	flow_tree_node_t		**mfc_use_mrp;
	size_t				mfc_mrp_len;
	mac_soft_ring_set_t		**mfc_built_srs;
	bool				mfc_is_tx;
	bool				mfc_is_quiesced;
};

/*
 * Create a logical SRS for each node of a baked flowtree, based on the
 * referenced subflow. This SRS will be attached to a complete SRS which owns
 * the baked flow tree. This function is called for *every* node, although we do
 * not plan to use all of them for datapath processing in the ideal case.
 *
 * The handling of 'delegate' nodes is why this is the case. When no bandwidth
 * limits are imposed on the subtree, we always delegate packets back to the
 * canonical flow which explicitly defines an action where possible. This
 * ensures that we can pass over all affected packets in one shot. E.g., when
 * plumbing DLS bypass we have intermediate nodes for (unfragmented) v4 and
 * v6 -- we prefer that any non TCP/UDP traffic is queued and processed on the
 * root SRS all at once. The exception is when a child flow's priority or fanout
 * differs from that of its parent, and we need to deliver to the logical SRS to
 * meet those constraints. So, in a world without bandwidth, we could build the
 * tree with *only* SRSes corresponding to DELIVER or DROP.
 *
 * The bandwidth case, however, is what requires that we have an SRS per
 * flow in case any limit is imposed. We want to be able to enable or disable a
 * bandwidth control without doing a full quiesce and rebuild of the datapath.
 * The other issue is that the flow tree exists outside of the flow_entry_ts
 * themselves, so the SRS is the ideal place to store a reference to all
 * ancestor bandwidth controls. This is important to resolve cases such as
 * combining separate _classes_ of flow like:
 *
 *  - f1: Limit IPv4 on CIDR 192.168.0.0/16 @ rate 1. [v4+s]
 *
 *  - f2: Limit UDP traffic on local port 53 @ rate 2. [UDP53]
 *
 * Ideally we construct a tree of the form:
 *
 * +-------+
 * |root(A)|
 * +-------+
 *     | child
 *     v
 * +-------+            +-------+
 * | f1(B) | -sibling-> | f2(D) |
 * +-------+            +-------+
 *     | child
 *     v
 * +-------+
 * | f2(C) |
 * +-------+
 *
 * This allows us to enforce rate 1 at B (v4+s, not UDP53), rate 2 at D
 * (UDP53, not v4+s), rates 1 and 2 at C (v4+s and UDP53), and no rates at A
 * (all other packets). B is 'not UDP53' implicitly, because C has consumed all
 * v4+s traffic matching 'UDP, lport=53'. The same logic applies to D's implicit
 * match, because of the order in which we walk the trees' nodes during the
 * depth-first traversal.
 *
 * The consequence is that we need to know what path a packet took to
 * know which bandwidth members govern it. The node SRS encodes this in
 * srs_bw, and we only enqueue on this node (rather than delegating)
 * if SRST_BW_CONTROL is set. We cannot stuff e.g. a mac_bw_ctl_t **
 * in b_prev and use the delegated flow's SRS, as we would cause
 * head-of-line blocking (or have a backlog of packets who are
 * repeatedly revisited).
 *
 * The interactions with flow actions which care about ring create, bind
 * and removal notifications need some explanation, for correctness in
 * both the BW and non-BW (diff. prio/fanout) scenarios. Fundamentally
 * these can create more squeue bindings than we have actual fanout, and
 * a flow can be migrated to another squeue on the same CPU if a subflow
 * is added, or another CPU if linkrate changed. Clients of this API are
 * expected to handle the case where a flow can *occasionally* arrive on
 * a different ring due to link/flow config changes, and reconfigure the
 * conn_t (or equivalent) on the new target squeue. The other concern is
 * that TCP subflows will create too many squeues. IP imposes the limit
 * ILL_MAX_RINGS, after which it will return the NULL squeue binding.
 * The only meaningful effect is that squeue polling will be disabled
 * for some flows if we create too many bindings.
 */
static mac_soft_ring_set_t *
mac_flow_tree_new_srs(flow_entry_t *ent, const struct mac_ft_create *cr,
    const mac_flow_action_type_t ty,
    const struct mac_delegate_entry *delegate_to, const size_t n_bw_members,
    const flow_tree_node_t *curr_tree_node)
{
	VERIFY3P(curr_tree_node, !=, cr->mfc_root_node);
	VERIFY3U(ty, !=, MFA_TYPE_DROP);
	VERIFY3U(n_bw_members, !=, 0);

	/* Stop at root node, because it will enforce its own BW. */
	mac_bw_ctl_t **bw_list =
	    kmem_zalloc(n_bw_members * sizeof (mac_bw_ctl_t *), KM_SLEEP);
	size_t i = 0;
	for (const flow_tree_node_t *c = curr_tree_node; c != cr->mfc_root_node;
	    c = c->ft_parent) {
		bw_list[i++] = cr->mfc_is_tx ? &c->ft_flent->fe_tx_bw :
		    &c->ft_flent->fe_rx_bw;
	}

	mac_soft_ring_set_t *root_srs = cr->mfc_delegate_to_root.mde_srs;

	/*
	 * act_as should be conditionally sourced from delegate_to,
	 * based on whether we have altered_mrp from the caller.
	 *
	 * Flowtrees do not yet respect custom priority or CPU bindings.
	 * This (and selection of cpupart in the below call to
	 * mac_srs_fanout_init_logical()) are tracked in stlouis#1126.
	 */
	flow_entry_t *act_as = NULL;
	mac_soft_ring_set_t *delegate_srs = cr->mfc_is_tx ? root_srs :
	    ((ty == MFA_TYPE_DELEGATE) ? delegate_to->mde_srs : NULL);

	mac_soft_ring_set_t *srs = cr->mfc_is_tx ?
	    mac_srs_create_tx_logical(ent, root_srs, bw_list, n_bw_members) :
	    mac_srs_create_rx_logical(ent, act_as, root_srs, delegate_srs,
	    bw_list, n_bw_members);
	srs->srs_cpu = *cr->mfc_fanout_blueprint;

	mac_srs_fanout_init_logical(root_srs->srs_mcip, &ent->fe_resource_props,
	    srs, NULL);

	/*
	 * We will either be creating this logical SRS on a new client, or
	 * we are mid-rebuild of the flowtree on an existing client. In the
	 * latter case, we match the quiesce state of root_srs such that we
	 * can correctly handle the incoming SRS_RESTART.
	 */
	if (cr->mfc_is_quiesced) {
		mac_srs_signal_one(srs, SRS_QUIESCE);
		mac_srs_quiesce_wait_one(srs, SRS_QUIESCE_DONE);
	}

	return (srs);
}

/*
 * Create entry/exit nodes for a baked flow tree, tracking skip indices,
 * current delegation and CPU bindings.
 */
static void
mac_flow_tree_create_walker(void *arg, const mac_flow_tree_walker_ctx_t *ctx)
{
	struct mac_ft_create *cr = arg;
	flow_tree_node_t *el = ctx->mftw_node;

	const size_t node_idx = cr->mfc_curr_node - cr->mfc_nodes;
	VERIFY3U(node_idx, <=, 2 * UINT16_MAX);
	const ssize_t delegate_idx = cr->mfc_delegate_len - 1;
	const ssize_t mrp_idx = cr->mfc_mrp_len - 1;
	mac_soft_ring_set_t **srs_slot = &cr->mfc_built_srs[ctx->mftw_depth];
	flow_entry_t *ent = el->ft_flent;
	const mac_flow_action_type_t ty = mac_flow_action_type(&ent->fe_action);

	/*
	 * We're walking the *children* of a mac client's flow node.
	 */
	VERIFY3P(el->ft_parent, !=, NULL);

	if (ctx->mftw_is_enter) {
		flow_tree_enter_node_t *ften = &cr->mfc_curr_node->enter;

		/*
		 * This is the first time we're visiting this node in
		 * the tree. Create an SRS if we're not going to
		 * drop the packet here.
		 */
		cr->mfc_node_enters[ctx->mftw_depth] = node_idx;
		ften->ften_flent = ent;

		/*
		 * We do not yet determine whether the mrp associated
		 * with the current flow needs to override that of a
		 * parent. This is future work.
		 */
		const bool altered_mrp = false;
		if (altered_mrp) {
			cr->mfc_use_mrp[cr->mfc_mrp_len++] = el;
		}

		const struct mac_delegate_entry *curr_delegate =
		    (delegate_idx < 0) ? &cr->mfc_delegate_to_root :
		    &cr->mfc_delegate_to[delegate_idx];
		const flow_action_impl_t *cd_action =
		    &curr_delegate->mde_ft->ft_flent->fe_action;

		const mac_flow_action_type_t effective_ty =
		    (ty == MFA_TYPE_DELEGATE) ?
		    mac_flow_action_type(cd_action) : ty;

		VERIFY3U(effective_ty, !=, MFA_TYPE_DELEGATE);
		VERIFY(effective_ty == MFA_TYPE_DROP ||
		    curr_delegate->mde_srs != NULL);

		*srs_slot = (effective_ty == MFA_TYPE_DROP) ? NULL :
		    mac_flow_tree_new_srs(ent, cr, ty, curr_delegate,
		    ctx->mftw_depth + 1, el);

		/*
		 * For any MFA_TYPE_DELEGATE flows, we need to know what
		 * the closest ancestor of type MFA_TYPE_DELIVER or
		 * MFA_TYPE_DROP is. This determines what should be done
		 * with any matching packets.
		 *
		 * To do so we maintain a stack of flow tree nodes with
		 * defined actions, as well as the SRSes we have created
		 * for them where applicable. Push a record of this node
		 * if this is the case.
		 */
		if (ty != MFA_TYPE_DELEGATE) {
			struct mac_delegate_entry *entry_slot =
			    &cr->mfc_delegate_to[cr->mfc_delegate_len++];
			entry_slot->mde_ft = el;
			entry_slot->mde_srs = *srs_slot;
		}

		/*
		 * Create our own deep copy of this flent's matcher,
		 * and convert any remote/local matches into source/dest
		 * ahead-of-time to simplify logic for the datapath.
		 */
		const mac_flow_match_t *copy_match_from =
		    (el->ft_match_override.mfm_type != MFM_NONE) ?
		    &el->ft_match_override : &ent->fe_ft_match;
		mac_flow_match_clone(copy_match_from, &ften->ften_match);
		mac_flow_match_specialise(&ften->ften_match, cr->mfc_is_tx);
	} else {
		flow_tree_exit_node_t *ftex = &cr->mfc_curr_node->exit;

		/*
		 * We're filling the exit node for el, which is where
		 * the tree walker will hand the packets to the SRS.
		 */
		const uint32_t my_enter = cr->mfc_node_enters[ctx->mftw_depth];
		const bool has_sibling = el->ft_sibling != NULL;
		cr->mfc_nodes[my_enter].enter.ften_skip = node_idx - my_enter;

		ftex->ftex_ascend = !has_sibling;
		ftex->ftex_do = ty;

		switch (ty) {
		case MFA_TYPE_DROP:
			ftex->arg.ftex_flent = ent;
			break;
		case MFA_TYPE_DELIVER:
		case MFA_TYPE_DELEGATE:
			VERIFY3P(*srs_slot, !=, NULL);
			ftex->arg.ftex_srs = *srs_slot;
			break;
		default:
			panic("Unreachable case %d, all flow action"
			    "types covered.", ty);
		}

		/*
		 * If this flow tree node is the head of our stack of ancestor
		 * non-DELEGATE flows or CPU/priority bindings, then pop it.
		 */
		if (delegate_idx >= 0 &&
		    cr->mfc_delegate_to[delegate_idx].mde_ft == el) {
			cr->mfc_delegate_len--;
		}

		if (mrp_idx >= 0 && cr->mfc_use_mrp[mrp_idx] == el) {
			cr->mfc_mrp_len--;
		}
	}

	cr->mfc_curr_node++;
}

static void
mac_flow_tree_baked_destroy_scratch(flow_tree_baked_t *tree)
{
	const size_t chain_len = tree->ftb_depth * sizeof (flow_tree_pkt_set_t);
	const size_t bw_refund_len = tree->ftb_depth *
	    sizeof (flow_tree_bw_refund_t);

	if (tree->ftb_is_pcpu && tree->ftb_pcpu != NULL) {
		/*
		 * mac_tx_percpu_cnt is reduced by one from its true
		 * (power-of-two) value to act as a mask.
		 */
		const size_t n_els = mac_tx_percpu_cnt + 1;
		for (size_t i = 0; i < n_els; i++) {
			flow_tree_pcpu_scratch_t *el = &tree->ftb_pcpu[i];
			flow_tree_scratch_t *sc = &el->ftp_data.ftp_scratch;

			mutex_destroy(&el->ftp_data.ftp_lock);
			if (sc->fts_chains != NULL) {
				kmem_free(sc->fts_chains, chain_len);
			}
			if (sc->fts_bw_refund != NULL) {
				kmem_free(sc->fts_bw_refund, bw_refund_len);
			}
		}
		kmem_free(tree->ftb_pcpu, n_els *
		    sizeof (flow_tree_pcpu_scratch_t));
	} else {
		flow_tree_scratch_t *sc = &tree->ftb_scratch;

		if (sc->fts_chains != NULL) {
			kmem_free(sc->fts_chains, chain_len);
		}
		if (sc->fts_bw_refund != NULL) {
			kmem_free(sc->fts_bw_refund, bw_refund_len);
		}
	}
}

/*
 * Mark an SRS as having no attached flow tree.
 */
static void
mac_srs_set_no_subflows(mac_soft_ring_set_t *mac_srs)
{
	flow_tree_baked_t *into = &mac_srs->srs_flowtree;
	into->ftb_depth = 0;
	into->ftb_len = 0;
	into->ftb_bw_count = 0;
	into->ftb_subtree = NULL;
	into->ftb_scratch.fts_chains = NULL;
	into->ftb_scratch.fts_bw_refund = NULL;
	into->ftb_is_pcpu = false;
	mac_srs_update_drain_proc(mac_srs);
}

/*
 * Allocates the structure of a baked flow tree, as well as any required
 * resources for delivery.
 *
 * This function initialises a walkable tree from the *child* of the flow tree
 * node ft, and based_on must be one of the complete SRSes associated with ft's
 * referenced flow entry. Whenever we examine a flow entry, we build an exit
 * node for it using its specified fe_action:
 *
 * - A deliver or delegate node will have a new logical SRS allocated for it.
 *   This will have the same fanout as `based_on`. In principle we will want to
 *   use the flent's custom fanout MRP, if one is set.
 *
 * - A drop node will simply point at the underlying flent, for the datapath to
 *   update stats.
 *
 * Following on from mac_flow_tree_new_srs's example, a tree of the form:
 *
 * +-------+
 * |root=ft|
 * +-------+
 *     | child
 *     v
 * +------+            +------+
 * | A=f1 | -sibling-> | C=f2 |
 * +------+            +------+
 *     | child
 *     v
 * +------+
 * | B=f2 |
 * +------+
 *
 * Will produce a baked tree shaped like:
 *
 * +--------+--------+--------+--------+--------+--------+
 * |enter(A)|enter(B)|exit(B) |exit(A) |enter(C)|exit(C) |
 * |d=1, f1 |d=2, f2 |d=2, f2 |d=1, f1 |d=1, f2 |d=1, f2 |
 * +--------+--------+--------+--------+--------+--------+
 *
 * Entry & exit nodes contain sufficient information for a walker to track depth
 * and to skip subtrees when no packets match a given flow.
 *
 * Note that the baked tree will often be rooted in a delegate node, given that
 * we're beginning with ft's child. The SRS deliver routine will hand off
 * any such packets to `based_on`.
 */
static int
mac_flow_baked_tree_create(const flow_tree_node_t *ft,
    mac_soft_ring_set_t *based_on)
{
	VERIFY3P(ft, !=, NULL);
	VERIFY3P(based_on, !=, NULL);
	VERIFY3P(based_on->srs_logical_next, ==, NULL);

	int err = 0;

	flow_tree_baked_t *into = &based_on->srs_flowtree;
	VERIFY3P(into->ftb_subtree, ==, NULL);
	VERIFY0(into->ftb_depth);
	VERIFY0(into->ftb_len);
	VERIFY0(into->ftb_bw_count);
	VERIFY0(into->ftb_is_pcpu);
	VERIFY3P(into->ftb_scratch.fts_chains, ==, NULL);
	VERIFY3P(into->ftb_scratch.fts_bw_refund, ==, NULL);

	if (ft->ft_child == NULL) {
		mac_srs_set_no_subflows(based_on);
		return (0);
	}

	const bool is_tx = mac_srs_is_tx(based_on);
	const bool is_quiesced = SRS_QUIESCED(based_on);

	/*
	 * Create a mac_cpus_t for all logical SRSes with identical fanout and
	 * worker thread binding to `based_on`. The worker thread is only used
	 * for ring quiesce/teardown and to keep packets flowing if we become
	 * BW_ENFORCED.
	 */
	mac_cpus_t dup_fanout = based_on->srs_cpu;
	if (dup_fanout.mc_rx_fanout_cnt == 0) {
		/*
		 * `based_on` will have selected a CPU from `mac_next_bind_cpu`.
		 * Reflect this choice in the logical SRSes.
		 *
		 * Today we always create at least one softring on any SRS. This
		 * may have been a necessity to enable proto fanout and the
		 * bypass, so we might revisit this if we can make SRSes visible
		 * to upstack clients.
		 */
		if (based_on->srs_soft_ring_head != NULL) {
			dup_fanout.mc_rx_fanout_cpus[0] =
			    based_on->srs_soft_ring_head->s_ring_cpuid;
		} else {
			dup_fanout.mc_rx_fanout_cpus[0] = -1;
		}
		dup_fanout.mc_rx_fanout_cnt = 1;
	}

	/*
	 * The fanout count will be bounded above by MAX_SR_FANOUT, which must
	 * itself be small enough to leave room in mc_cpus for a poll thread and
	 * worker thread.
	 */
	VERIFY3U(dup_fanout.mc_rx_fanout_cnt, <, MRP_NCPUS - 1);
	dup_fanout.mc_ncpus = dup_fanout.mc_rx_fanout_cnt;
	bcopy(dup_fanout.mc_rx_fanout_cpus, dup_fanout.mc_cpus,
	    sizeof (dup_fanout.mc_cpus));
	dup_fanout.mc_cpus[dup_fanout.mc_ncpus++] = dup_fanout.mc_rx_workerid;
	dup_fanout.mc_rx_intr_cpu = -1;

	/*
	 * Walk the existing tree for size measurement.
	 */
	struct mac_ft_count count = {
		.max_depth = 0,
		.n_nodes = 0,
		.bw_set_count = 0,
		/*
		 * Mac flow match structures are walked recursively in the case
		 * of list matches like MFM_ANY/MFM_ALL. Reject any trees which
		 * abuse these primitives (i.e., any nested lists) to avoid
		 * stack overflows when properly cloning these structures and/or
		 * running in the datapath.
		 */
		.match_depth_limit = 2,
		.match_too_deep = false,
		.is_tx = is_tx,
	};
	mac_flow_tree_walk(ft->ft_child, mac_flow_tree_count_walker, &count);

	VERIFY3U(count.bw_set_count, <=, count.n_nodes);
	if (count.max_depth > UINT16_MAX || count.n_nodes > UINT16_MAX ||
	    count.match_too_deep) {
		err = E2BIG;
		goto bail;
	}

	/* ft_child itself counts as one node. */
	VERIFY3U(count.n_nodes, !=, 0);
	into->ftb_depth = (uint16_t)count.max_depth;
	into->ftb_len = (uint16_t)count.n_nodes;
	into->ftb_bw_count = (uint16_t)count.bw_set_count;
	into->ftb_is_pcpu = is_tx;

	const size_t chain_len = count.max_depth * sizeof (flow_tree_pkt_set_t);
	const size_t bw_refund_len = count.max_depth *
	    sizeof (flow_tree_bw_refund_t);
	const size_t subtree_len = 2 * count.n_nodes *
	    sizeof (flow_tree_baked_node_t);
	const size_t enter_track_len = count.max_depth * sizeof (uint32_t);
	const size_t tree_track_len = count.max_depth * sizeof (void *);
	const size_t del_len = count.max_depth *
	    sizeof (struct mac_delegate_entry);

	if (is_tx) {
		/*
		 * mac_tx_percpu_cnt is reduced by one from its true
		 * (power-of-two) value to act as a mask.
		 */
		const size_t n_els = mac_tx_percpu_cnt + 1;
		into->ftb_pcpu = kmem_zalloc(n_els *
		    sizeof (flow_tree_pcpu_scratch_t), KM_SLEEP);
		for (size_t i = 0; i < n_els; i++) {
			flow_tree_pcpu_scratch_t *el = &into->ftb_pcpu[i];
			flow_tree_scratch_t *sc = &el->ftp_data.ftp_scratch;

			mutex_init(&el->ftp_data.ftp_lock, NULL, MUTEX_DEFAULT,
			    NULL);
			sc->fts_chains = kmem_zalloc(chain_len, KM_SLEEP);
			sc->fts_bw_refund = kmem_zalloc(bw_refund_len,
			    KM_SLEEP);
		}
	} else {
		into->ftb_scratch.fts_chains = kmem_zalloc(chain_len, KM_SLEEP);
		into->ftb_scratch.fts_bw_refund = kmem_zalloc(bw_refund_len,
		    KM_SLEEP);
	}
	into->ftb_subtree = kmem_zalloc(subtree_len, KM_SLEEP);

	struct mac_ft_create cr = {
		.mfc_fanout_blueprint = &dup_fanout,
		.mfc_root_node = ft,
		.mfc_nodes = into->ftb_subtree,
		.mfc_curr_node = into->ftb_subtree,
		/*
		 * Today the root node cannot be a delegate action (it is the
		 * MAC client, which must be of type MFA_TYPE_DELIVER).
		 *
		 * When we can deliver to subflows using hardware resources, we
		 * may need to follow the tree further up via ft->ft_parent, or
		 * inspect based_on->srs_rx.sr_act_as.
		 */
		.mfc_delegate_to_root = {
			.mde_ft = ft,
			.mde_srs = based_on,
		},
		/*
		 * Scratch space for skip/delegate tracking without taking up
		 * too much stack. We need to remember all ancestors who have
		 * set non-delegate actions, MRPs which caused a change to
		 * bindings/priority, and parent SRSes to delegate to.
		 */
		.mfc_node_enters = kmem_zalloc(enter_track_len, KM_SLEEP),
		.mfc_delegate_to = kmem_zalloc(del_len, KM_SLEEP),
		.mfc_delegate_len = 0,
		.mfc_use_mrp = kmem_zalloc(tree_track_len, KM_SLEEP),
		.mfc_mrp_len = 0,
		.mfc_built_srs = kmem_zalloc(tree_track_len, KM_SLEEP),

		.mfc_is_tx = is_tx,
		.mfc_is_quiesced = is_quiesced,
	};

	mac_flow_tree_walk(ft->ft_child, mac_flow_tree_create_walker, &cr);
	VERIFY3P(cr.mfc_curr_node, ==, into->ftb_subtree + (2 * count.n_nodes));

	kmem_free(cr.mfc_node_enters, enter_track_len);
	kmem_free(cr.mfc_delegate_to, del_len);
	kmem_free(cr.mfc_use_mrp, tree_track_len);
	kmem_free(cr.mfc_built_srs, tree_track_len);

	mac_srs_update_drain_proc(based_on);

	return (err);

bail:
	mac_flow_tree_baked_destroy_scratch(into);

	if (into->ftb_subtree != NULL) {
		kmem_free(into->ftb_subtree, subtree_len);
	}
	if (cr.mfc_node_enters != NULL) {
		kmem_free(cr.mfc_node_enters, enter_track_len);
	}
	if (cr.mfc_delegate_to != NULL) {
		kmem_free(cr.mfc_delegate_to, del_len);
	}
	if (cr.mfc_use_mrp != NULL) {
		kmem_free(cr.mfc_use_mrp, tree_track_len);
	}
	if (cr.mfc_built_srs != NULL) {
		kmem_free(cr.mfc_built_srs, tree_track_len);
	}
	return (err);
}

static void
mac_flow_baked_tree_destroy(flow_tree_baked_t *tree)
{
	VERIFY3P(tree, !=, NULL);

	/* Walk the tree to clear out any match objects holding allocations. */
	ssize_t depth = 0;
	bool is_enter = true;
	flow_tree_baked_node_t *node = tree->ftb_subtree;
	const flow_tree_baked_node_t *const done = node +
	    (tree->ftb_len << 1) - 1;

	while (node <= done) {
		if (is_enter) {
			flow_tree_enter_node_t *enode = &node->enter;
			mac_flow_match_destroy(&enode->ften_match);
			if (enode->ften_skip != 1) {
				depth++;
			} else {
				is_enter = false;
			}
		} else {
			const flow_tree_exit_node_t *xnode = &node->exit;
			if (xnode->ftex_ascend) {
				depth--;
			} else {
				is_enter = true;
			}
		}
		node++;
	}

	mac_flow_tree_baked_destroy_scratch(tree);

	if (tree->ftb_subtree != NULL) {
		kmem_free(tree->ftb_subtree, 2 * tree->ftb_len *
		    sizeof (flow_tree_baked_node_t));
	}

	bzero(tree, sizeof (*tree));
}

static void
mac_rx_srs_change_action(mac_soft_ring_set_t *srs, const flow_action_t *action)
{
	VERIFY(SRS_QUIESCED(srs));
	VERIFY(!mac_srs_is_tx(srs));

	flow_entry_t *old_flent = srs->srs_flent;

	/*
	 * Any old clients should lose access to the softrings. We aren't
	 * condemning them, this will merely call the client's remove function
	 * if present/needed.
	 */
	mac_srs_signal_client(srs, SRS_CONDEMNED);

	const mac_direct_rx_t rx_func = (action->fa_direct_rx_fn == NULL) ?
	    mac_rx_discard : action->fa_direct_rx_fn;
	const bool do_notify = (action->fa_flags & MFA_FLAGS_RESOURCE) != 0;

	mac_srs_rx_t *srs_rx = &srs->srs_rx;
	srs_rx->sr_func = action->fa_direct_rx_fn;
	srs_rx->sr_arg1 = action->fa_direct_rx_arg;

	mac_rx_fifo_t mrf = {
		.mrf_type = MAC_RX_FIFO,
		.mrf_ops = &mac_soft_ring_ops,

		.mrf_valid = 0,
		.mrf_flow_priority = srs->srs_pri,

		/*
		 * These will be set per-softring.
		 */
		.mrf_arg = NULL,
		.mrf_cpu_id = -1,
	};

	for (mac_soft_ring_t *softring = srs->srs_soft_ring_head;
	    softring != NULL; softring = softring->s_ring_next) {
		/*
		 * The client cookie should have been cleared during
		 * mac_srs_signal_client().
		 */
		softring->s_ring_rx_func = rx_func;
		softring->s_ring_rx_arg1 = action->fa_direct_rx_arg;
		VERIFY3P(softring->s_ring_rx_arg2, ==, NULL);

		if (!do_notify) {
			continue;
		}

		VERIFY3P(action->fa_resource->mrc_add, !=, NULL);
		VERIFY3P(action->fa_resource->mrc_arg, !=, NULL);

		mrf.mrf_arg = (mac_rx_fifo_handle_t)softring;
		mrf.mrf_cpu_id = softring->s_ring_cpuid;
		softring->s_ring_rx_arg2 = action->fa_resource->mrc_add(
		    action->fa_resource->mrc_arg, (mac_resource_t *)&mrf);

		if (softring->s_ring_rx_arg2 != NULL) {
			mutex_enter(&softring->s_ring_lock);
			softring->s_ring_state |= ST_RING_POLLABLE;
			mutex_exit(&softring->s_ring_lock);
		}
	}

	mutex_enter(&srs->srs_lock);
	if (do_notify) {
		srs->srs_type |= SRST_CLIENT_POLL;
	} else {
		srs->srs_type &= ~SRST_CLIENT_POLL;
	}
	mutex_exit(&srs->srs_lock);
}

void
mac_flow_change_action(flow_entry_t *flent, const flow_action_t *action)
{
	/*
	 * This function only works today for changing the flow action from
	 * one non-delegate action to another (i.e., from `mac_action_set`).
	 */
	VERIFY3U(flent->fe_action.fai_flags & MFA_FLAGS_ACTION, !=, 0);

	/*
	 * We have a pile of Rx SRSes attached to this flent we must update --
	 * complete SRSes on `flent`, and logical SRSes on the underlying
	 * client.
	 */
	rw_enter(&flent->fe_srs_list_lock, RW_READER);
	for (mac_soft_ring_set_t *curr = list_head(&flent->fe_srs_list);
	    curr != NULL; curr = list_next(&flent->fe_srs_list, curr)) {
		if (mac_srs_is_tx(curr)) {
			continue;
		}
		mac_rx_srs_change_action(curr, action);
	}
	rw_exit(&flent->fe_srs_list_lock);

	mac_flow_action_into_impl(flent, action);
}
