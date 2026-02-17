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
 * Copyright 2010 Sun Microsystems, Inc.  All rights reserved.
 * Use is subject to license terms.
 * Copyright 2018 Joyent, Inc.
 * Copyright 2026 Oxide Computer Company
 */

/*
 * General Soft rings - Simulating Rx rings in S/W.
 *
 * Soft ring is a data abstraction containing a queue and a worker
 * thread and represents a hardware Rx ring in software. Each soft
 * ring set can have a collection of soft rings for separating
 * L3/L4 specific traffic (IPv4 from IPv6 or TCP from UDP) or for
 * allowing a higher degree of parallelism by sending traffic to
 * one of the soft rings for a SRS (using a hash on src IP or port).
 * Each soft ring worker thread can be bound to a different CPU
 * allowing the processing for each soft ring to happen in parallel
 * and independent from each other.
 *
 * Protocol soft rings:
 *
 * Each SRS has at an minimum 3 softrings. One each for IPv4 TCP,
 * IPv4 UDP and rest (OTH - for IPv6 and everything else). The
 * SRS does dynamic polling and enforces link level bandwidth but
 * it does so for all traffic (IPv4 and IPv6 and all protocols) on
 * that link. However, each protocol layer wants a different
 * behaviour. For instance IPv4 TCP has per CPU squeues which
 * enforce their own polling and flow control so IPv4 TCP traffic
 * needs to go to a separate soft ring which can be polled by the
 * TCP squeue. It also allows TCP squeue to push back flow control
 * all the way to NIC hardware (if it puts its corresponding soft
 * ring in the poll mode and soft ring queue builds up, the
 * shared srs_poll_pkt_cnt goes up and SRS automatically stops
 * more packets from entering the system).
 *
 * Similarly, the UDP benefits from a DLS bypass and packet chaining
 * so sending it to a separate soft ring is desired. All the rest of
 * the traffic (including IPv6 is sent to OTH softring). The IPv6
 * traffic current goes through OTH softring and via DLS because
 * it need more processing to be done. Irrespective of the sap
 * (IPv4 or IPv6) or the transport, the dynamic polling, B/W enforcement,
 * cpu assignment, fanout, etc apply to all traffic since they
 * are implement by the SRS which is agnostic to sap or transport.
 *
 * Fanout soft rings:
 *
 * On a multithreaded system, we can assign more CPU and multi thread
 * the stack by creating a soft ring per CPU and spreading traffic
 * based on a hash computed on src IP etc. Since we still need to
 * keep the protocol separation, we create a set of 3 soft ring per
 * CPU (specified by cpu list or degree of fanout).
 *
 * NOTE: See the block level comment on top of mac_sched.c
 */

#include <sys/types.h>
#include <sys/callb.h>
#include <sys/sdt.h>
#include <sys/strsubr.h>
#include <sys/strsun.h>
#include <sys/vlan.h>
#include <inet/ipsec_impl.h>
#include <inet/ip_impl.h>
#include <inet/sadb.h>
#include <inet/ipsecesp.h>
#include <inet/ipsecah.h>

#include <sys/mac_datapath_impl.h>
#include <sys/mac_impl.h>
#include <sys/mac_client_impl.h>
#include <sys/mac_soft_ring.h>
#include <sys/mac_flow_impl.h>
#include <sys/mac_stat.h>

static void mac_soft_ring_fire(void *);
static void mac_soft_ring_worker(mac_soft_ring_t *);
static void mac_tx_soft_ring_drain(mac_soft_ring_t *);

uint32_t mac_tx_soft_ring_max_q_cnt = 100000;
uint32_t mac_tx_soft_ring_hiwat = 1000;

extern kmem_cache_t *mac_soft_ring_cache;

static int mac_soft_ring_intr_enable(mac_rx_fifo_handle_t);
static boolean_t mac_soft_ring_intr_disable(mac_rx_fifo_handle_t, uint32_t);
static mblk_t *mac_soft_ring_poll(mac_rx_fifo_handle_t, size_t);
static mac_fifo_query_res_t mac_soft_ring_query(const mac_rx_fifo_handle_t,
    mac_fifo_query_t, void *, size_t);
static void mac_soft_ring_await(mac_rx_fifo_handle_t ringp);

const mac_rx_fifo_ops_t mac_soft_ring_ops = {
	.mrfo_valid = 0,
	.mrfo_enable = mac_soft_ring_intr_enable,
	.mrfo_disable = mac_soft_ring_intr_disable,
	.mrfo_receive = mac_soft_ring_poll,
	.mrfo_await = mac_soft_ring_await,
	.mrfo_query = mac_soft_ring_query,
};

#define	ADD_SOFTRING_TO_SET(mac_srs, softring) {			\
	if (mac_srs->srs_soft_ring_head == NULL) {			\
		mac_srs->srs_soft_ring_head = softring;			\
		mac_srs->srs_soft_ring_tail = softring;			\
	} else {							\
		/* ADD to the list */					\
		softring->s_ring_prev =					\
			mac_srs->srs_soft_ring_tail;			\
		mac_srs->srs_soft_ring_tail->s_ring_next = softring;	\
		mac_srs->srs_soft_ring_tail = softring;			\
	}								\
	mac_srs->srs_soft_ring_count++;					\
}

/*
 * mac_soft_ring_worker_wakeup
 *
 * Wake up the soft ring worker thread to process the queue as long
 * as no one else is processing it and upper layer (client) is still
 * ready to receive packets.
 */
void
mac_soft_ring_worker_wakeup(mac_soft_ring_t *ringp)
{
	ASSERT(MUTEX_HELD(&ringp->s_ring_lock));
	if (!(ringp->s_ring_state & S_RING_PROC) &&
	    !(ringp->s_ring_state & S_RING_BLANK) &&
	    (ringp->s_ring_tid == NULL)) {
		if (ringp->s_ring_wait != 0) {
			ringp->s_ring_tid =
			    timeout(mac_soft_ring_fire, ringp,
			    ringp->s_ring_wait);
		} else {
			/* Schedule the worker thread. */
			cv_signal(&ringp->s_ring_async);
		}
	}
}

/*
 * Create a soft ring, do the necessary setup and bind the worker
 * thread to the assigned CPU.
 */
static mac_soft_ring_t *
mac_soft_ring_create_i(uint16_t id, clock_t wait,
    const mac_soft_ring_state_t type, pri_t pri, mac_client_impl_t *mcip,
    mac_soft_ring_set_t *mac_srs, processorid_t cpuid)
{
	mac_soft_ring_t		*ringp;
	char			name[S_RING_NAMELEN];

	VERIFY3U(type & SR_STATE, ==, 0);

	bzero(name, 64);
	ringp = kmem_cache_alloc(mac_soft_ring_cache, KM_SLEEP);

	if (type & ST_RING_TX) {
		(void) snprintf(name, sizeof (name),
		    "mac_tx_soft_ring_%d_%p", id, (void *)mac_srs);
	} else {
		(void) snprintf(name, sizeof (name),
		    "mac_rx_soft_ring_%d_%p", id, (void *)mac_srs);
	}

	bzero(ringp, sizeof (mac_soft_ring_t));
	(void) strncpy(ringp->s_ring_name, name, S_RING_NAMELEN + 1);
	ringp->s_ring_name[S_RING_NAMELEN] = '\0';
	mutex_init(&ringp->s_ring_lock, NULL, MUTEX_DEFAULT, NULL);
	ringp->s_ring_notify_cb_info.mcbi_lockp = &ringp->s_ring_lock;

	ringp->s_ring_state = type;
	ringp->s_ring_wait = MSEC_TO_TICK(wait);
	ringp->s_ring_mcip = mcip;
	ringp->s_ring_set = mac_srs;
	ringp->s_ring_idx = id;

	/*
	 * Protect against access from DR callbacks (mac_walk_srs_bind/unbind)
	 * which can't grab the mac perimeter
	 */
	mutex_enter(&mac_srs->srs_lock);
	ADD_SOFTRING_TO_SET(mac_srs, ringp);
	mutex_exit(&mac_srs->srs_lock);

	/*
	 * set the bind CPU to -1 to indicate
	 * no thread affinity set
	 */
	ringp->s_ring_cpuid = ringp->s_ring_cpuid_save = -1;
	ringp->s_ring_worker = thread_create(NULL, 0,
	    mac_soft_ring_worker, ringp, 0, &p0, TS_RUN, pri);
	if (cpuid != -1)
		(void) mac_soft_ring_bind(ringp, cpuid);

	return (ringp);
}

mac_soft_ring_t *
mac_soft_ring_create_rx(uint16_t id, clock_t wait, pri_t pri,
    mac_client_impl_t *mcip, mac_soft_ring_set_t *mac_srs, processorid_t cpuid,
    mac_direct_rx_t rx_func, void *x_arg1)
{
	mac_soft_ring_t *ringp = mac_soft_ring_create_i(id, wait, 0, pri,
	    mcip, mac_srs, cpuid);

	ringp->s_ring_rx_func = rx_func;
	ringp->s_ring_rx_arg1 = x_arg1;
	ringp->s_ring_rx_arg2 = NULL;
	if ((mac_srs->srs_type & SRST_ENQUEUE) != 0) {
		ringp->s_ring_state |= ST_RING_WORKER_ONLY;
	}

	mac_soft_ring_stat_create(ringp);

	return (ringp);
}

mac_soft_ring_t *
mac_soft_ring_create_tx(uint16_t id, clock_t wait,
    const mac_soft_ring_state_t type, pri_t pri, mac_client_impl_t *mcip,
    mac_soft_ring_set_t *mac_srs, processorid_t cpuid, mac_ring_t *ring)
{
	VERIFY3U((type & ST_RING_TX), ==, 0);
	VERIFY(ring != NULL);

	mac_soft_ring_t *ringp = mac_soft_ring_create_i(id, wait,
	    type | ST_RING_TX, pri, mcip, mac_srs, cpuid);

	ringp->s_ring_tx_arg1 = mcip;
	ringp->s_ring_tx_arg2 = ring;
	ringp->s_ring_tx_max_q_cnt = mac_tx_soft_ring_max_q_cnt;
	ringp->s_ring_tx_hiwat =
	    (mac_tx_soft_ring_hiwat > mac_tx_soft_ring_max_q_cnt) ?
	    mac_tx_soft_ring_max_q_cnt : mac_tx_soft_ring_hiwat;
	if (mcip->mci_state_flags & MCIS_IS_AGGR_CLIENT) {
		mac_srs_tx_t *tx = &mac_srs->srs_tx;
		VERIFY3P(tx->st_soft_rings[ring->mr_index], ==, NULL);
		tx->st_soft_rings[ring->mr_index] = ringp;
	}

	mac_soft_ring_stat_create(ringp);

	return (ringp);
}

/*
 * mac_soft_ring_free
 *
 * Free the soft ring once we are done with it.
 */
void
mac_soft_ring_free(mac_soft_ring_t *softring)
{
	const mac_soft_ring_set_t *srs = softring->s_ring_set;
	VERIFY3U((softring->s_ring_state &
	    (S_RING_CONDEMNED | S_RING_CONDEMNED_DONE | S_RING_PROC)), ==,
	    (S_RING_CONDEMNED | S_RING_CONDEMNED_DONE));
	mac_drop_chain(softring->s_ring_first, "softring free");
	softring->s_ring_tx_arg2 = NULL;
	mac_soft_ring_stat_delete(softring);
	mac_callback_free(softring->s_ring_notify_cb_list);

	/*
	 * Fold any acquired stats into the flent. Only consider Rx here,
	 * since we don't have any notion of a Tx action other than drop
	 * (which is covered in the flowtree walk).
	 */
	if ((softring->s_ring_state & ST_RING_TX) == 0) {
		atomic_add_64(&srs->srs_flent->fe_act_pkts_in,
		    softring->s_ring_total_inpkt);
		atomic_add_64(&srs->srs_flent->fe_act_bytes_in,
		    softring->s_ring_total_rbytes);
	}
	softring->s_ring_total_inpkt = 0;
	softring->s_ring_total_rbytes = 0;

	kmem_cache_free(mac_soft_ring_cache, softring);
}

int mac_soft_ring_thread_bind = 1;

/*
 * mac_soft_ring_bind
 *
 * Bind a soft ring worker thread to supplied CPU.
 */
cpu_t *
mac_soft_ring_bind(mac_soft_ring_t *ringp, processorid_t cpuid)
{
	cpu_t *cp;
	boolean_t clear = B_FALSE;

	VERIFY(MUTEX_HELD(&cpu_lock));

	if (mac_soft_ring_thread_bind == 0) {
		DTRACE_PROBE1(mac__soft__ring__no__cpu__bound,
		    mac_soft_ring_t *, ringp);
		return (NULL);
	}

	cp = cpu_get(cpuid);
	if (cp == NULL || !cpu_is_online(cp))
		return (NULL);

	mutex_enter(&ringp->s_ring_lock);
	ringp->s_ring_state |= S_RING_BOUND;
	if (ringp->s_ring_cpuid != -1)
		clear = B_TRUE;
	ringp->s_ring_cpuid = cpuid;
	mutex_exit(&ringp->s_ring_lock);

	if (clear)
		thread_affinity_clear(ringp->s_ring_worker);

	DTRACE_PROBE2(mac__soft__ring__cpu__bound, mac_soft_ring_t *,
	    ringp, processorid_t, cpuid);

	thread_affinity_set(ringp->s_ring_worker, cpuid);

	return (cp);
}

/*
 * mac_soft_ring_unbind
 *
 * Un Bind a soft ring worker thread.
 */
void
mac_soft_ring_unbind(mac_soft_ring_t *ringp)
{
	ASSERT(MUTEX_HELD(&cpu_lock));

	mutex_enter(&ringp->s_ring_lock);
	if (!(ringp->s_ring_state & S_RING_BOUND)) {
		ASSERT(ringp->s_ring_cpuid == -1);
		mutex_exit(&ringp->s_ring_lock);
		return;
	}

	ringp->s_ring_cpuid = -1;
	ringp->s_ring_state &= ~S_RING_BOUND;
	thread_affinity_clear(ringp->s_ring_worker);
	mutex_exit(&ringp->s_ring_lock);
}

/*
 * PRIVATE FUNCTIONS
 */

static void
mac_soft_ring_fire(void *arg)
{
	mac_soft_ring_t	*ringp = arg;

	mutex_enter(&ringp->s_ring_lock);
	if (ringp->s_ring_tid == NULL) {
		mutex_exit(&ringp->s_ring_lock);
		return;
	}

	ringp->s_ring_tid = NULL;

	if (!(ringp->s_ring_state & S_RING_PROC)) {
		cv_signal(&ringp->s_ring_async);
	}
	mutex_exit(&ringp->s_ring_lock);
}

/*
 * Drain the soft ring pointed to by ringp.
 *
 *    o s_ring_first: pointer to the queued packet chain.
 *
 *    o s_ring_rx_func: pointer to to the client's Rx routine.
 *
 *    o s_ring_rx_{arg1,arg2}: opaque values specific to the client.
 */
void
mac_rx_soft_ring_drain(mac_soft_ring_t *ringp)
{
	mac_soft_ring_set_t	*mac_srs = ringp->s_ring_set;

	ringp->s_ring_run = curthread;
	ASSERT(mutex_owned(&ringp->s_ring_lock));
	ASSERT(!(ringp->s_ring_state & S_RING_PROC));

	timeout_id_t tid = ringp->s_ring_tid;
	if (tid != NULL) {
		ringp->s_ring_tid = NULL;
	}

	ringp->s_ring_state |= S_RING_PROC;

	const mac_direct_rx_t proc = ringp->s_ring_rx_func;
	void *arg1 = ringp->s_ring_rx_arg1;
	mac_resource_handle_t arg2 = ringp->s_ring_rx_arg2;

	while ((ringp->s_ring_first != NULL) &&
	    !(ringp->s_ring_state & S_RING_PAUSE)) {
		mblk_t *mp = ringp->s_ring_first;
		const uint32_t cnt = ringp->s_ring_count;

		ringp->s_ring_first = NULL;
		ringp->s_ring_last = NULL;
		ringp->s_ring_count = 0;
		ringp->s_ring_size = 0;
		mutex_exit(&ringp->s_ring_lock);

		if (tid != NULL) {
			(void) untimeout(tid);
			tid = NULL;
		}

		(*proc)(arg1, arg2, mp, NULL);

		/*
		 * Update the SRS (or its complete parent's) poll
		 * packet count to make room for more to be enqueued.
		 */
		mac_update_srs_count(mac_srs, cnt);

		mutex_enter(&ringp->s_ring_lock);
	}
	ringp->s_ring_state &= ~S_RING_PROC;
	if ((ringp->s_ring_state & S_RING_CLIENT_WAIT) != 0) {
		cv_signal(&ringp->s_ring_client_cv);
	}
	ringp->s_ring_run = NULL;
}

/*
 * The soft ring worker routine to process any queued packets. In
 * normal case, the worker thread is bound to a CPU. If the soft ring
 * handles TCP packets then the worker thread is bound to the same CPU
 * as the TCP squeue.
 */
static void
mac_soft_ring_worker(mac_soft_ring_t *ringp)
{
	kmutex_t *lock = &ringp->s_ring_lock;
	kcondvar_t *async = &ringp->s_ring_async;
	mac_soft_ring_set_t *srs = ringp->s_ring_set;
	callb_cpr_t cprinfo;

	CALLB_CPR_INIT(&cprinfo, lock, callb_generic_cpr, "mac_soft_ring");
	mutex_enter(lock);

	const bool is_rx = (ringp->s_ring_state & ST_RING_TX) == 0;
start:
	for (;;) {
		while (((ringp->s_ring_first == NULL ||
		    (ringp->s_ring_state & (S_RING_BLOCK|S_RING_BLANK))) &&
		    !(ringp->s_ring_state & S_RING_PAUSE)) ||
		    (ringp->s_ring_state & S_RING_PROC)) {

			CALLB_CPR_SAFE_BEGIN(&cprinfo);
			cv_wait(async, lock);
			CALLB_CPR_SAFE_END(&cprinfo, lock);
		}

		/*
		 * Either we have work to do, or we have been asked to
		 * shutdown temporarily or permanently
		 */
		if (ringp->s_ring_state & S_RING_PAUSE)
			goto done;

		if (is_rx) {
			mac_rx_soft_ring_drain(ringp);
		} else {
			mac_tx_soft_ring_drain(ringp);
		}
	}
done:
	mutex_exit(lock);
	mutex_enter(&srs->srs_lock);
	mutex_enter(lock);

	ringp->s_ring_state |= S_RING_QUIESCE_DONE;
	if (!(ringp->s_ring_state & S_RING_CONDEMNED)) {
		srs->srs_soft_ring_quiesced_count++;
		cv_broadcast(&srs->srs_async);
		mutex_exit(&srs->srs_lock);
		while (!(ringp->s_ring_state &
		    (S_RING_RESTART | S_RING_CONDEMNED)))
			cv_wait(&ringp->s_ring_async, &ringp->s_ring_lock);
		mutex_exit(lock);
		mutex_enter(&srs->srs_lock);
		mutex_enter(lock);
		srs->srs_soft_ring_quiesced_count--;
		if (ringp->s_ring_state & S_RING_RESTART) {
			ASSERT(!(ringp->s_ring_state & S_RING_CONDEMNED));
			ringp->s_ring_state &= ~(S_RING_RESTART |
			    S_RING_QUIESCE | S_RING_QUIESCE_DONE);
			cv_broadcast(&srs->srs_async);
			mutex_exit(&srs->srs_lock);
			goto start;
		}
	}
	ASSERT3U(ringp->s_ring_state & S_RING_CONDEMNED, !=, 0);
	ringp->s_ring_state |= S_RING_CONDEMNED_DONE;
	CALLB_CPR_EXIT(&cprinfo);
	srs->srs_soft_ring_condemned_count++;
	cv_broadcast(&srs->srs_async);
	mutex_exit(&srs->srs_lock);

	mutex_enter(lock);
	/*
	 * S_RING_PAUSE takes priority over serving any packets. Thus, there
	 * is a faint possibility that we still have mblks on the softring. Free
	 * them and return credits to the complete SRS if required.
	 */
	freemsgchain(ringp->s_ring_first);

	const uint32_t cnt = ringp->s_ring_count;
	mac_soft_ring_set_t *parent = srs->srs_complete_parent;
	if (cnt != 0) {
		mac_update_srs_count(parent, cnt);
	}

	ringp->s_ring_first = NULL;
	ringp->s_ring_last = NULL;
	ringp->s_ring_count = 0;
	ringp->s_ring_size = 0;

	mutex_exit(lock);

	thread_exit();
}

/*
 * mac_soft_ring_intr_enable and mac_soft_ring_intr_disable
 *
 * these functions are called to toggle the sending of packets to the
 * client. They are called by the client. the client gets the name
 * of these routine and corresponding cookie (pointing to softring)
 * during capability negotiation at setup time.
 *
 * Enabling is allow the processing thread to send packets to the
 * client while disabling does the opposite.
 */
static int
mac_soft_ring_intr_enable(mac_rx_fifo_handle_t arg)
{
	mac_soft_ring_t *ringp = (mac_soft_ring_t *)arg;
	mutex_enter(&ringp->s_ring_lock);
	ringp->s_ring_state &= ~S_RING_BLANK;
	if (ringp->s_ring_first != NULL)
		mac_soft_ring_worker_wakeup(ringp);
	mutex_exit(&ringp->s_ring_lock);
	return (0);
}

static boolean_t
mac_soft_ring_intr_disable(mac_rx_fifo_handle_t arg, uint32_t flags)
{
	mac_soft_ring_t *ringp = (mac_soft_ring_t *)arg;
	const boolean_t force = (flags & MFD_FORCE) != 0;
	boolean_t sring_blanked = B_FALSE;
	/*
	 * Stop worker thread from sending packets above.
	 * Squeue will poll soft ring when it needs packets.
	 */
	mutex_enter(&ringp->s_ring_lock);
	if (force || !(ringp->s_ring_state & S_RING_PROC)) {
		ringp->s_ring_state |= S_RING_BLANK;
		sring_blanked = B_TRUE;
	}
	mutex_exit(&ringp->s_ring_lock);
	return (sring_blanked);
}

/*
 * mac_soft_ring_poll
 *
 * This routine is called by the client to poll for packets from
 * the soft ring. The function name and cookie corresponding to
 * the soft ring is exchanged during capability negotiation during
 * setup.
 */
static mblk_t *
mac_soft_ring_poll(mac_rx_fifo_handle_t arg, size_t bytes_to_pickup)
{
	mac_soft_ring_t *ringp = (mac_soft_ring_t *)arg;
	mblk_t	*head, *tail;
	mblk_t	*mp;
	size_t	sz = 0;
	int	cnt = 0;
	mac_soft_ring_set_t	*mac_srs = ringp->s_ring_set;

	ASSERT(mac_srs != NULL);

	mutex_enter(&ringp->s_ring_lock);
	head = tail = mp = ringp->s_ring_first;
	if (head == NULL) {
		mutex_exit(&ringp->s_ring_lock);
		return (NULL);
	}

	if (ringp->s_ring_size <= bytes_to_pickup) {
		head = ringp->s_ring_first;
		ringp->s_ring_first = NULL;
		ringp->s_ring_last = NULL;
		cnt = ringp->s_ring_count;
		ringp->s_ring_count = 0;
		sz = ringp->s_ring_size;
		ringp->s_ring_size = 0;
	} else {
		while (mp && sz <= bytes_to_pickup) {
			sz += msgdsize(mp);
			cnt++;
			tail = mp;
			mp = mp->b_next;
		}
		ringp->s_ring_count -= cnt;
		ringp->s_ring_size -= sz;
		tail->b_next = NULL;
		if (mp == NULL) {
			ringp->s_ring_first = NULL;
			ringp->s_ring_last = NULL;
			ASSERT3U(ringp->s_ring_count, ==, 0);
		} else {
			ringp->s_ring_first = mp;
		}
	}

	mutex_exit(&ringp->s_ring_lock);
	/*
	 * Update the SRS (or its complete parent's) poll
	 * packet count to make room for more to be enqueued.
	 */
	mac_update_srs_count(mac_srs, cnt);
	return (head);
}

/*
 * Return facts about the ring and underlying SRS which clients need to
 * effectively distribute their resources.
 */
static mac_fifo_query_res_t
mac_soft_ring_query(const mac_rx_fifo_handle_t arg, mac_fifo_query_t ty,
    void *data, size_t data_len)
{
	const mac_soft_ring_t *ringp = (const mac_soft_ring_t *)arg;
	const mac_soft_ring_set_t *srs = ringp->s_ring_set;
	ASSERT(!mac_srs_is_tx(srs));

	switch (ty) {
	case MFQ_IS_HW:
		if (data_len < sizeof (bool)) {
			return (MFQR_TOO_SMALL);
		}
		bool *is_hw = data;
		*is_hw = srs->srs_rx.sr_ring != NULL;
		break;
	default:
		return (MFQR_UNRECOGNISED);
	}

	return (MFQR_OK);
}

/*
 * Wait for any current packet processing driven by MAC on a softring to cease.
 *
 * When combined with a command to blank the ring, this ensures that MAC will
 * only enqueue packets and cease calling s_ring_rx_func.
 */
static void
mac_soft_ring_await(mac_rx_fifo_handle_t arg)
{
	mac_soft_ring_t *ringp = (mac_soft_ring_t *)arg;
	mutex_enter(&ringp->s_ring_lock);
	mac_soft_ring_await_locked(ringp);
	mutex_exit(&ringp->s_ring_lock);
}

void
mac_soft_ring_await_locked(mac_soft_ring_t *ringp)
{
	VERIFY(!mac_srs_is_tx(ringp->s_ring_set));
	VERIFY(MUTEX_HELD(&ringp->s_ring_lock));

	while ((ringp->s_ring_state & S_RING_PROC) != 0) {
		ringp->s_ring_state |= S_RING_CLIENT_WAIT;
		cv_wait(&ringp->s_ring_client_cv, &ringp->s_ring_lock);
	}

	ringp->s_ring_state &= ~S_RING_CLIENT_WAIT;
}

/*
 * mac_soft_ring_signal
 *
 * Typically used to set the soft ring state to QUIESCE, CONDEMNED, or
 * RESTART.
 *
 * In the Rx side, the quiescing is done bottom up. After the Rx upcalls
 * from the driver are done, then the Rx SRS is quiesced and only then can
 * we signal the soft rings. Thus this function can't be called arbitrarily
 * without satisfying the prerequisites. On the Tx side, the threads from
 * top need to quiesced, then the Tx SRS and only then can we signal the
 * Tx soft rings.
 */
void
mac_soft_ring_signal(mac_soft_ring_t *softring,
    const mac_soft_ring_state_t sr_flag)
{
	mutex_enter(&softring->s_ring_lock);
	softring->s_ring_state |= sr_flag;
	cv_signal(&softring->s_ring_async);
	mutex_exit(&softring->s_ring_lock);
}

/*
 * mac_tx_soft_ring_drain
 *
 * The transmit side drain routine in case the soft ring was being
 * used to transmit packets.
 */
static void
mac_tx_soft_ring_drain(mac_soft_ring_t *ringp)
{
	mblk_t			*mp;
	void			*arg1;
	void			*arg2;
	mblk_t			*tail;
	uint_t			saved_pkt_count, saved_size;
	mac_tx_stats_t		stats;
	mac_soft_ring_set_t	*mac_srs = ringp->s_ring_set;

	saved_pkt_count = saved_size = 0;
	ringp->s_ring_run = curthread;
	ASSERT(mutex_owned(&ringp->s_ring_lock));
	ASSERT(!(ringp->s_ring_state & S_RING_PROC));

	ringp->s_ring_state |= S_RING_PROC;
	arg1 = ringp->s_ring_tx_arg1;
	arg2 = ringp->s_ring_tx_arg2;

	while (ringp->s_ring_first != NULL) {
		mp = ringp->s_ring_first;
		tail = ringp->s_ring_last;
		saved_pkt_count = ringp->s_ring_count;
		saved_size = ringp->s_ring_size;
		ringp->s_ring_first = NULL;
		ringp->s_ring_last = NULL;
		ringp->s_ring_count = 0;
		ringp->s_ring_size = 0;
		mutex_exit(&ringp->s_ring_lock);

		mp = mac_tx_send(arg1, arg2, mp, &stats);

		mutex_enter(&ringp->s_ring_lock);
		if (mp != NULL) {
			/* Device out of tx desc, set block */
			tail->b_next = ringp->s_ring_first;
			ringp->s_ring_first = mp;
			ringp->s_ring_count +=
			    (saved_pkt_count - stats.mts_opackets);
			ringp->s_ring_size += (saved_size - stats.mts_obytes);
			if (ringp->s_ring_last == NULL)
				ringp->s_ring_last = tail;

			if (ringp->s_ring_tx_woken_up) {
				ringp->s_ring_tx_woken_up = B_FALSE;
			} else {
				ringp->s_ring_state |= S_RING_BLOCK;
				ringp->s_st_stat.mts_blockcnt++;
			}

			ringp->s_ring_state &= ~S_RING_PROC;
			ringp->s_ring_run = NULL;
			return;
		} else {
			ringp->s_ring_tx_woken_up = B_FALSE;
			SRS_TX_STATS_UPDATE(mac_srs, &stats);
			SOFTRING_TX_STATS_UPDATE(ringp, &stats);
		}
	}

	if (ringp->s_ring_count == 0 && ringp->s_ring_state &
	    (S_RING_TX_HIWAT | S_RING_WAKEUP_CLIENT | S_RING_ENQUEUED)) {
		mac_client_impl_t *mcip =  ringp->s_ring_mcip;
		boolean_t wakeup_required = B_FALSE;

		if (ringp->s_ring_state &
		    (S_RING_TX_HIWAT|S_RING_WAKEUP_CLIENT)) {
			wakeup_required = B_TRUE;
		}
		ringp->s_ring_state &=
		    ~(S_RING_TX_HIWAT | S_RING_WAKEUP_CLIENT | S_RING_ENQUEUED);
		mutex_exit(&ringp->s_ring_lock);
		if (wakeup_required) {
			mac_tx_invoke_callbacks(mcip, (mac_tx_cookie_t)ringp);
			/*
			 * If the client is not the primary MAC client, then we
			 * need to send the notification to the clients upper
			 * MAC, i.e. mci_upper_mip.
			 */
			mac_tx_notify(mcip->mci_upper_mip != NULL ?
			    mcip->mci_upper_mip : mcip->mci_mip);
		}
		mutex_enter(&ringp->s_ring_lock);
	}
	ringp->s_ring_state &= ~S_RING_PROC;
	ringp->s_ring_run = NULL;
}

void
mac_srs_bw_lock(const mac_soft_ring_set_t *srs)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mutex_enter(&srs->srs_bw[i]->mac_bw_lock);
	}
}

void
mac_srs_bw_unlock(const mac_soft_ring_set_t *srs)
{
	for (size_t i = srs->srs_bw_len; i > 0; i--) {
		mutex_exit(&srs->srs_bw[i - 1]->mac_bw_lock);
	}
}

/*
 * Decrement the cumulative packet count in SRS and its softrings. If the
 * `sr_poll_pkt_cnt` goes below lowat, then check if the interface was left in a
 * polling mode and no one is really processing the queue (to get the interface
 * out of poll mode). If no one is processing the queue, then acquire
 * `SRS_PROC` and signal the poll thread to check the interface for packets and
 * get the interface back to interrupt mode if nothing is found.
 */
void
mac_update_srs_count(mac_soft_ring_set_t *mac_srs, const uint32_t cnt)
{
	/*
	 * Poll packet occupancy is not tracked by Tx SRSes.
	 */
	if (mac_srs_is_tx(mac_srs)) {
		return;
	}

	/*
	 * The poll packet count on a logical SRS serves no real function. We
	 * want to feed this information back to control the poll thread of its
	 * complete SRS.
	 */
	mac_soft_ring_set_t *true_target = mac_srs_is_logical(mac_srs) ?
	    mac_srs->srs_complete_parent : mac_srs;
	ASSERT3P(true_target, !=, NULL);
	ASSERT(!mac_srs_is_tx(true_target));
	ASSERT(!mac_srs_is_logical(true_target));

	mac_srs_rx_t *srs_rx = &true_target->srs_rx;

	/*
	 * Update the count of queued packets, but only attempt to lock the SRS
	 * and signal the poll thread when necessary.
	 *
	 * We know that at least one thread will send the signal even with
	 * several competing softrings:
	 *
	 * - If no softring can reduce sr_poll_pkt_cnt below the watermark, no
	 *   signal will be sent.
	 *
	 * - If the sum of cnt values across all softrings is enough to bring
	 *   sr_poll_pkt_cnt below the watermark, then each softring thread
	 *   which sees a low enough sr_poll_pkt_cnt will attempt to send the
	 *   signal to poll for more packets. The first such thread to call in
	 *   will do so, and any others will back off until the poll thread
	 *   clears SRS_GET_PKTS.
	 *
	 * - If SRS enqueue increments sr_poll_pkt_cnt, then the poll thread
	 *   *is/was active*, has enqueued more packets, and will either poll
	 *   again of its own accord or will be alerted to do so once _those_
	 *   packets are dequeued.
	 */
	const uint32_t point_value =
	    atomic_add_32_nv(&srs_rx->sr_poll_pkt_cnt, -cnt);
	if (point_value <= srs_rx->sr_poll_thres) {
		mutex_enter(&true_target->srs_lock);
		/*
		 * Check that the poll condition still holds, and whether
		 * the SRS is in in poll mode (with the poll thread asleep).
		 */
		if ((srs_rx->sr_poll_pkt_cnt <= srs_rx->sr_poll_thres) &&
		    ((true_target->srs_state &
		    (SRS_POLLING|SRS_PROC|SRS_GET_PKTS)) == SRS_POLLING)) {
			true_target->srs_state |= (SRS_PROC|SRS_GET_PKTS);
			cv_signal(&true_target->srs_cv);
			srs_rx->sr_below_hiwat++;
		}
		mutex_exit(&true_target->srs_lock);
	}
}
