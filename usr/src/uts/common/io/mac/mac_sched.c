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
 * Copyright 2013 Nexenta Systems, Inc. All rights reserved.
 * Copyright 2026 Oxide Computer Company
 */

/*
 * MAC data path
 *
 * The MAC data path is concerned with the flow of traffic from mac clients --
 * DLS, IP, etc. -- to various GLDv3 device drivers -- e1000g, vnic, aggr,
 * ixgbe, etc. -- and from the GLDv3 device drivers back to clients.
 *
 * -----------
 * Terminology
 * -----------
 *
 * MAC uses a lot of different, but related terms that are associated with the
 * design and structure of the data path. Before we cover other aspects, first
 * let's review the terminology that MAC uses.
 *
 * MAC
 *
 *	This driver. It interfaces with device drivers and provides abstractions
 *	that the rest of the system consumes. All data links -- things managed
 *	with dladm(8), are accessed through MAC.
 *
 * GLDv3 DEVICE DRIVER
 *
 *	A GLDv3 device driver refers to a driver, both for pseudo-devices and
 *	real devices, which implement the GLDv3 driver API. Common examples of
 *	these are igb and ixgbe, which are drivers for various Intel networking
 *	cards. These devices may or may not have various features, such as
 *	hardware rings and checksum offloading. For MAC, a GLDv3 device is the
 *	final point for the transmission of a packet and the starting point for
 *	the receipt of a packet.
 *
 * FLOWS
 *
 *	At a high level, a flow refers to a series of packets that are related.
 *	Often times the term is used in the context of TCP to indicate a unique
 *	TCP connection and the traffic over it. However, a flow can exist at
 *	other levels of the system as well. MAC has a notion of a default flow
 *	which is used for all unicast traffic addressed to the address of a MAC
 *	device. For example, when a VNIC is created, a default flow is created
 *	for the VNIC's MAC address. In addition, flows are created for broadcast
 *	groups and a user may create a flow with flowadm(8).
 *
 *	Each flow has an action associated with it, which determines where MAC
 *	will deliver any matching traffic in the receive path. This action may
 *	be to:
 *
 *	 - Deliver: packet chains should be handled by a specified callback.
 *	   Clients can optionally register a mac_resource_cb_t to interact with
 *	   any associated softrings for, e.g., polling.
 *
 *	 - Drop: packet chains should be discarded.
 *
 *	 - Delegate: packet chains should be routed to the action of another
 *	   flow, that of the most specific DELIVER flow which also matches these
 *	   packets. These should honour the bandwidth and resource mappings of
 *	   the actual matched flow.
 *
 *	When a MAC client is brought up, the default behaviour is to DELIVER via
 *	mac_rx_deliver to a callback set on the client itself via mac_rx_set.
 *	Flows and subflows may have their actions reconfigured by clients at
 *	runtime, and subflows can delegate traffic to use the action and client
 *	polling contract of the most specific parent flow present.
 *
 * CLASSIFICATION
 *
 *	Classification refers to the notion of identifying an incoming frame
 *	based on its destination address and optionally its source addresses and
 *	doing different processing based on that information. Classification can
 *	be done in both hardware and software. In general, we usually only
 *	classify based on the layer two destination, eg. for Ethernet, the
 *	destination MAC address.
 *
 *	The system also will do classification based on layer three and layer
 *	four properties. This is used to support things like flowadm(8), which
 *	allows setting QoS and other properties on a per-flow basis.
 *
 * RING
 *
 *	Conceptually, a ring represents a series of framed messages, often in a
 *	contiguous chunk of memory that acts as a circular buffer. Rings come in
 *	a couple of forms. Generally they are either a hardware construct (hw
 *	ring) or they are a software construct (sw ring) maintained by MAC.
 *
 * HW RING
 *
 *	A hardware ring is a set of resources provided by a GLDv3 device driver
 *	(even if it is a pseudo-device). A hardware ring comes in two different
 *	forms: receive (rx) rings and transmit (tx) rings. An rx hw ring is
 *	something that has a unique DMA (direct memory access) region and
 *	generally supports some form of classification (though it isn't always
 *	used), as well as a means of generating an interrupt specific to that
 *	ring. For example, the device may generate a specific MSI-X for a PCI
 *	express device. A tx ring is similar, except that it is dedicated to
 *	transmission. It may also be a vector for enabling features such as VLAN
 *	tagging and large transmit offloading. It usually has its own dedicated
 *	interrupts for transmit being completed.
 *
 * SW RING
 *
 *	A software ring is a construction of MAC. It represents the same thing
 *	that a hardware ring generally does, a collection of frames. However,
 *	instead of being in a contiguous ring of memory, they're instead linked
 *	by using the mblk_t's b_next pointer. Each frame may itself be multiple
 *	mblk_t's linked together by the b_cont pointer. A software ring always
 *	represents a collection of classified packets; however, it varies as to
 *	whether it uses only layer two information, or a combination of that and
 *	additional layer three and layer four data.
 *
 * FANOUT
 *
 *	Fanout is the idea of spreading out the load of processing frames based
 *	on the source and destination information contained in the layer two,
 *	three, and four headers, such that the data can then be processed in
 *	parallel using multiple hardware threads.
 *
 *	A fanout algorithm hashes the headers and uses that to place different
 *	flows into a bucket. The most important thing is that packets that are
 *	in the same flow end up in the same bucket. If they do not, performance
 *	can be adversely affected. Consider the case of TCP.  TCP severely
 *	penalizes a connection if the data arrives out of order. If a given flow
 *	is processed on different CPUs, then the data will appear out of order,
 *	hence the invariant that fanout always hash a given flow to the same
 *	bucket and thus get processed on the same CPU.
 *
 * RECEIVE SIDE SCALING (RSS)
 *
 *
 *	Receive side scaling is a term that isn't common in illumos, but is used
 *	by vendors and was popularized by Microsoft. It refers to the idea of
 *	spreading the incoming receive load out across multiple interrupts which
 *	can be directed to different CPUs. This allows a device to leverage
 *	hardware rings even when it doesn't support hardware classification. The
 *	hardware uses an algorithm to perform fanout that ensures the flow
 *	invariant is maintained.
 *
 * SOFT RING SET
 *
 *	A soft ring set, commonly abbreviated SRS, is the combination of a
 *	packet queue with a collection of rings, and is used for both
 *	transmitting and receiving. It is maintained in the structure
 *	mac_soft_ring_set_t. A soft ring set is usually associated with flows,
 *	and coordinates both the use of hardware and software rings. Because the
 *	use of hardware rings can change as devices such as VNICs come and go,
 *	we always ensure that the set has software classification rules that
 *	correspond to the hardware classification rules from rings.
 *
 *	Soft ring sets are also used for the enforcement of various QoS
 *	properties. For example, if a bandwidth limit has been placed on a
 *	specific flow or device, then that will be enforced by the soft ring
 *	set.
 *
 *	A soft ring set can be one of three kinds, depending on its role in
 *	processing traffic in response to classification.
 *
 *	Complete: The SRS belongs to the classifier for a MAC client; either
 *		the client's software classifier, or it is associated with rings
 *		on the device itself. These are visible on flow_entry_t structs.
 *		In the receive case the SRS has a thread for polling the device
 *		during periods of high load, and each ring maps to a thread
 *		which performs the flow's assigned callback on matched packets.
 *		In the transmit case, each ring is a Tx ring provided by the
 *		hardware.
 *	Logical: The SRS is reached by classification against a flowtree in
 *		the receive path, and its rings are each a thread which performs
 *		the flow's assigned callback on matched packets.
 *	Forward: The SRS is again used via flowtree, comprises only a
 *		packet queue and a worker thread, and exists only to withhold
 *		packets of subflows until there is room in any applied bandwidth
 *		controls. These have no softrings.
 *
 *	Logical and forward SRSes appear only in the flowtrees of complete
 *	SRSes, and are said to belong to that complete SRS.
 *
 * SERVICE ATTACHMENT POINT (SAP)
 *
 *	The service attachment point is a DLPI (Data Link Provider Interface)
 *	concept; however, it comes up quite often in MAC. Most MAC devices speak
 *	a protocol that has some notion of different channels or message type
 *	identifiers. For example, Ethernet defines an EtherType which is a part
 *	of the Ethernet header and defines the particular protocol of the data
 *	payload. If the EtherType is set to 0x0800, then it defines that the
 *	contents of that Ethernet frame is IPv4 traffic. For Ethernet, the
 *	EtherType is the SAP.
 *
 *	In DLPI, a given consumer attaches to a specific SAP. In illumos, the ip
 *	and arp drivers attach to the EtherTypes for IPv4, IPv6, and ARP. Using
 *	libdlpi(3LIB) user software can attach to arbitrary SAPs. With the
 *	exception of 802.1Q VLAN tagged traffic, MAC itself does not directly
 *	consume the SAP; however, it uses that information as part of hashing
 *	and it may be used as part of the construction of flows.
 *
 * PRIMARY MAC CLIENT
 *
 *	The primary mac client refers to a mac client whose unicast address
 *	matches the address of the device itself. For example, if the system has
 *	instance of the e1000g driver such as e1000g0, e1000g1, etc., the
 *	primary mac client is the one named after the device itself. VNICs that
 *	are created on top of such devices are not the primary client.
 *
 * TRANSMIT DESCRIPTORS
 *
 *	Transmit descriptors are a resource that most GLDv3 device drivers have.
 *	Generally, a GLDv3 device driver takes a frame that's meant to be output
 *	and puts a copy of it into a region of memory. Each region of memory
 *	usually has an associated descriptor that the device uses to manage
 *	properties of the frames. Devices have a limited number of such
 *	descriptors. They get reclaimed once the device finishes putting the
 *	frame on the wire.
 *
 *	If the driver runs out of transmit descriptors, for example, the OS is
 *	generating more frames than it can put on the wire, then it will return
 *	them back to the MAC layer.
 *
 * ---------------------------------
 * Rings, Classification, and Fanout
 * ---------------------------------
 *
 * The heart of MAC is made up of rings, and not those that Elven-kings wear.
 *
 * When receiving a packet, MAC breaks the work into two different phases. The
 * first phase is classification, and then the second phase is generally fanout.
 * When a frame comes in from a GLDv3 Device, MAC needs to determine where that
 * frame should be delivered. If it's a unicast frame (say a normal TCP/IP
 * packet), then it will be delivered to a single MAC client; however, if it's a
 * broadcast or multicast frame, then MAC may need to deliver it to multiple MAC
 * clients. MAC does so by enqueueing the frame in the packet queue of a
 * complete SRS associated with the MAC client's flow. Each MAC client may then
 * have a collection of subflows, and we use a flow tree to determine which SRS
 * (and thus callback, QoS properties, and related) best apply to that packet.
 *
 * On transmit, classification isn't quite as important, but may still be used.
 * Unlike with the receive path, the classification is not used to determine
 * devices that should transmit something, but rather is used for special
 * properties of a flow, e.g., bandwidth limits for a given IP address, device,
 * or connection. This classification also makes use of a flow tree, but only
 * to track statistics and enforce QoS and bandwidth properties.
 *
 * MAC employs a software classifier and leverages hardware classification as
 * well. The software classifier can leverage the full layer two information,
 * source, destination, VLAN, and SAP. If the SAP indicates that IP traffic is
 * being sent, it can classify based on the IP header, and finally, it also
 * knows how to classify based on the local and remote ports of TCP, UDP, and
 * SCTP.
 *
 * Hardware classifiers vary in capability. Generally all hardware classifiers
 * provide the capability to classify based on the destination MAC address. Some
 * hardware has additional filters built in for performing more in-depth
 * classification; however, it often has much more limited resources for these
 * activities as compared to the layer two destination address classification.
 * Today MAC can only request layer two address filtering from the hardware.
 *
 * The modus operandi in MAC is to always ensure that we have software-based
 * capabilities and rules in place and then to supplement that with hardware
 * resources when available. In general, simple layer two classification is
 * sufficient and nothing else is used, unless a specific flow is created with
 * tools such as flowadm(8) or bandwidth limits are set on a device with
 * dladm(8).
 *
 * RINGS AND GROUPS
 *
 * To get into how rings and classification play together, it's first important
 * to understand how hardware devices commonly associate rings and allow them to
 * be programmed. Recall that a hardware ring should be thought of as a DMA
 * buffer and an interrupt resource. Rings are then collected into groups. A
 * group itself has a series of classification rules. One or more MAC addresses
 * are assigned to a group.
 *
 * Hardware devices vary in terms of what capabilities they provide. Sometimes
 * they allow for a dynamic assignment of rings to a group and sometimes they
 * have a static assignment of rings to a group. For example, the ixgbe driver
 * has a static assignment of rings to groups such that every group has exactly
 * one ring and the number of groups is equal to the number of rings.
 *
 * Classification and receive side scaling both come into play with how a device
 * advertises itself to MAC and how MAC uses it. If a device supports layer two
 * classification of frames, then MAC will assign MAC addresses to a group as a
 * form of primary classification. If a single MAC address is assigned to a
 * group, a common case, then MAC will consider packets that come in from rings
 * on that group to be fully classified and will not need to do any software
 * classification unless a specific flow has been created.
 *
 * If a device supports receive side scaling, then it may advertise or support
 * groups with multiple rings. In those cases, then receive side scaling will
 * come into play and MAC will use that as a means of fanning out received
 * frames across multiple CPUs. This can also be combined with groups that
 * support layer two classification.
 *
 * If a device supports dynamic assignments of rings to groups, then MAC will
 * change around the way that rings are assigned to various groups as devices
 * come and go from the system. For example, when a VNIC is created, a new flow
 * will be created for the VNIC's MAC address. If a hardware ring is available,
 * MAC may opt to reassign it from one group to another.
 *
 * ASSIGNMENT OF HARDWARE RINGS
 *
 * This is a bit of a complicated subject that varies depending on the device,
 * the use of aggregations, the special nature of the primary mac client. This
 * section deserves being fleshed out.
 *
 * FLOW TREE CLASSIFICATION
 *
 * The mac layer is responsible for collecting all of the subflows installed
 * on a client into a _flow tree_ of flow_tree_node_t elements. This is rooted
 * in the flow entry of the client itself, which must be of type DELIVER, and
 * provides a structured way of mapping out all paths from least- to
 * most-specific flows for any packet. Any given flow entry may appear multiple
 * times in the flow tree to ensure it is reachable under more broad flows.
 *
 * For every complete SRS we create, we convert the client's flow tree into a
 * *baked* flow tree. This is done by performing a depth first traversal of
 * the flow_tree_node_t's and converting them into a linear sequence of enter
 * and exit nodes allocated together as a single block. Enter nodes correspond
 * to a _match_ against flow criteria, whereas exit nodes correspond to the
 * _action_ applied to all applicable traffic. Every baked flow tree has its own
 * logical SRSes created for each node in the client flow tree (typically to
 * share the same CPU bindings as the complete SRS). These vary depending on how
 * the flow is configured:
 *
 * - On an Rx SRS, any 'deliver' flows will have a logical SRS with softrings
 *   configured to perform the desired callback. For a flow F:
 *
 *                                   -+-
 *
 *   F { fa_flags = MFA_FLAGS_ACTION, fa_direct_rx_fn = f(),
 *       fa_direct_rx_arg = a, .. }
 *
 *             ||
 *             v
 *
 *   packets
 *    from                               +--> softring[0] -> f(a, arg2_0, pkts)
 *  flowtree +------------------+ fanout |
 *  -------->| SRST_LOGICAL (F) | -------+--> softring[1] -> f(a, arg2_1, pkts)
 *           +------------------+        |
 *                                       +--> softring[2] -> f(a, arg2_2, pkts)
 *
 *                                   -+-
 *
 * - On an Rx SRS, any 'delegate' flows without custom CPU or priority bindings
 *   will have a forward-type SRS (i.e., no softrings). For a flow G which is
 *   more specific than (and thus a subflow of) F:
 *
 *                                   -+-
 *
 *   F { fa_flags = MFA_FLAGS_ACTION, fa_direct_rx_fn = f(),
 *       fa_direct_rx_arg = a, .. }
 *
 *   G { fa_flags = 0, .. }
 *
 *             ||
 *             v
 *
 *   packets
 *    from
 *  flowtree
 *    [BW]   +------------------+
 *  -------->| SRST_LOGICAL |   |
 *           | SRST_FORWARD (G) |
 *           +------------------+
 *                   |
 *                   | flow-controlled
 *                   | packets (via srs_give_to)
 *   packets         |
 *    from           v                   +--> softring[0] -> f(a, arg2_0, pkts)
 *  flowtree +------------------+ fanout |
 *  -------->| SRST_LOGICAL (F) | -------+--> softring[1] -> f(a, arg2_1, pkts)
 *           +------------------+        |
 *                                       +--> softring[2] -> f(a, arg2_2, pkts)
 *
 *                                   -+-
 *
 * - On an Rx SRS, any 'delegate' flows with custom CPU or priority bindings
 *   will have a logical SRS with softrings configured to perform the callback
 *   of the closest 'deliver' ancestor. Again assuming G occurs as a subflow of
 *   F:
 *
 *                                   -+-
 *
 *   F { fa_flags = MFA_FLAGS_ACTION, fa_direct_rx_fn = f(),
 *       fa_direct_rx_arg = a, .. }
 *
 *   G { fa_flags = 0, fe_resource_props = { .. }, .. }
 *
 *             ||
 *             v
 *
 *   packets
 *    from                               +--> softring[0] -> f(a, arg2_0, pkts)
 *  flowtree +------------------+ fanout |
 *  -------->| SRST_LOGICAL (G) | -------+--> softring[1] -> f(a, arg2_1, pkts)
 *           +------------------+        |
 *                    |                  +--> softring[2] -> f(a, arg2_2, pkts)
 *                    | sr_act_as
 *                    v
 *                   (F)
 *
 *                                   -+-
 *
 * - On a Tx SRS, all flows will have a forward-type SRS, each forwarding to
 *   the complete SRS owned by the link as in the Rx delegate case. Flow actions
 *   and deliver/delegate logic do not apply here.
 *
 * Forward SRSes are pre-emptively allocated above to allow for bandwidth
 * constraints to be enabled/disabled without disruption. Tx SRSes never have
 * callbacks, so traffic is only routed down to the device itself subject to
 * bandwidth or related constraints.
 *
 * When a packet chain arrives at a complete SRS, we know that all flow criteria
 * specified by the client have been met. We then walk the flow tree to
 * determine which subflows, if any, should receive any packets instead and
 * under what QoS guarantees. For each layer of the tree, mac extracts a
 * subchain of packets which all match the current flow, and in turn matches
 * those against its own children. When those have been visited, we are left
 * with all packets for which the current flow is the most specific match. In
 * this case we hand the packet chain to the softrings of the node's logical SRS
 * if it is _deliver_, or return those packets one level back up the tree to our
 * parent if we would _delegate_. If no packets match, then we skip ahead to the
 * next sibling node.
 *
 * When bandwidth controls are present in the tree, the delivery semantics
 * change slightly. In this case, we enqueue packets on a matching subflow's
 * logical SRS -- even if it is a 'delegate' flow. The worker thread will then
 * drain the packets appropriately, and deliver metered packets to its own
 * softrings (deliver) or to the softrings of an ancestor SRS (delegate).
 *
 * FANOUT
 *
 * illumos uses fanout to help spread out the incoming processing load of chains
 * of frames away from a single CPU. If a device supports receive side scaling,
 * then that provides an initial form of fanout; however, what we're concerned
 * with all happens after the context of a given set of frames being classified
 * to a soft ring set.
 *
 * After frames are matched to a soft ring set and account for any potential
 * bandwidth-related accounting, they are hashed out across the soft rings using
 * any flow source/destination fields in a packet. MAC makes the determination
 * of how many soft rings should be present based on parameters such as whether
 * or not it's the primary mac client, whether it's on a 10 GbE or faster
 * device, user controlled dladm(8)/flowadm(8) properties, and the nature of the
 * hardware and the resources that it has. We generally use
 * mac_compute_soft_ring_count() to determine the number of rings. There are
 * other combinations of properties and devices that may send us down other
 * paths, but this is a common starting point. If it's a non-bandwidth enforced
 * device and we're on at least a 10 GbE link, then we'll use eight soft rings
 * per protocol bucket as a starting point.
 *
 * When there is no fanout in the Tx path, MAC does not create any soft rings
 * for a device and the device has frames delivered directly to the MAC client.
 * In the Rx path there is always at least one softring today to enable client
 * polling and related APIs.
 *
 * For each of these rings, we create a mac_soft_ring_t and an associated worker
 * thread. Where possible we bind each of the worker threads to individual CPUs.
 *
 * The other advantage of these software rings is that it allows upper layers to
 * optionally poll on them. For example, TCP can leverage an squeue to poll on
 * the software ring, see squeue.c for more information.
 *
 * DLS BYPASS
 *
 * DLS is the data link services module. It interfaces with DLPI, which is the
 * primary way that other parts of the system such as IP interface with the mac
 * layer. While DLS is traditionally a STREAMS-based interface, it allows for
 * certain modules such as IP to negotiate various more modern interfaces to be
 * used, which are useful for higher performance and allow it to use direct
 * function calls to DLS instead of using STREAMS.
 *
 * TCP or UDP traffic is eligible for what we call the DLS bypass. In those
 * cases, rather than going out mac_rx_deliver() to DLS, DLS instead registers
 * them to go directly via the direct callback registered with DLS, generally
 * ip_input()/ip_input_v6(). mac implements this by reserving flows for these
 * protocol combinations (IPv4 x IPv6 x TCP x UDP), and then updating the
 * callback and mac_resource_cb_t on the flows matching the specified IP
 * version to also enable TCP client polling (see below). Eligible packets
 * (non-fragmented unicast traffic) are then matched to an SRS for each protocol
 * with the correct callback.
 *
 * Whenever DLS asks for such a reconfiguration, we rebuild the flow tree to
 * include all active bypass flows and subflows explicitly installed on the
 * client. Given that we currently have limited ability to self-assemble flows
 * into an effective hierarchy, we combine this with subflows on the MAC client
 * into a tree of the form:
 *
 * +----+                        +----+    +----------+
 * |IPv4|----------------------->|IPv6|--->|<subflows>|---> ...
 * +----+                        +----+    +----------+
 *    |                             |
 *    v                             v
 * +-----+              +-----+    ...
 * | TCP |------------->| UDP |
 * +-----+              +-----+
 *    |                    |
 *    v                    v
 * +----------+         +----------+
 * |<subflows>|---> ... |<subflows>|---> ...
 * +----------+         +----------+
 *
 * This is necessary to ensure that flowadm(8) flows, which then delegate their
 * action, can still avoid traversing DLS. Similarly packets which are not
 * fastpath eligible (fragmented, or not TCP/UDP) will still delegate to the
 * underlying SRS action.
 *
 * HARDWARE RING POLLING
 *
 * GLDv3 devices with hardware rings generally deliver chains of messages
 * (mblk_t chain) during the context of a single interrupt. However, interrupts
 * are not the only way that these devices may be used. As part of implementing
 * ring support, a GLDv3 device driver must have a way to disable the generation
 * of that interrupt and allow for the operating system to poll on that ring.
 *
 * To implement this, every complete Rx SRS has a worker thread and a polling
 * thread. If a sufficient packet rate comes into the system, mac will 'blank'
 * (disable) interrupts on that specific ring and the polling thread will start
 * consuming packets from the hardware device and deliver them to the soft ring
 * set. The worker thread will take over if the system is configured with
 * mac_latency_optimize set to B_FALSE, otherwise the poll thread will handle
 * any software fanout and flowtree classification.
 *
 * Once the rate of packet intake drops down below a certain threshold, then
 * polling on the hardware ring will be quiesced and interrupts will be
 * re-enabled for the given ring. This effectively allows the system to shift
 * how it handles a ring based on its load. At high packet rates, polling on the
 * device as opposed to relying on interrupts can actually reduce overall system
 * load due to the minimization of interrupt activity.
 *
 * Note the importance of each ring having its own interrupt source. The whole
 * idea here is that we do not disable interrupts on the device as a whole, but
 * rather each ring can be independently toggled.
 *
 * SOFT RING POLLING
 *
 * Once packets are fully classified and fanned out to a given soft ring in the
 * receive path, ordinarily they will be handed to the equivalent flow callback
 * by the soft ring worker, or handled inline if there are no other packets.
 * Softrings expose a similar capability to hardware rings: a flow client, if
 * interested, is capable of blanking the softring and exclusively polling for
 * classified packets under periods of high load.
 *
 * A flow action can specify a set of resource callbacks on a flow via
 * mac_resource_cb_t, which mac will call whenever a soft ring is created,
 * destroyed, bound to a given CPU, or undergoes a lifecycle event like
 * quiescence. These give clients like TCP squeue polling the capability to know
 * which queues (and CPUs) any packets arrive on, and can be used to allocate
 * resources and ensure bindings are consistent further up the stack.
 *
 * The mac layer contains several historical comments indicating that SRSes
 * themselves could also be exposed to clients in cases where we have no soft
 * rings. We do not have this capability today.
 *
 * USE OF WORKER THREADS
 *
 * Both the soft ring set and individual soft rings have a worker thread
 * associated with them that may be bound to a specific CPU in the system. Any
 * such assignment will get reassessed as part of dynamic reconfiguration events
 * in the system such as the onlining and offlining of CPUs and the creation of
 * CPU partitions.
 *
 * In many cases, while in an interrupt, we try to deliver a frame all the way
 * through the stack in the context of the interrupt itself. However, if the
 * amount of queued frames has exceeded a threshold, then we instead defer to
 * the worker thread to do this work and signal it. This is particularly useful
 * when you have the soft ring set delivering frames into multiple software
 * rings. If it was only delivering frames into a single software ring then
 * there'd be no need to have another thread take over. However, if it's
 * delivering chains of frames to multiple rings, then it's worthwhile to have
 * the worker for the software ring take over so that the different software
 * rings can be processed in parallel.
 *
 * In a similar fashion to the hardware polling thread, if we don't have a
 * backlog or there's nothing to do, then the worker thread will go back to
 * sleep and frames can be delivered all the way from an interrupt. This
 * behavior is useful as it's designed to minimize latency and the default
 * disposition of MAC is to optimize for latency.
 *
 * MAINTAINING CHAINS
 *
 * Another useful idea that MAC uses is to try and maintain frames in chains for
 * as long as possible. The idea is that all of MAC can handle chains of frames
 * structured as a series of mblk_t structures linked with the b_next pointer.
 * When performing software classification and software fanout, MAC does not
 * simply determine the destination and send the frame along. Instead, in the
 * case of classification, it tries to maintain a chain for as long as possible
 * before passing it along and performing additional processing.
 *
 * In the case of fanout, MAC first determines what the target software ring is
 * for every frame in the original chain and constructs a new chain for each
 * target. MAC then delivers the new chain to each software ring in succession.
 *
 * The whole rationale for doing this is that we want to try and maintain the
 * pipe as much as possible and deliver as many frames through the stack at once
 * that we can, rather than just pushing a single frame through. This can often
 * help bring down latency and allows MAC to get a better sense of the overall
 * activity in the system and properly engage worker threads.
 *
 * --------------------
 * Bandwidth Management
 * --------------------
 *
 * Bandwidth management is something that's built into the soft ring set itself.
 * When bandwidth limits are placed on a flow, a corresponding soft ring set is
 * toggled into bandwidth mode. This changes how we transmit and receive the
 * frames in question. Each bandwidth limit controls how many affected packets
 * can be enqueued without needing to drop traffic (policing), and the rate at
 * which they should be drained from the queue (shaping).
 *
 * Bandwidth shaping is done on a per-tick basis. We translate the user's
 * requested bandwidth from a quantity per-second into a quantity per-tick.
 * The bandwidth counter is reset by either the soft ring set's worker thread or
 * a thread that is doing an inline transmit or receive if they discover that
 * the current tick is in the future from the recorded tick.
 *
 * Whenever we're receiving or transmitting data, we end up leaving most of the
 * work to the soft ring set's worker thread. This forces data inserted into the
 * soft ring set to be effectively serialized and allows us to exhume bandwidth
 * at a reasonable rate. If there is nothing in the soft ring set at the moment
 * and the set has available bandwidth, then it may processed inline.
 * Otherwise, the worker is responsible for taking care of the soft ring set.
 *
 * When subflows are in use, the system may have to account for several
 * bandwidth controls simultaneously given the class of the traffic. During
 * classification using a flow tree, we apply the policing criteria of each
 * layer. Any matched packets are then enqueued on a flow-specific SRS, which
 * holds a list of all its ancestor flows' bandwidth controls. Packets are then
 * admitted into the system by computing the minimum number of bytes all visible
 * controls could admit, and having the SRS worker thread move these packets to
 * the correct softrings at the desired per-tick rate. For flows with a
 * 'deliver' action these are the softrings in the current SRS, and for
 * 'delegate' flows they are the softrings of the closest 'deliver' ancestor SRS
 * in the tree, as described in "FLOW TREE CLASSIFICATION".
 *
 * ---------------------
 * The Receive Data Path
 * ---------------------
 *
 * The following series of ASCII art images breaks apart the way that a frame
 * comes in and is processed in MAC.
 *
 * Part 1 -- Initial frame receipt, SRS classification
 *
 * Here, a frame is received by a GLDv3 driver, generally in the context of an
 * interrupt, and it ends up in mac_rx_common(). A driver calls either mac_rx or
 * mac_rx_ring, depending on whether or not it supports rings and can identify
 * the interrupt as having come from a specific ring. Here we determine whether
 * or not it's fully classified and perform software classification as
 * appropriate. From here, we have identified a complete SRS which this packet
 * should be associated with, and everything goes via the drain function. This
 * will perform bandwidth shaping, and if there are subflows (thus, a flowtree
 * has been created) then this will then determine which subflow's SRS each
 * packet should be routed to. We then leave via fanout or delivery. The subtree
 * drain functions are the most common in practice, since the DLS bypass is
 * implemented using subflows.
 *
 *           +===========+
 *           v hardware  v
 *           v interrupt v
 *           +===========+
 *                 |
 *                 * . . appropriate
 *                 |     upcall made
 *                 |     by GLDv3 driver  . . always
 *                 |                      .
 *  +--------+     |     +----------+     .    +---------------+
 *  | GLDv3  |     +---->| mac_rx   |-----*--->| mac_rx_common |
 *  | Driver |-->--+     +----------+          +---------------+
 *  +--------+     |        ^                         |
 *      |          |        ^                         v
 *      ^          |        * . . always   +----------------------+
 *      |          |        |              | mac_promisc_dispatch |
 *      |          |    +-------------+    +----------------------+
 *      |          +--->| mac_rx_ring |               |
 *      |               +-------------+               * . . hw classified
 *      |                                             v     or single flow?
 *      |                                             |
 *      |                                   +--------+-----*
 *      |                                   |              |
 *      |                                   |              * hw classified
 *      |                 no hw class . . . *              | or single
 *      |                                   |              | flow
 *      |                                   |              v
 *      |                                   |         +-----------+
 *      |                                   |         |   goto    |
 *      |                                   |         | entry [A] |
 *      |                                   |         +-----------+
 *      |                                   v              ^
 *      |                            +-------------+       |
 *      |                            | mac_rx_flow |       * SRS and flow found,
 *      |                            +-------------+       | call flow cb
 *      |                                   |              +----+
 *      |                                   v                   |
 *      v                             +==========+    +-----------------+
 *      |                             v For each v--->| mac_rx_classify |
 * +----------+                       v  mblk_t  v    +-----------------+
 * |   srs    |                       +==========+
 * | pollling |
 * |  thread  |->------------------------------------------+
 * +----------+                                            |
 *                                                         v       . inline
 *            +--------------------+   +----------+   +---------+  .
 *    [A]---->| mac_rx_srs_process |-->| check bw |-->| enqueue |--*---------+
 *            +--------------------+   |  limits  |   | frames  |            |
 *                                     +----------+   | to SRS  |            |
 *                                                    +---------+            |
 *                                          +--------+    |                  |
 *                                          | signal |    * BW limits,       |
 *                                          |  srs   |<---+ loopback,        |
 *                                          | worker |      stack too        |
 *                                          +--------+      deep             |
 *    +--------+                                                             |
 *    |  srs   |                                                             |
 *    | worker |--------------------------+----------------------------------+
 *    | thread |                          |
 *    +--------+                          * subflows present on client?
 *                                        |
 *                         +--------------+-------------+
 *                     Yes |                            | No
 *                         v                            v
 *       +--------------------------------+   +---------------------+
 *       | mac_rx_srs_drain_subtree       |   | mac_rx_srs_drain    |
 *       | mac_rx_srs_drain_subtree_bw    |   | mac_rx_srs_drain_bw |
 *       | mac_rx_srs_drain_bw_subtree    |   +---------------------+
 *       | mac_rx_srs_drain_bw_subtree_bw |               |
 *       +--------------------------------+               |
 *                |   ^                 |                 |
 *       classify *   * remainder &     * remainder       * all packets
 *                v   | delegated       | packets         |
 * +-----------------------------+      |                 |
 * | mac_rx_srs_walk_flowtree    |      +-----------------+
 * | mac_rx_srs_walk_flowtree_bw |                        |
 * +-----------------------------+                        * . [target = srs]
 *         |                                              |
 *         v                                              |
 * +===============+                                      |
 * v   For chain   v                                      |
 * v    matching   v                                      |
 * v   each flow   v--------+                             |
 * v (logical SRS) v        * is flow bandwidth           |
 * +===============+        | controlled?                 |
 *                          |                             |
 *                          +---*-------------------*-----+
 * +-------------+      Yes *   No                  .     |
 * | Enqueue on  |          |                       .     |
 * | logical SRS |<---------+  [target = subflow srs]     |
 * | for worker  |                                        |
 * +-------------+                                        |
 *                                                        * multiple
 *                                                        | software rings
 *                                                        | for fanout?
 *                                                        | (mac_rx_srs_deliver)
 *                                                        |
 *                                             +----------+----------+
 *                                         Yes |                     | No
 *                                             v                     v
 *                                        +---------+           +---------+
 *                                        |  goto   |           |  goto   |
 *                                        | Part 2  |           | Part 2  |
 *                                        | entry B |           | entry C |
 *                                        +---------+           +---------+
 *
 * Part 2 -- Fanout
 *
 * This part is concerned with using software fanout to assign frames to
 * software rings and then deliver them to MAC clients or allow those rings to
 * be polled upon. If there are several softrings in an SRS, then we compute
 * a hash for the packet to choose a softring for delivery. The SRS drain
 * function used above is responsible for ensuring that each packet contains
 * parsed header information for matching -- we reuse this for hashing when
 * fanout is required.
 *
 *  +----------+             +-------------------+        +=================+
 *  | B - From |------------>| mac_rx_srs_fanout |------->v for each mblk_t v
 *  |  Part 1  |             +-------------------+        v assign to new   v
 *  +----------+                                          v chain based on  v
 *                               +----------+             v hash % nrings   v
 *                               | C - From |             +=================+
 *                               |  Part 1  |                      |
 *                               +----------+                      |
 *                                     |                           |
 *                                     v                           v
 *    +------------+    +--------------------------+       +================+
 *    | enqueue in |<---| mac_rx_soft_ring_process |<------v for each chain v
 *    | soft ring  |    +--------------------------+       +================+
 *    +------------+
 *         |                                    +-----------+
 *         * soft ring set                      | soft ring |
 *         | empty and no                       |  worker   |
 *         | worker?                            |  thread   |
 *         |                                    +-----------+
 *         +------*----------------+                  |
 *         |      .                |                  v
 *    No . *      . Yes            |       +------------------------+
 *         |                       +----<--| mac_rx_soft_ring_drain |
 *         |                       |       +------------------------+
 *         v                       |
 *   +-----------+                 v
 *   |   signal  |         +---------------+
 *   | soft ring |         | Deliver chain |
 *   |   worker  |         | goto Part 3   |
 *   +-----------+         +---------------+
 *
 *
 * Part 3 -- Packet Delivery
 *
 * Here, we go through and deliver the mblk_t chain directly to a given
 * processing function. In a lot of cases this is mac_rx_deliver(). In the case
 * of DLS bypass being used, then instead we end up going ahead and deliver it
 * to the direct callback registered with DLS, generally ip_input. When user
 * flows are configured with a custom action, then we call out to the callback
 * provided in the flow entry. DLS bypass works via this mechanism, but it's
 * useful to explicitly call out the function name here.
 *
 *
 *   +---------+            +----------------+    +------------------+
 *   |  From   |---+------->| mac_rx_deliver |--->| Off to DLS, or   |
 *   | Part 2  |   |        +----------------+    | other MAC client |
 *   +---------+   * DLS bypass                   +------------------+
 *                 | enabled   +--------------+    +-------------+
 *                 +---------->| ip_input/_v6 |--->|    To IP    |
 *                 |           +--------------+    | and beyond! |
 *                 * Other flow                    +-------------+
 *                 | action     +-----------+
 *                 +------------| fai_rx_fn |
 *                              +-----------+
 *
 * ----------------------
 * The Transmit Data Path
 * ----------------------
 *
 * Before we go into the images, it's worth talking about a problem that is a
 * bit different from the receive data path. GLDv3 device drivers have a finite
 * amount of transmit descriptors. When they run out, they return unused frames
 * back to MAC. MAC, at this point has several options about what it will do,
 * which vary based upon the settings that the client uses.
 *
 * When a device runs out of descriptors, the next thing that MAC does is
 * enqueue them off of the soft ring set or a software ring, depending on the
 * configuration of the soft ring set. MAC will enqueue up to a high watermark
 * of mblk_t chains, at which point it will indicate flow control back to the
 * client. Once this condition is reached, any mblk_t chains that were not
 * enqueued will be returned to the caller and they will have to decide what to
 * do with them. There are various flags that control this behavior that a
 * client may pass, which are discussed below.
 *
 * When this condition is hit, MAC also returns a cookie to the client in
 * addition to unconsumed frames. Clients can poll on that cookie and register a
 * callback with MAC to be notified when they are no longer subject to flow
 * control, at which point they may continue to call mac_tx(). This flow control
 * actually manages to work itself all the way up the stack, back through dls,
 * to ip, through the various protocols, and to sockfs.
 *
 * While the behavior described above is the default, this behavior can be
 * modified. There are two alternate modes, described below, which are
 * controlled with flags.
 *
 * DROP MODE
 *
 * This mode is controlled by having the client pass the MAC_DROP_ON_NO_DESC
 * flag. When this is passed, if a device driver runs out of transmit
 * descriptors, then the MAC layer will drop any unsent traffic. The client in
 * this case will never have any frames returned to it.
 *
 * DON'T ENQUEUE
 *
 * This mode is controlled by having the client pass the MAC_TX_NO_ENQUEUE flag.
 * If the MAC_DROP_ON_NO_DESC flag is also passed, it takes precedence. In this
 * mode, when we hit a case where a driver runs out of transmit descriptors,
 * then instead of enqueuing packets in a soft ring set or software ring, we
 * instead return the mblk_t chain back to the caller and immediately put the
 * soft ring set into flow control mode.
 *
 * The following series of ASCII art images describe the transmit data path that
 * MAC clients enter into based on calling into mac_tx(). A soft ring set has a
 * transmission function associated with it. There are seven possible
 * transmission modes, some of which share function entry points. The one that a
 * soft ring set gets depends on properties such as whether there are
 * transmission rings for fanout, whether the device involves aggregations,
 * whether any bandwidth limits exist, etc.
 *
 *
 * Part 1 -- Initial checks
 *
 *      * . called by
 *      |   MAC clients
 *      v                     . . No
 *  +--------+  +-----------+ .   +-------------------+  +====================+
 *  | mac_tx |->| device    |-*-->| mac_protect_check |->v Is this the simple v
 *  +--------+  | quiesced? |     +-------------------+  v case? See [1]      v
 *              +-----------+            |               +====================+
 *                  * . Yes              * failed                 |
 *                  v                    | frames                 |
 *             +--------------+          |                +-------+---------+
 *             | freemsgchain |<---------+          Yes . *            No . *
 *             +--------------+                           v                 v
 *                                                  +-----------+     +--------+
 *                                                  |   goto    |     |  goto  |
 *                                                  |  Part 2   |     | SRS TX |
 *                                                  | Entry [A] |     |  func  |
 *                                                  +-----------+     +--------+
 *                                                        |                 |
 *                                                        |                 v
 *                                                        |           +--------+
 *                                                        +---------->| return |
 *                                                                    | cookie |
 *                                                                    +--------+
 *
 * [1] The simple case refers to the SRS being configured with the
 * SRS_TX_DEFAULT transmission mode, having a single mblk_t (not a chain), there
 * being only a single active client, and not having a backlog in the srs.
 *
 *
 * Part 2 -- The SRS transmission functions
 *
 * This part is a bit more complicated. The different transmission paths often
 * leverage one another. In this case, we'll draw out the more common ones
 * before the parts that depend upon them. Here, we're going to start with the
 * workings of mac_tx_send() a common function that most of the others end up
 * calling.
 *
 *      +-------------+
 *      | mac_tx_send |
 *      +-------------+
 *            |
 *            v
 *      +=============+    +==============+
 *      v  more than  v--->v    check     v
 *      v one client? v    v VLAN and add v
 *      +=============+    v  VLAN tags   v
 *            |            +==============+
 *            |                  |
 *            +------------------+
 *            |
 *            |                 [A]
 *            v                  |
 *       +============+ . No     v
 *       v more than  v .     +==========+     +--------------------------+
 *       v one active v-*---->v for each v---->| mac_promisc_dispatch_one |---+
 *       v  client?   v       v mblk_t   v     +--------------------------+   |
 *       +============+       +==========+        ^                           |
 *            |                                   |       +==========+        |
 *            * . Yes                             |       v hardware v<-------+
 *            v                      +------------+       v  rings?  v
 *       +==========+                |                    +==========+
 *       v for each v       No . . . *                         |
 *       v mblk_t   v       specific |                         |
 *       +==========+       flow     |                   +-----+-----+
 *            |                      |                   |           |
 *            v                      |                   v           v
 *    +-----------------+            |               +-------+  +---------+
 *    | mac_tx_classify |------------+               | GLDv3 |  |  GLDv3  |
 *    +-----------------+                            |TX func|  | ring tx |
 *            |                                      +-------+  |  func   |
 *            * Specific flow, generally                 |      +---------+
 *            | bcast, mcast, loopback                   |           |
 *            v                                          +-----+-----+
 *      +==========+       +---------+                         |
 *      v valid L2 v--*--->| freemsg |                         v
 *      v  header  v  . No +---------+               +-------------------+
 *      +==========+                                 | return unconsumed |
 *            * . Yes                                |   frames to the   |
 *            v                                      |      caller       |
 *      +===========+                                +-------------------+
 *      v broadcast v      +----------------+                  ^
 *      v   flow?   v--*-->| mac_bcast_send |------------------+
 *      +===========+  .   +----------------+                  |
 *            |        . . Yes                                 |
 *       No . *                                                v
 *            |  +---------------------+  +---------------+  +----------+
 *            +->|mac_promisc_dispatch |->| mac_fix_cksum |->|   flow   |
 *               +---------------------+  +---------------+  | callback |
 *                                                           +----------+
 *
 *
 * In addition, many but not all of the routines, all rely on
 * mac_tx_softring_process as an entry point.
 *
 *
 *                                           . No             . No
 * +--------------------------+   +========+ .  +===========+ .  +-------------+
 * | mac_tx_soft_ring_process |-->v worker v-*->v out of tx v-*->|    goto     |
 * +--------------------------+   v only?  v    v  descr.?  v    | mac_tx_send |
 *                                +========+    +===========+    +-------------+
 *                              Yes . *               * . Yes           |
 *                   . No             v               |                 v
 *     v=========+   .          +===========+ . Yes   |     Yes .  +==========+
 *     v apppend v<--*----------v out of tx v-*-------+---------*--v returned v
 *     v mblk_t  v              v  descr.?  v         |            v frames?  v
 *     v chain   v              +===========+         |            +==========+
 *     +=========+                                    |                 *. No
 *         |                                          |                 v
 *         v                                          v           +------------+
 * +===================+           +----------------------+       |   done     |
 * v worker scheduled? v           | mac_tx_sring_enqueue |       | processing |
 * v Out of tx descr?  v           +----------------------+       +------------+
 * +===================+                      |
 *    |           |           . Yes           v
 *    * Yes       * No        .         +============+
 *    |           v         +-*---------v drop on no v
 *    |      +========+     v           v  TX desc?  v
 *    |      v  wake  v  +----------+   +============+
 *    |      v worker v  | mac_pkt_ |         * . No
 *    |      +========+  | drop     |         |         . Yes         . No
 *    |           |      +----------+         v         .             .
 *    |           |         v   ^     +===============+ .  +========+ .
 *    +--+--------+---------+   |     v Don't enqueue v-*->v ring   v-*----+
 *       |                      |     v     Set?      v    v empty? v      |
 *       |      +---------------+     +===============+    +========+      |
 *       |      |                            |                |            |
 *       |      |        +-------------------+                |            |
 *       |      *. Yes   |                          +---------+            |
 *       |      |        v                          v                      v
 *       |      |  +===========+               +========+      +--------------+
 *       |      +<-v At hiwat? v               v append v      |    return    |
 *       |         +===========+               v mblk_t v      | mblk_t chain |
 *       |                  * No               v chain  v      |   and flow   |
 *       |                  v                  +========+      |    control   |
 *       |               +=========+                |          |    cookie    |
 *       |               v  append v                v          +--------------+
 *       |               v  mblk_t v           +========+
 *       |               v  chain  v           v  wake  v   +------------+
 *       |               +=========+           v worker v-->|    done    |
 *       |                    |                +========+   | processing |
 *       |                    v       .. Yes                +------------+
 *       |               +=========+  .   +========+
 *       |               v  first  v--*-->v  wake  v
 *       |               v append? v      v worker v
 *       |               +=========+      +========+
 *       |                   |                |
 *       |              No . *                |
 *       |                   v                |
 *       |       +--------------+             |
 *       +------>|   Return     |             |
 *               | flow control |<------------+
 *               |   cookie     |
 *               +--------------+
 *
 *
 * The remaining images are all specific to each of the different transmission
 * modes.
 *
 * SRS TX DEFAULT
 *
 *      [ From Part 1 ]
 *             |
 *             v
 * +-------------------------+
 * | mac_tx_single_ring_mode |
 * +-------------------------+
 *            |
 *            |       . Yes
 *            v       .
 *       +==========+ .  +============+
 *       v   SRS    v-*->v   Try to   v---->---------------------+
 *       v backlog? v    v enqueue in v                          |
 *       +==========+    v     SRS    v-->------+                * . . Queue too
 *            |          +============+         * don't enqueue  |     deep or
 *            * . No         ^     |            | flag or at     |     drop flag
 *            |              |     v            | hiwat,         |
 *            v              |     |            | return    +---------+
 *     +-------------+       |     |            | cookie    | freemsg |
 *     |    goto     |-*-----+     |            |           +---------+
 *     | mac_tx_send | . returned  |            |                |
 *     +-------------+   mblk_t    |            |                |
 *            |                    |            |                |
 *            |                    |            |                |
 *            * . . all mblk_t     * queued,    |                |
 *            v     consumed       | may return |                |
 *     +-------------+             | tx cookie  |                |
 *     | SRS TX func |<------------+------------+----------------+
 *     |  completed  |
 *     +-------------+
 *
 * SRS_TX_SERIALIZE
 *
 *   +------------------------+
 *   | mac_tx_serializer_mode |
 *   +------------------------+
 *               |
 *               |        . No
 *               v        .
 *         +============+ .  +============+    +-------------+   +============+
 *         v srs being  v-*->v  set SRS   v--->|    goto     |-->v remove SRS v
 *         v processed? v    v proc flags v    | mac_tx_send |   v proc flag  v
 *         +============+    +============+    +-------------+   +============+
 *               |                                                     |
 *               * Yes                                                 |
 *               v                                       . No          v
 *      +--------------------+                           .        +==========+
 *      | mac_tx_srs_enqueue |  +------------------------*-----<--v returned v
 *      +--------------------+  |                                 v frames?  v
 *               |              |   . Yes                         +==========+
 *               |              |   .                                  |
 *               |              |   . +=========+                      v
 *               v              +-<-*-v queued  v     +--------------------+
 *        +-------------+       |     v frames? v<----| mac_tx_srs_enqueue |
 *        | SRS TX func |       |     +=========+     +--------------------+
 *        | completed,  |<------+         * . Yes
 *        | may return  |       |         v
 *        |   cookie    |       |     +========+
 *        +-------------+       +-<---v  wake  v
 *                                    v worker v
 *                                    +========+
 *
 *
 * SRS_TX_FANOUT
 *
 *                                             . Yes
 *   +--------------------+    +=============+ .   +--------------------------+
 *   | mac_tx_fanout_mode |--->v Have fanout v-*-->|           goto           |
 *   +--------------------+    v   hint?     v     | mac_rx_soft_ring_process |
 *                             +=============+     +--------------------------+
 *                                   * . No                    |
 *                                   v                         ^
 *                             +===========+                   |
 *                        +--->v for each  v           +===============+
 *                        |    v   mblk_t  v           v pick softring v
 *                 same   *    +===========+           v   from hash   v
 *                 hash   |          |                 +===============+
 *                        |          v                         |
 *                        |   +--------------+                 |
 *                        +---| mac_pkt_hash |--->*------------+
 *                            +--------------+    . different
 *                                                  hash or
 *                                                  done proc.
 * SRS_TX_AGGR                                      chain
 *
 *   +------------------+    +================================+
 *   | mac_tx_aggr_mode |--->v Use aggr capab function to     v
 *   +------------------+    v find appropriate tx ring.      v
 *                           v Applies hash based on aggr     v
 *                           v policy, see mac_tx_aggr_mode() v
 *                           +================================+
 *                                          |
 *                                          v
 *                           +-------------------------------+
 *                           |            goto               |
 *                           |  mac_rx_srs_soft_ring_process |
 *                           +-------------------------------+
 *
 *
 * SRS_TX_BW, SRS_TX_BW_FANOUT, SRS_TX_BW_AGGR
 *
 * Note, all three of these tx functions start from the same place --
 * mac_tx_bw_mode().
 *
 *  +----------------+
 *  | mac_tx_bw_mode |
 *  +----------------+
 *         |
 *         v          . No               . No               . Yes
 *  +==============+  .  +============+  .  +=============+ .  +=========+
 *  v  Out of BW?  v--*->v SRS empty? v--*->v  reset BW   v-*->v Bump BW v
 *  +==============+     +============+     v tick count? v    v Usage   v
 *         |                   |            +=============+    +=========+
 *         |         +---------+                   |                |
 *         |         |        +--------------------+                |
 *         |         |        |              +----------------------+
 *         v         |        v              v
 * +===============+ |  +==========+   +==========+      +------------------+
 * v Don't enqueue v |  v  set bw  v   v Is aggr? v--*-->|       goto       |
 * v   flag set?   v |  v enforced v   +==========+  .   | mac_tx_aggr_mode |-+
 * +===============+ |  +==========+         |       .   +------------------+ |
 *   |    Yes .*     |        |         No . *       .                        |
 *   |         |     |        |              |       . Yes                    |
 *   * . No    |     |        v              |                                |
 *   |  +---------+  |   +========+          v              +======+          |
 *   |  | freemsg |  |   v append v   +============+  . Yes v pick v          |
 *   |  +---------+  |   v mblk_t v   v Is fanout? v--*---->v ring v          |
 *   |      |        |   v chain  v   +============+        +======+          |
 *   +------+        |   +========+          |                  |             |
 *          v        |        |              v                  v             |
 *    +---------+    |        v       +-------------+ +--------------------+  |
 *    | return  |    |   +========+   |    goto     | |       goto         |  |
 *    |  flow   |    |   v wakeup v   | mac_tx_send | | mac_tx_fanout_mode |  |
 *    | control |    |   v worker v   +-------------+ +--------------------+  |
 *    | cookie  |    |   +========+          |                  |             |
 *    +---------+    |        |              |                  +------+------+
 *                   |        v              |                         |
 *                   |   +---------+         |                         v
 *                   |   | return  |   +============+           +------------+
 *                   |   |  flow   |   v unconsumed v-------+   |   done     |
 *                   |   | control |   v   frames?  v       |   | processing |
 *                   |   | cookie  |   +============+       |   +------------+
 *                   |   +---------+         |              |
 *                   |                  Yes  *              |
 *                   |                       |              |
 *                   |                 +===========+        |
 *                   |                 v subtract  v        |
 *                   |                 v unused bw v        |
 *                   |                 +===========+        |
 *                   |                       |              |
 *                   |                       v              |
 *                   |              +--------------------+  |
 *                   +------------->| mac_tx_srs_enqueue |  |
 *                                  +--------------------+  |
 *                                           |              |
 *                                           |              |
 *                                     +------------+       |
 *                                     |  return fc |       |
 *                                     | cookie and |<------+
 *                                     |    mblk_t  |
 *                                     +------------+
 *
 * ----------------------
 * Packet Metadata in MAC
 * ----------------------
 *
 * MAC aims to support the plumbing of various kinds of packet offloads, such as
 * hardware checksum offloading and large segment offloads. MAC providers
 * (device drivers) often need to explicitly use the offsets and types of each
 * header in play to program a device to provide this functionality. These can
 * often be easily parsed. Tunnel-aware offloads (e.g., those targeting an inner
 * frame) cannot do so. Though protocols like Geneve and VXLAN are associated
 * with well-known ports, we need some signalling with upstream clients to know
 * that they are in use at all, or are not bound by a user to another port.
 *
 * One of the mechanisms supporting this functionality is that the leading
 * `mblk_t` of each packet can be used to access the tunnel type, as well as the
 * lengths of these headers if they have been set. This information is stored in
 * the message's backing `dblk_t`, and providers have a consistent API via
 * mac_ether_offload_info to read this info or parse a packet before Tx, if
 * needed. This is a minimally intrusive means of signalling tunnels in use, but
 * also allows MAC clients to prevent drivers from wasting time parsing packets.
 *
 * Aside from MAC providers, this parsing/storage is used today in the Rx and Tx
 * paths for softring handling, fanout, fastpath selection, and offload
 * emulation. This serves to standardise parsing logic.
 *
 * More of the detail around what information we store and how to access it is
 * contained in mac_provider.h (in the block comment attached to
 * mac_ether_offload_flags_t) and in stream.h (packed_meoi_t).
 *
 * FUTURE USAGE
 *
 * None of MAC's clients today (DLS, IP via fastpath) fill in this information
 * on transmit. Doing so would benefit MAC providers by reducing per-packet
 * parse cost for offloaded frames.
 *
 * A caveat in the stack today is that there are currently several places in IP
 * liable to reuse `mblk_t`s, which have not all been audited to ensure that
 * existing packet header information is cleared. ICMP and ARP are known
 * examples. As a result, these clients could end up ultimately transmitting
 * packets which would be dropped/corrupted on Tx by incorrect application of
 * offloads (hardware or emulated). This is most problematic when packets are
 * forwarded between MACs in the loopback path.
 * As a mitigation, there are a few places we currently strip this information
 * before delivery to a client:
 *  - mac_rx_deliver     (up to DLS).
 *  - ip_input_common_v4 (IP via fastpath, TCP/IP via squeue)
 *  - ip_input_common_v6 (IP via fastpath, TCP/IP via squeue)
 * This limits how this information can propagate (only MAC and mac providers
 * can read stored metadata today), even if it would (in theory) be useful to
 * clients in processing packets.
 *
 * Related to this is the idea that we might consider having a successful parse
 * in `mac_ether_offload_info` update the stored metadata. There are some
 * complicating factors here around db_ref usage, as in TCP/IP frames always
 * have a ref count of 2 to simplify retransmits. Since IP could and should fill
 * this out, the main value in doing so would be in the Rx pathway (which is
 * blocked as above).
 */

#include <sys/types.h>
#include <sys/callb.h>
#include <sys/ethernet.h>
#include <sys/pattr.h>
#include <sys/sdt.h>
#include <sys/strsubr.h>
#include <sys/strsun.h>
#include <sys/vlan.h>
#include <sys/stack.h>
#include <sys/archsystm.h>
#include <inet/ipsec_impl.h>
#include <inet/ip_impl.h>
#include <inet/sadb.h>
#include <inet/ipsecesp.h>
#include <inet/ipsecah.h>
#include <inet/ip6.h>

#include <sys/mac_impl.h>
#include <sys/mac_datapath_impl.h>
#include <sys/mac_client_impl.h>
#include <sys/mac_client_priv.h>
#include <sys/mac_provider.h>
#include <sys/mac_soft_ring.h>
#include <sys/mac_flow_impl.h>

static mac_tx_cookie_t mac_tx_single_ring_mode(mac_soft_ring_set_t *, mblk_t *,
    uintptr_t, uint16_t, mblk_t **);
static mac_tx_cookie_t mac_tx_serializer_mode(mac_soft_ring_set_t *, mblk_t *,
    uintptr_t, uint16_t, mblk_t **);
static mac_tx_cookie_t mac_tx_fanout_mode(mac_soft_ring_set_t *, mblk_t *,
    uintptr_t, uint16_t, mblk_t **);
static mac_tx_cookie_t mac_tx_bw_mode(mac_soft_ring_set_t *, mblk_t *,
    uintptr_t, uint16_t, mblk_t **);
static mac_tx_cookie_t mac_tx_aggr_mode(mac_soft_ring_set_t *, mblk_t *,
    uintptr_t, uint16_t, mblk_t **);

typedef struct mac_tx_mode_s {
	mac_tx_srs_mode_t	mac_tx_mode;
	mac_tx_func_t		mac_tx_func;
} mac_tx_mode_t;

/*
 * A mapping from transmit modes to their packet processing functions. A brief
 * overview is given in the block comment for mac_tx_srs_mode_t
 * (mac_soft_ring.h) for when these modes are used, with more detail on each's
 * operation given in mac_tx_get_func()'s commentary.
 */
mac_tx_mode_t mac_tx_mode_list[] = {
	{SRS_TX_DEFAULT,	mac_tx_single_ring_mode},
	{SRS_TX_SERIALIZE,	mac_tx_serializer_mode},
	{SRS_TX_FANOUT,		mac_tx_fanout_mode},
	{SRS_TX_BW,		mac_tx_bw_mode},
	{SRS_TX_BW_FANOUT,	mac_tx_bw_mode},
	{SRS_TX_AGGR,		mac_tx_aggr_mode},
	{SRS_TX_BW_AGGR,	mac_tx_bw_mode}
};

/*
 * Soft Ring Set (SRS) - The Run time code that deals with
 * dynamic polling from the hardware, bandwidth enforcement,
 * fanout etc.
 *
 * We try to use H/W classification on NIC and assign traffic for
 * a MAC address to a particular Rx ring or ring group. There is a
 * 1-1 mapping between a SRS and a Rx ring. The SRS dynamically
 * switches the underlying Rx ring between interrupt and
 * polling mode and enforces any specified B/W control.
 *
 * There is always a SRS created and tied to each H/W and S/W rule.
 * Whenever we create a H/W rule, we always add the the same rule to
 * S/W classifier and tie a SRS to it.
 *
 * In case a B/W control is specified, it is broken into bytes
 * per ticks and as soon as the quota for a tick is exhausted,
 * the underlying Rx ring is forced into poll mode for remainder of
 * the tick. The SRS poll thread only polls for bytes that are
 * allowed to come in the SRS. We typically let 4x the configured
 * B/W worth of packets to come in the SRS (to prevent unnecessary
 * drops due to bursts) but only process the specified amount.
 *
 * A MAC client (e.g. a VNIC or aggr) can have 1 or more
 * Rx rings (and corresponding SRSs) assigned to it. The SRS
 * in turn can have softrings to do protocol level fanout or
 * softrings to do S/W based fanout or both. In case the NIC
 * has no Rx rings, we do S/W classification to respective SRS.
 * The S/W classification rule is always setup and ready. This
 * allows the MAC layer to reassign Rx rings whenever needed
 * but packets still continue to flow via the default path and
 * getting S/W classified to correct SRS.
 *
 * The SRS's are used on both Tx and Rx side. They use the same
 * data structure but the processing routines have slightly different
 * semantics due to the fact that Rx side needs to do dynamic
 * polling etc.
 *
 * Dynamic Polling Notes
 * =====================
 *
 * Each Soft ring set is capable of switching its Rx ring between
 * interrupt and poll mode and actively 'polls' for packets in
 * poll mode. If the SRS is implementing a B/W limit, it makes
 * sure that only Max allowed packets are pulled in poll mode
 * and goes to poll mode as soon as B/W limit is exceeded. As
 * such, there are no overheads to implement B/W limits.
 *
 * In poll mode, its better to keep the pipeline going where the
 * SRS worker thread keeps processing packets and poll thread
 * keeps bringing more packets (especially if they get to run
 * on different CPUs). This also prevents the overheads associated
 * by excessive signalling (on NUMA machines, this can be
 * pretty devastating). The exception is latency optimized case
 * where worker thread does no work and interrupt and poll thread
 * are allowed to do their own drain.
 *
 * We use the following policy to control Dynamic Polling:
 * 1) We switch to poll mode anytime the processing
 *    thread causes a backlog to build up in SRS and
 *    its associated Soft Rings (sr_poll_pkt_cnt > 0).
 * 2) As long as the backlog stays under the low water
 *    mark (sr_lowat), we poll the H/W for more packets.
 * 3) If the backlog (sr_poll_pkt_cnt) exceeds low
 *    water mark, we stay in poll mode but don't poll
 *    the H/W for more packets.
 * 4) Anytime in polling mode, if we poll the H/W for
 *    packets and find nothing plus we have an existing
 *    backlog (sr_poll_pkt_cnt > 0), we stay in polling
 *    mode but don't poll the H/W for packets anymore
 *    (let the polling thread go to sleep).
 * 5) Once the backlog is relieved (packets are processed)
 *    we reenable polling (by signalling the poll thread)
 *    only when the backlog dips below sr_poll_thres.
 * 6) sr_hiwat is used exclusively when we are not
 *    polling capable and is used to decide when to
 *    drop packets so the SRS queue length doesn't grow
 *    infinitely.
 *
 * NOTE: Also see the block level comment on top of mac_soft_ring.c
 */

/*
 * mac_latency_optimize
 *
 * Controls whether the poll thread can process the packets inline
 * or let the SRS worker thread do the processing. This applies if
 * the SRS was not being processed. For latency sensitive traffic,
 * this needs to be true to allow inline processing. For throughput
 * under load, this should be false.
 *
 * This (and other similar) tunable should be rolled into a link
 * or flow specific workload hint that can be set using dladm
 * linkprop (instead of multiple such tunables).
 */
boolean_t mac_latency_optimize = B_TRUE;

static bool
mac_srs_any_bw_enforced(const mac_soft_ring_set_t *srs)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		if (mac_bw_ctl_is_enforced(srs->srs_bw[i])) {
			return (true);
		}
	}
	return (false);
}

static bool
mac_srs_any_bw_zeroed(const mac_soft_ring_set_t *srs)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		if (srs->srs_bw[i]->mac_bw_limit == 0) {
			return (true);
		}
	}
	return (false);
}

/*
 * Checks all bandwidth limits governing `srs`, and refreshes their
 * bandwidth allocation if possible. This allows more packets to either enter
 * the system or to be sent down to the NIC.
 *
 * This function refreshes each bucket every system tick, and will not refund
 * a percentage of `mac_bw_limit` if called midway through a tick.
 *
 * Returns `true` if packets can be dequeued.
 */
static bool
mac_srs_bw_try_refresh(mac_soft_ring_set_t *srs)
{
	bool not_limited = true;
	const hrtime_t now = gethrtime();

	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));

		const hrtime_t elapsed = now - bw->mac_bw_curr_time;
		const hrtime_t elapsed_ticks = NSEC_TO_TICK(elapsed);

		if (elapsed_ticks > 0) {
			bw->mac_bw_used -= MIN(bw->mac_bw_limit * elapsed_ticks,
			    bw->mac_bw_used);
			bw->mac_bw_curr_time += TICK_TO_NSEC(elapsed_ticks);
		}

		if (!mac_bw_ctl_is_enabled(bw)) {
			continue;
		}

		if (bw->mac_bw_used < bw->mac_bw_limit) {
			bw->mac_bw_state &= ~BW_ENFORCED;
		} else {
			not_limited = false;
		}
	}

	return (not_limited);
}

/*
 * Compute the maximum number of bytes which can still be enqueued in a given
 * bandwidth control.
 */
static inline ssize_t
mac_bw_ctl_enqueue_bound(const mac_bw_ctl_t *bw)
{
	return (bw->mac_bw_drop_threshold - bw->mac_bw_sz);
}

/*
 * Compute the maximum number of bytes which can be enqueued onto this SRS
 * accounting for all enabled bandwidth limits.
 *
 * Returns whether any BW limits were active, and thus `space` contains a useful
 * count.
 */
static bool
mac_srs_bw_enqueue_bound(const mac_soft_ring_set_t *srs, ssize_t *space)
{
	bool any_enabled = false;

	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		const mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (!mac_bw_ctl_is_enabled(bw)) {
			continue;
		}
		const ssize_t space_here = mac_bw_ctl_enqueue_bound(bw);
		*space = any_enabled ? MIN(*space, space_here) : space_here;
		any_enabled = true;
	}

	return (any_enabled);
}

/*
 * Mark all active bandwidth limits on `srs` as accepting `bytes` worth
 * of data onto the queue.
 *
 * `bytes` is allowed to exceed the value of `space` from
 * `mac_srs_bw_enqueue_bound` when we have a single packet and `space` is
 * greater than 0.
 */
static void
mac_srs_bw_enqueue(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			bw->mac_bw_sz += bytes;
		}
	}
}

/*
 * Compute the maximum number of bytes which can be dequeued from this SRS
 * accounting for all enabled bandwidth limits.
 *
 * Returns whether any BW limits were active, and thus `space` contains a useful
 * count.
 */
static bool
mac_srs_bw_dequeue_bound(const mac_soft_ring_set_t *srs, size_t *space)
{
	bool any_enabled = false;

	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		const mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (!mac_bw_ctl_is_enabled(bw)) {
			continue;
		}
		any_enabled = true;
		if (mac_bw_ctl_is_enforced(bw)) {
			*space = 0;
			break;
		}

		const ssize_t space_here = bw->mac_bw_limit - bw->mac_bw_used;
		const size_t clamped = (size_t)MAX(space_here, 0);
		*space = (i != 0) ? MIN(*space, clamped) : clamped;
	}

	return (any_enabled);
}

/*
 * Mark all active bandwidth limits on `srs` as admitting `bytes` worth
 * of data to be dequeued this tick.
 *
 * `bytes` is allowed to exceed the value of `space` returned from
 * `mac_srs_bw_dequeue_bound` when we have a single packet and `space` is
 * greater than 0.
 */
static void
mac_srs_bw_dequeue(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			/*
			 * The saturating arithmetic here defends against cases
			 * where packets are enqueued on the SRS as a control
			 * comes online. In this case we don't walk the chains
			 * of enqueued packets across all SRSes to retroactively
			 * fill `mac_bw_sz`, so this value may be smaller than
			 * the bytes actually contained in the SRSes when the
			 * control is turned on.
			 */
			bw->mac_bw_used += bytes;
			bw->mac_bw_sz -= MIN(bw->mac_bw_sz, bytes);

			if (bw->mac_bw_used >= bw->mac_bw_limit) {
				bw->mac_bw_state |= BW_ENFORCED;
			}
		}
	}
}

/*
 * Refund used credit on a set of bandwidth controls when a NIC is unable to
 * provide enough descriptors to actually carry admitted traffic, or the packets
 * are policed by a later control.
 *
 * This function should not be called in response to packets dropped by policy
 * (e.g., an explicit drop action).
 */
static void
mac_srs_bw_refund_tx(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			bw->mac_bw_used -= MIN(bw->mac_bw_used, bytes);

			if (bw->mac_bw_used < bw->mac_bw_limit) {
				bw->mac_bw_state &= ~BW_ENFORCED;
			}
		}
	}
}

static void
mac_srs_bw_stat_dropped(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			bw->mac_bw_drop_bytes += bytes;
		}
	}
}

static void
mac_srs_bw_stat_poll(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			bw->mac_bw_polled += bytes;
		}
	}
}

static void
mac_srs_bw_stat_intr(const mac_soft_ring_set_t *srs, const size_t bytes)
{
	for (size_t i = 0; i < srs->srs_bw_len; i++) {
		mac_bw_ctl_t *bw = srs->srs_bw[i];
		ASSERT(MUTEX_HELD(&bw->mac_bw_lock));
		if (mac_bw_ctl_is_enabled(bw)) {
			bw->mac_bw_intr += bytes;
		}
	}
}

/*
 * MAC_RX_SRS_ENQUEUE_CHAIN and MAC_TX_SRS_ENQUEUE_CHAIN
 *
 * queue a mp or chain in soft ring set and increment the
 * local count (srs_count) for the SRS and the shared counter
 * (srs_poll_pkt_cnt - shared between SRS and its soft rings
 * to track the total unprocessed packets for polling to work
 * correctly).
 */
#define	MAC_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz) {		\
	ASSERT(MUTEX_HELD(&(mac_srs)->srs_lock));			\
	if ((mac_srs)->srs_last != NULL)				\
		(mac_srs)->srs_last->b_next = (head);			\
	else								\
		(mac_srs)->srs_first = (head);				\
	(mac_srs)->srs_last = (tail);					\
	(mac_srs)->srs_count += count;					\
	(mac_srs)->srs_size += (sz);					\
}

#define	MAC_RX_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz, bw) {	\
	mac_srs_rx_t	*srs_rx = &(mac_srs)->srs_rx;		\
									\
	MAC_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz);		\
	atomic_add_32(&srs_rx->sr_poll_pkt_cnt, count);			\
	ASSERT3U(srs_rx->sr_poll_pkt_cnt, >, 0);			\
	if ((bw)) {			\
		mac_srs_bw_enqueue((mac_srs), (sz));			\
	}								\
}

#define	MAC_TX_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz) {	\
	mac_srs->srs_state |= SRS_ENQUEUED;				\
	MAC_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz);		\
}

/*
 * Turn polling on routines
 */
#define	MAC_SRS_POLLING_ON(mac_srs) {					\
	ASSERT(MUTEX_HELD(&(mac_srs)->srs_lock));			\
	if (((mac_srs)->srs_state &					\
	    (SRS_POLLING_CAPAB|SRS_POLLING)) == SRS_POLLING_CAPAB) {	\
		(mac_srs)->srs_state |= SRS_POLLING;			\
		(void) mac_hwring_disable_intr((mac_ring_handle_t)	\
		    (mac_srs)->srs_rx.sr_ring);			\
		(mac_srs)->srs_rx.sr_poll_on++;			\
		DTRACE_PROBE2(mac__poll__on, mac_soft_ring_set_t *,	\
		    (mac_srs), bool, false);				\
	}								\
}

#define	MAC_SRS_WORKER_POLLING_ON(mac_srs) {				\
	ASSERT(MUTEX_HELD(&(mac_srs)->srs_lock));			\
	if (((mac_srs)->srs_state &					\
	    (SRS_POLLING_CAPAB|SRS_WORKER|SRS_POLLING)) ==		\
	    (SRS_POLLING_CAPAB|SRS_WORKER)) {				\
		(mac_srs)->srs_state |= SRS_POLLING;			\
		(void) mac_hwring_disable_intr((mac_ring_handle_t)	\
		    (mac_srs)->srs_rx.sr_ring);			\
		(mac_srs)->srs_rx.sr_worker_poll_on++;		\
		DTRACE_PROBE2(mac__poll__on, mac_soft_ring_set_t *,	\
		    (mac_srs), bool, true);				\
	}								\
}

/*
 * MAC_SRS_POLL_RING
 *
 * Signal the SRS poll thread to poll the underlying H/W ring
 * provided it wasn't already polling (SRS_GET_PKTS was set).
 *
 * Poll thread gets to run only from mac_rx_srs_drain() and only
 * if the drain was being done by the worker thread.
 */
#define	MAC_SRS_POLL_RING(mac_srs) {					\
	mac_srs_rx_t	*srs_rx = &(mac_srs)->srs_rx;		\
									\
	ASSERT(MUTEX_HELD(&(mac_srs)->srs_lock));			\
	srs_rx->sr_poll_thr_sig++;					\
	if (((mac_srs)->srs_state &					\
	    (SRS_POLLING_CAPAB|SRS_WORKER|SRS_GET_PKTS)) ==		\
		(SRS_WORKER|SRS_POLLING_CAPAB)) {			\
		(mac_srs)->srs_state |= SRS_GET_PKTS;			\
		cv_signal(&(mac_srs)->srs_cv);				\
		DTRACE_PROBE1(mac__poll__req, mac_soft_ring_set_t *,	\
		    (mac_srs));						\
	} else {							\
		srs_rx->sr_poll_thr_busy++;				\
	}								\
}

/*
 * MAC_SRS_WORKER_WAKEUP
 *
 * Wake up the SRS worker thread to process the queue as long as
 * no one else is processing the queue. If we are optimizing for
 * latency, we wake up the worker thread immediately or else we
 * wait mac_srs_worker_wakeup_ticks before worker thread gets
 * woken up.
 */
int mac_srs_worker_wakeup_ticks = 0;
#define	MAC_SRS_WORKER_WAKEUP(mac_srs) {				\
	ASSERT(MUTEX_HELD(&(mac_srs)->srs_lock));			\
	if (!((mac_srs)->srs_state & SRS_PROC) &&			\
		(mac_srs)->srs_tid == NULL) {				\
		if (mac_srs_is_latency_opt((mac_srs)) ||		\
		    mac_srs_worker_wakeup_ticks == 0) {			\
			cv_signal(&(mac_srs)->srs_async);		\
		} else {						\
			(mac_srs)->srs_tid =				\
				timeout(mac_srs_fire, (mac_srs),	\
					mac_srs_worker_wakeup_ticks);	\
		}							\
	}								\
}

#define	TX_BANDWIDTH_MODE(mac_srs)					\
	((mac_srs)->srs_tx.st_mode == SRS_TX_BW ||			\
	    (mac_srs)->srs_tx.st_mode == SRS_TX_BW_FANOUT ||	\
	    (mac_srs)->srs_tx.st_mode == SRS_TX_BW_AGGR)

#define	TX_SRS_TO_SOFT_RING(mac_srs, head, hint) {			\
	ASSERT3U(tx_mode, !=, SRS_TX_DEFAULT);				\
	ASSERT3U(tx_mode, !=, SRS_TX_SERIALIZE);			\
	ASSERT3U(tx_mode, !=, SRS_TX_BW);				\
	if (tx_mode == SRS_TX_BW_FANOUT || tx_mode == SRS_TX_FANOUT) {	\
		(void) mac_tx_fanout_mode(mac_srs, head, hint, 0, NULL);\
	} else {							\
		(void) mac_tx_aggr_mode(mac_srs, head, hint, 0, NULL);	\
	}								\
}

/*
 * Called when the underlying device is out of descriptors. Set block,
 * refund any spent BW, and place our packets back to the head of the SRS.
 *
 * Always called from mac_tx_srs_drain() function. SRS_TX_BLOCKED
 * will be set only if srs_tx_woken_up is FALSE. If
 * srs_tx_woken_up is TRUE, it indicates that the wakeup arrived
 * before we grabbed srs_lock to set SRS_TX_BLOCKED. We need to
 * attempt to transmit again and not setting SRS_TX_BLOCKED does
 * that.
 */
static void
mac_tx_srs_block(mac_soft_ring_set_t *srs, mblk_t *head, const bool is_bw)
{
	ASSERT(MUTEX_HELD(&srs->srs_lock));

	mblk_t *tail = NULL;
	size_t chain_sz = 0;
	uint32_t count = 0;

	/*
	 * `tail` should be untouched on the initial chain, but we need to
	 * recount regardless.
	 */
	MAC_COUNT_CHAIN(srs, head, tail, count, chain_sz);

	tail->b_next = srs->srs_first;
	srs->srs_first = head;
	if (srs->srs_last == NULL) {
		srs->srs_last = tail;
	}

	srs->srs_count += count;
	srs->srs_size += chain_sz;

	if (is_bw) {
		mac_srs_bw_lock(srs);
		mac_srs_bw_refund_tx(srs, chain_sz);
		mac_srs_bw_unlock(srs);
	}

	if (srs->srs_tx.st_woken_up) {
		srs->srs_tx.st_woken_up = B_FALSE;
	} else {
		ASSERT3U(srs->srs_state & SRS_TX_BLOCKED, ==, 0);
		srs->srs_state |= SRS_TX_BLOCKED;
		srs->srs_tx.st_stat.mts_blockcnt++;
	}
}

static void
mac_stash_chain_hints(mblk_t *mp_chain, const uintptr_t fanout_hint)
{
	for (mblk_t *curr = mp_chain; curr != NULL; curr = curr->b_next) {
		if (curr->b_prev == NULL) {
			curr->b_prev = (mblk_t *)fanout_hint;
		}
	}
}

static void
mac_strip_chain_hints(mblk_t *mp_chain)
{
	for (mblk_t *curr = mp_chain; curr != NULL; curr = curr->b_next) {
		curr->b_prev = NULL;
	}
}

/*
 * MAC_TX_SRS_TEST_HIWAT
 *
 * Called before queueing a packet onto Tx SRS to test and set
 * SRS_TX_HIWAT if srs_count exceeds srs_tx_hiwat.
 */
#define	MAC_TX_SRS_TEST_HIWAT(srs, mp, tail, cnt, sz, cookie) {		\
	mac_srs_tx_t *srs_tx = &(srs)->srs_tx;			\
	boolean_t enqueue = 1;						\
									\
	if ((srs)->srs_count > srs_tx->st_hiwat) {			\
		/*							\
		 * flow-controlled. Store srs in cookie so that it	\
		 * can be returned as mac_tx_cookie_t to client		\
		 */							\
		(srs)->srs_state |= SRS_TX_HIWAT;			\
		cookie = (mac_tx_cookie_t)srs;				\
		srs_tx->st_hiwat_cnt++;					\
		if ((srs)->srs_count > srs_tx->st_max_q_cnt) {		\
			/* increment freed stats */			\
			srs_tx->st_stat.mts_sdrops += cnt;		\
			/*						\
			 * b_prev may be set to the fanout hint		\
			 * hence can't use freemsg directly		\
			 */						\
			mac_drop_chain(mp_chain, "SRS Tx max queue");	\
			DTRACE_PROBE1(tx_queued_hiwat,			\
			    mac_soft_ring_set_t *, srs);		\
			enqueue = 0;					\
		}							\
	}								\
	if (enqueue)							\
		MAC_TX_SRS_ENQUEUE_CHAIN(srs, mp, tail, cnt, sz);	\
}

/* Some utility macros */
#define	MAC_TX_SRS_DROP_MESSAGE(srs, chain, cookie, s) {		\
	mac_drop_chain((chain), (s));					\
	/* increment freed stats */					\
	(srs)->srs_tx.st_stat.mts_sdrops++;			\
	(cookie) = (mac_tx_cookie_t)(srs);				\
}

#define	MAC_TX_SET_NO_ENQUEUE(srs, mp_chain, ret_mp, cookie) {		\
	mac_srs->srs_state |= SRS_TX_WAKEUP_CLIENT;			\
	cookie = (mac_tx_cookie_t)srs;					\
	*ret_mp = mp_chain;						\
}

/*
 * Threshold used in receive-side processing to determine if handling
 * can occur in situ (in the interrupt thread) or if it should be left to a
 * worker thread.  Note that the constant used to make this determination is
 * not entirely made-up, and is a result of some emprical validation. That
 * said, the constant is left as a global variable to allow it to be
 * dynamically tuned in the field if and as needed.
 */
uintptr_t mac_rx_srs_stack_needed = 14336;
uint_t mac_rx_srs_stack_toodeep;

#ifndef STACK_GROWTH_DOWN
#error Downward stack growth assumed.
#endif

/* DATAPATH RUNTIME ROUTINES */

/*
 * mac_srs_fire
 *
 * Timer callback routine for waking up the SRS worker thread.
 */
static void
mac_srs_fire(void *arg)
{
	mac_soft_ring_set_t *mac_srs = (mac_soft_ring_set_t *)arg;

	mutex_enter(&mac_srs->srs_lock);
	if (mac_srs->srs_tid == NULL) {
		mutex_exit(&mac_srs->srs_lock);
		return;
	}

	mac_srs->srs_tid = NULL;
	if (!(mac_srs->srs_state & SRS_PROC))
		cv_signal(&mac_srs->srs_async);

	mutex_exit(&mac_srs->srs_lock);
}

/*
 * 'hint' is fanout_hint (type of uint64_t) which is given by the TCP/IP stack,
 * and it is used on the TX path.
 */
#define	HASH_HINT(hint)	\
	((hint) ^ ((hint) >> 24) ^ ((hint) >> 16) ^ ((hint) >> 8))


/*
 * hash based on the src address, dst address and the port information.
 */
#define	HASH_ADDR(src, dst, ports)					\
	(ntohl((src) + (dst)) ^ ((ports) >> 24) ^ ((ports) >> 16) ^	\
	((ports) >> 8) ^ (ports))

/*
 * Uniform distribution hash for IPv6 4-tuple.
 */
#define	HASH_ADDR6(src, dst, ports)					\
	((src.s6_addr32[0] ^ src.s6_addr32[1] ^                         \
	src.s6_addr32[2] ^ src.s6_addr32[3]) ^				\
	(dst.s6_addr32[0] ^ dst.s6_addr32[1] ^                          \
	dst.s6_addr32[2] ^ dst.s6_addr32[3]) ^				\
	((ports) >> 24) ^ ((ports) >> 16) ^	                        \
	((ports) >> 8) ^ (ports))

#define	COMPUTE_INDEX(key, sz)	(key % sz)

#define	ENQUEUE_MP(head, tail, cnt, sz, sz0, mp) {			\
	ASSERT3P((mp), !=, NULL);					\
	if ((tail) != NULL) {						\
		ASSERT3P((tail)->b_next, ==, NULL);			\
		(tail)->b_next = (mp);					\
	} else {							\
		ASSERT3P((head), ==, NULL);				\
		(head) = (mp);						\
	}								\
	(tail) = (mp);							\
	(cnt)++;							\
	(sz) += (sz0);							\
}

#define	MAC_FANOUT_DEFAULT	0
#define	MAC_FANOUT_RND_ROBIN	1
int mac_fanout_type = MAC_FANOUT_DEFAULT;

/*
 * Pair of local and remote ports in the transport header
 */
#define	PORTS_SIZE (sizeof (in_port_t) << 1)

/*
 * This routine delivers packets destined for an SRS into a soft ring member
 * of the set.
 *
 * Given a chain of packets, we need to split it up into multiple sub-chains
 * across the set of softrings we have. Instead of entering the soft
 * ring one packet at a time, we want to enter it in the form of a
 * chain otherwise we get this start/stop behaviour where the worker
 * thread goes to sleep and then next packet comes in forcing it to
 * wake up.
 *
 * Packets given to this function *must* have been preprocessed by
 * mac_standardise_pkt() or similar. At this point in the pipeline we expect
 * that packets' outermost headers are pulled up into a single segment, that
 * parse MEOI has been stored in the packet, and that L3+ headers have been
 * suitably aligned to a 4B boundary if the platform does not allow for
 * unaligned reads.
 *
 * Note:
 * Since we know what the maximum fanout possible is, we create an array
 * of 'MAX_SR_FANOUT' for the head, tail, cnt and sz variables so that we
 * can enter the softrings with a chain. We need the MAX_SR_FANOUT so we can
 * allocate the arrays on the stack (a kmem_alloc for each packet would be
 * expensive). If we ever want to have the ability to have unlimited fanout, we
 * should probably declare a head, tail, cnt, sz with each soft ring (a data
 * struct which contains a softring along with these members) and create an
 * array of this uber struct so we don't have to do kmem_alloc.
 */
static void
mac_rx_srs_fanout(mac_soft_ring_set_t *mac_srs, mblk_t *head)
{
	mblk_t			*headmp[MAX_SR_FANOUT] = { 0 };
	mblk_t			*tailmp[MAX_SR_FANOUT] = { 0 };
	int			cnt[MAX_SR_FANOUT] = { 0 };
	size_t			sz[MAX_SR_FANOUT] = { 0 };
	mac_srs_rx_t		*srs_rx = &mac_srs->srs_rx;

	const bool never_round_robin =
	    (mac_srs->srs_type & SRST_CLIENT_POLL) != 0;
	const bool do_round_robin = !never_round_robin &&
	    (mac_fanout_type == MAC_FANOUT_RND_ROBIN);

	/*
	 * Softrings can be created/destroyed, but only under Rx quiescence.
	 * Being here *requires* that `SRS_PROC` is set, which prohibits the
	 * worker thread from upgrading `SRS_QUIESCE` to `SRS_QUIESCE_DONE`, and
	 * thus the quiesce cannot yet proceed. Because of this it is fine to
	 * access the soft ring count and rings themselves without `srs_lock`.
	 */
	const uint32_t fanout_cnt = mac_srs->srs_soft_ring_count;

	/*
	 * We got a chain from SRS that we need to send to the soft rings.
	 * Use protocol information to derive the flow hash of each for this
	 * purpose. If there are client flow bindings which poll the softrings,
	 * then they are often reliant on the hash being consistent for any
	 * given flow to maintain SQueue bindings or similar.
	 */
	while (head != NULL) {
		uint_t indx = 0;

		if (do_round_robin) {
			indx = (srs_rx->sr_ind++) % fanout_cnt;
			goto enqueue;
		}

		mblk_t *mp = head;
		head = head->b_next;
		mp->b_next = NULL;

		const ssize_t l2hlen = meoi_fast_l2hlen(mp);
		const ssize_t l3hlen = meoi_fast_l3hlen(mp);
		const ssize_t l4hlen = meoi_fast_l4hlen(mp);
		ASSERT3S(l2hlen, >=, 0);
		const size_t total_hdr_len = l2hlen +
		    MAX(0, l3hlen) + MAX(0, l4hlen);

		/*
		 * The stack should have ensured by this point that all packets
		 * are MEOI'd and have L3 correctly aligned.
		 */
		ASSERT3U(total_hdr_len, <=, MBLKL(mp));
		const int32_t l3proto = meoi_fast_l3proto(mp);
		const int16_t l4proto = meoi_fast_l4proto(mp);
		if (l3proto < 0 || l3hlen < 0) {
			/* Go out on softring 0, can't even do addr fanout. */
			goto enqueue;
		}

		/*
		 * Direct access to the L3/L4 headers will fall safely within
		 * the mblk.
		 */
		uint_t hash = 0;
		uint32_t ports = 0;
		const ipha_t *ipha = (ipha_t *)(mp->b_rptr + l2hlen);
		const ip6_t *ip6 = (ip6_t *)(mp->b_rptr + l2hlen);

		if (l4proto < 0 || l4hlen < 0) {
			goto compute_index;
		}
		switch (l4proto) {
		case IPPROTO_TCP:
		case IPPROTO_UDP:
		case IPPROTO_SCTP:
		case IPPROTO_ESP:
			/*
			 * Since the above checks ensure that the first
			 * mblk covers the L2-L4 headers, we can be
			 * confident that the "ports" portion of the
			 * hashing payload is covered too.
			 */
			ASSERT3U(l4hlen, >=, PORTS_SIZE);
			ports = *(uint32_t *)(mp->b_rptr + l2hlen + l3hlen);
			DTRACE_PROBE3(srs__fanout__proto,
			    uint8_t, l4proto,
			    mblk_t *, mp,
			    mac_soft_ring_set_t *, mac_srs);
			break;
		default:
			DTRACE_PROBE3(srs__fanout__unhandled__proto,
			    uint8_t, l4proto,
			    mblk_t *, mp,
			    mac_soft_ring_set_t *, mac_srs);
			break;
		}

		ASSERT3S(l3proto, >=, 0);

compute_index:
		if (l3proto == ETHERTYPE_IP) {
			hash = HASH_ADDR(ipha->ipha_src, ipha->ipha_dst, ports);
		} else if (l3proto == ETHERTYPE_IPV6) {
			hash = HASH_ADDR6(ip6->ip6_src, ip6->ip6_dst, ports);
		} else {
			hash = HASH_HINT(ports);
		}
		indx = COMPUTE_INDEX(hash, fanout_cnt);
enqueue:
		ENQUEUE_MP(headmp[indx], tailmp[indx], cnt[indx], sz[indx],
		    msgdsize(mp), mp);
	}

	for (uint32_t i = 0; i < fanout_cnt; i++) {
		if (headmp[i] != NULL) {
			mac_soft_ring_t	*softring = mac_srs->srs_soft_rings[i];

			ASSERT3P(tailmp[i]->b_next, ==, NULL);
			mac_rx_soft_ring_process(softring,
			    headmp[i], tailmp[i], cnt[i], sz[i]);
		}
	}
}

#define	SRS_BYTES_TO_PICKUP	150000
ssize_t	max_bytes_to_pickup = SRS_BYTES_TO_PICKUP;

/*
 * mac_rx_srs_poll_ring
 *
 * This SRS Poll thread uses this routine to poll the underlying hardware
 * Rx ring to get a chain of packets. It can inline process that chain
 * if mac_latency_optimize is set (default) or signal the SRS worker thread
 * to do the remaining processing.
 *
 * Since packets come in the system via interrupt or poll path, we also
 * update the stats and deal with promiscous clients here.
 */
void
mac_rx_srs_poll_ring(mac_soft_ring_set_t *mac_srs)
{
	kmutex_t		*lock = &mac_srs->srs_lock;
	kcondvar_t		*async = &mac_srs->srs_cv;
	mac_srs_rx_t		*srs_rx = &mac_srs->srs_rx;
	callb_cpr_t		cprinfo;
	ssize_t			bytes_to_pickup;
	mac_client_impl_t	*smcip;
	boolean_t		is_bw;

	CALLB_CPR_INIT(&cprinfo, lock, callb_generic_cpr, "mac_srs_poll");
	mutex_enter(lock);

start:
	for (;;) {
		if (mac_srs->srs_state & SRS_PAUSE)
			goto done;

		CALLB_CPR_SAFE_BEGIN(&cprinfo);
		cv_wait(async, lock);
		CALLB_CPR_SAFE_END(&cprinfo, lock);

		if (mac_srs->srs_state & SRS_PAUSE)
			goto done;

		bool is_bw = mac_srs_is_bw_controlled(mac_srs);
check_again:
		is_bw = mac_srs_is_bw_controlled(mac_srs);
		if (is_bw) {
			/*
			 * We pick as many bytes as we are allowed to queue.
			 * Its possible that we will exceed the total
			 * packets queued in case this SRS is part of the
			 * Rx ring group since > 1 poll thread can be pulling
			 * upto the max allowed packets at the same time
			 * but that should be OK.
			 */
			mac_srs_bw_lock(mac_srs);
			if (!mac_srs_bw_enqueue_bound(mac_srs,
			    &bytes_to_pickup)) {
				bytes_to_pickup = max_bytes_to_pickup;
			}
			/*
			 * We shouldn't have been signalled if we
			 * have 0 or less bytes to pick but since
			 * some of the bytes accounting is driver
			 * dependant, we do the safety check.
			 */
			if (bytes_to_pickup < 0) {
				bytes_to_pickup = 0;
			}
			mac_srs_bw_unlock(mac_srs);
		} else {
			/*
			 * ToDO: Need to change the polling API
			 * to add a packet count and a flag which
			 * tells the driver whether we want packets
			 * based on a count, or bytes, or all the
			 * packets queued in the driver/HW. This
			 * way, we never have to check the limits
			 * on poll path. We truly let only as many
			 * packets enter the system as we are willing
			 * to process or queue.
			 *
			 * Something along the lines of
			 * pkts_to_pickup = mac_soft_ring_max_q_cnt -
			 *	mac_srs->srs_poll_pkt_cnt
			 */

			/*
			 * Since we are not doing B/W control, pick
			 * as many packets as allowed.
			 */
			bytes_to_pickup = max_bytes_to_pickup;
		}

		/* Poll the underlying hardware */
		mutex_exit(lock);
		mblk_t *head = MAC_HWRING_POLL(srs_rx->sr_ring,
		    (int)bytes_to_pickup);
		mutex_enter(lock);

		ASSERT3U(mac_srs->srs_state & SRS_POLL_THR_OWNER, ==,
		    SRS_POLL_THR_OWNER);

		mblk_t *tail = head;
		mblk_t *mp = head;
		uint32_t count = 0;
		size_t sz = 0;
		while (mp != NULL) {
			tail = mp;
			sz += msgdsize(mp);
			mp = mp->b_next;
			count++;
		}

		DTRACE_PROBE3(mac__poll__get, mac_soft_ring_set_t *, mac_srs,
		    uint32_t, count, size_t, sz);

		if (head != NULL) {
			tail->b_next = NULL;
			smcip = mac_srs->srs_mcip;

			SRS_RX_STAT_UPDATE(mac_srs, pollbytes, sz);
			SRS_RX_STAT_UPDATE(mac_srs, pollcnt, count);

			/*
			 * If there are any promiscuous mode callbacks
			 * defined for this MAC client, pass them a copy
			 * if appropriate and also update the counters.
			 */
			if (smcip != NULL) {
				if (smcip->mci_mip->mi_promisc_list != NULL) {
					mac_promisc_dispatch(smcip->mci_mip,
					    head, NULL, B_FALSE);
				}
			}
			if (is_bw) {
				mac_srs_bw_lock(mac_srs);
				mac_srs_bw_stat_poll(mac_srs, sz);
			}
			MAC_RX_SRS_ENQUEUE_CHAIN(mac_srs, head, tail, count, sz,
			    is_bw);
			if (is_bw) {
				mac_srs_bw_unlock(mac_srs);
			}
			if (count <= 10)
				srs_rx->sr_stat.mrs_chaincntundr10++;
			else if (count > 10 && count <= 50)
				srs_rx->sr_stat.mrs_chaincnt10to50++;
			else
				srs_rx->sr_stat.mrs_chaincntover50++;
		}

		/*
		 * We are guaranteed that SRS_PROC will be set if we
		 * are here. Also, poll thread gets to run only if
		 * the drain was being done by a worker thread although
		 * its possible that worker thread is still running
		 * and poll thread was sent down to keep the pipeline
		 * going instead of doing a complete drain and then
		 * trying to poll the NIC.
		 *
		 * So we need to check SRS_WORKER flag to make sure
		 * that the worker thread is not processing the queue
		 * in parallel to us. The flags and conditions are
		 * protected by the srs_lock to prevent any race. We
		 * ensure that we don't drop the srs_lock from now
		 * till the end and similarly we don't drop the srs_lock
		 * in mac_rx_srs_drain() till similar condition check
		 * are complete. The mac_rx_srs_drain() needs to ensure
		 * that SRS_WORKER flag remains set as long as its
		 * processing the queue.
		 */
		const bool worker_live = (mac_srs->srs_state & SRS_WORKER) != 0;
		if (!worker_live && mac_srs->srs_first != NULL) {
			/*
			 * We have packets to process and worker thread
			 * is not running. Check to see if poll thread is
			 * allowed to process.
			 */
			if (mac_srs_is_latency_opt(mac_srs)) {
				mac_srs->srs_drain_func(mac_srs,
				    SRS_POLL_PROC);
				if (!(mac_srs->srs_state & SRS_PAUSE) &&
				    srs_rx->sr_poll_pkt_cnt <=
				    srs_rx->sr_lowat) {
					srs_rx->sr_poll_again++;
					goto check_again;
				}
				/*
				 * We are already above low water mark
				 * so stay in the polling mode but no
				 * need to poll. Once we dip below
				 * the polling threshold, the processing
				 * thread (soft ring) will signal us
				 * to poll again (MAC_UPDATE_SRS_COUNT)
				 */
				srs_rx->sr_poll_drain_no_poll++;
				mac_srs->srs_state &= ~(SRS_PROC|SRS_GET_PKTS);
				/*
				 * In B/W control case, its possible
				 * that the backlog built up due to
				 * B/W limit being reached and packets
				 * are queued only in SRS. In this case,
				 * we should schedule worker thread
				 * since no one else will wake us up.
				 */
				if (mac_srs_is_bw_controlled(mac_srs) &&
				    (mac_srs->srs_tid == NULL)) {
					mac_srs->srs_tid =
					    timeout(mac_srs_fire, mac_srs, 1);
					srs_rx->sr_poll_worker_wakeup++;
				}
			} else {
				/*
				 * Wakeup the worker thread for more processing.
				 * We optimize for throughput in this case.
				 */
				mac_srs->srs_state &= ~(SRS_PROC|SRS_GET_PKTS);
				MAC_SRS_WORKER_WAKEUP(mac_srs);
				srs_rx->sr_poll_sig_worker++;
			}
		} else if (!worker_live && mac_srs->srs_first == NULL) {
			/*
			 * There is nothing queued in SRS, plus we
			 * didn't get anything from the H/W
			 * as well (head == NULL);
			 */
			ASSERT3P(head, ==, NULL);
			mac_srs->srs_state &= ~(SRS_PROC|SRS_GET_PKTS);

			/*
			 * If we have a packets in soft ring, don't allow
			 * more packets to come into this SRS by keeping the
			 * interrupts off but not polling the H/W. The
			 * poll thread will get signalled as soon as
			 * srs_poll_pkt_cnt dips below poll threshold.
			 */
			if (srs_rx->sr_poll_pkt_cnt == 0) {
				srs_rx->sr_poll_intr_enable++;
				MAC_SRS_POLLING_OFF(mac_srs);
			} else {
				/*
				 * We know nothing is queued in SRS
				 * since we are here after checking
				 * srs_first is NULL. The backlog
				 * is entirely due to packets queued
				 * in Soft ring which will wake us up
				 * and get the interface out of polling
				 * mode once the backlog dips below
				 * sr_poll_thres.
				 */
				srs_rx->sr_poll_no_poll++;
			}
		} else {
			/*
			 * Worker thread is already running and there are
			 * packets for it to handle. Nothing much to do.
			 * If the polling was enabled, worker thread will deal
			 * with that.
			 */
			mac_srs->srs_state &= ~SRS_GET_PKTS;
			srs_rx->sr_poll_goto_sleep++;
		}
	}
done:
	mac_srs->srs_state |= SRS_POLL_THR_QUIESCED;
	cv_signal(&mac_srs->srs_async);
	/*
	 * If this is a temporary quiesce then wait for the restart signal
	 * from the srs worker. Then clear the flags and signal the srs worker
	 * to ensure a positive handshake and go back to start.
	 */
	while (!(mac_srs->srs_state & (SRS_CONDEMNED | SRS_POLL_THR_RESTART)))
		cv_wait(async, lock);
	if (mac_srs->srs_state & SRS_POLL_THR_RESTART) {
		ASSERT3U(mac_srs->srs_state & SRS_CONDEMNED, ==, 0);
		mac_srs->srs_state &=
		    ~(SRS_POLL_THR_QUIESCED | SRS_POLL_THR_RESTART);
		cv_signal(&mac_srs->srs_async);
		goto start;
	} else {
		mac_srs->srs_state |= SRS_POLL_THR_EXITED;
		cv_signal(&mac_srs->srs_async);
		CALLB_CPR_EXIT(&cprinfo);
		thread_exit();
	}
}

/*
 * mac_srs_pick_chain
 *
 * In Bandwidth control case, checks how many packets can be processed
 * and return them in a sub chain.
 */
static mblk_t *
mac_srs_pick_chain(mac_soft_ring_set_t *mac_srs, mblk_t **chain_tail,
    size_t *chain_sz, uint32_t *chain_cnt)
{
	ASSERT(MUTEX_HELD(&mac_srs->srs_lock));
	size_t admit_at_most = 0;
	const bool is_limited = mac_srs_bw_dequeue_bound(mac_srs,
	    &admit_at_most);

	/*
	 * We have space to admit the entire chain.
	 * If we have only one packet and are not *over* budget, let it through,
	 * and the bandwidth refresh logic will account for cases where we have
	 * spent multiple ticks' budget.
	 */
	if (!is_limited || mac_srs->srs_size <= admit_at_most ||
	    (admit_at_most > 0 && mac_srs->srs_count == 1)) {
		mac_srs_bw_dequeue(mac_srs, mac_srs->srs_size);

		mblk_t *head = mac_srs->srs_first;
		*chain_tail = mac_srs->srs_last;
		*chain_sz = mac_srs->srs_size;
		*chain_cnt = mac_srs->srs_count;

		mac_srs->srs_first = NULL;
		mac_srs->srs_last = NULL;
		mac_srs->srs_count = 0;
		mac_srs->srs_size = 0;
		return (head);
	}

	ASSERT(is_limited);

	if (admit_at_most == 0) {
		/* One or more of our bandwidth controls is at/over capacity. */
		*chain_tail = NULL;
		*chain_cnt = 0;
		*chain_sz = 0;
		return (NULL);
	}

	ASSERT3U(admit_at_most, >=, 1);

	/*
	 * Can't clear the entire backlog. We need to find how many packets to
	 * pick. As above we must accept at least one, and rely on refresh to
	 * keep the relevant controls blocked until the right tick.
	 */
	mblk_t *head = NULL;
	mblk_t *tail = NULL;
	size_t tsz = 0;
	uint32_t cnt = 0;
	mblk_t *mp = NULL;

	while ((mp = mac_srs->srs_first) != NULL) {
		const size_t sz = msgdsize(mp);

		if (tsz + sz > admit_at_most && cnt != 0)
			break;

		tsz += sz;
		cnt++;
		mac_srs->srs_count--;
		/*
		 * `srs_size` is always kept up-to-date regardless of BW state,
		 * so we don't need to saturate against `srs_size` (unlike
		 * `mac_srs_bw_dequeue`).
		 */
		mac_srs->srs_size -= sz;
		if (tail != NULL) {
			tail->b_next = mp;
		} else {
			head = mp;
		}
		tail = mp;
		mac_srs->srs_first = mac_srs->srs_first->b_next;
	}

	mac_srs_bw_dequeue(mac_srs, tsz);

	if (mac_srs->srs_first == NULL) {
		mac_srs->srs_last = NULL;
	}

	if (tail != NULL) {
		tail->b_next = NULL;
	}

	*chain_tail = tail;
	*chain_cnt = cnt;
	*chain_sz = tsz;

	return (head);
}

static void
mac_rx_srs_deliver(mac_soft_ring_set_t *mac_srs, mac_pkt_list_t *list)
{
	if (!mac_pkt_list_is_empty(list)) {
		ASSERT3U(mac_srs->srs_soft_ring_count, !=, 0);
		if (mac_srs->srs_soft_ring_count > 1) {
			mac_rx_srs_fanout(mac_srs, list->mpl_head);
		} else {
			mac_rx_soft_ring_process(mac_srs->srs_soft_rings[0],
			    list->mpl_head, list->mpl_tail, list->mpl_count,
			    list->mpl_size);
		}
		list->mpl_head = NULL;
		list->mpl_tail = NULL;
		list->mpl_count = 0;
		list->mpl_size = 0;
	}
}


/*
 * Ensure that a network packet is in general fastpath eligible, and drop
 * any non-data STREAMS messages. This entails:
 *  - Ensuring that L2/3/4 headers are contiguous.
 *  - Ensuring that L3 headers are 4B-aligned.
 *  - Ensuring the header-containing mblks are owned.
 *  - Packets have MEOI inserted for flow resolution.
 *
 * Takes ownership of the passed in mblk_t, freeing it and allocating another
 * if a pullup is required.
 *
 * Doing this requires extra work when the driver cannot fill in this info. This
 * should be limited to use only *after* packets have been handed off to the
 * SRS, so as not to impact pure-polling work.
 */
mblk_t *
mac_standardise_pkt(const mac_client_impl_t *mcip, mblk_t *mp)
{
	ASSERT3P(mcip, !=, NULL);
	ASSERT3P(mp, !=, NULL);
	ASSERT3P(mp->b_next, ==, NULL);

	if (DB_TYPE(mp) != M_DATA) {
		mac_drop_pkt(mp,
		    "network packets must have type M_DATA, saw %d",
		    DB_TYPE(mp));
		return (NULL);
	}

	const bool is_ether =
	    (mcip->mci_mip->mi_info.mi_nativemedia == DL_ETHER);
	bool force_set_info = false;
	mac_ether_offload_info_t meoi = { 0 };
	mac_ether_offload_info_t inner_meoi = { 0 };
	if (is_ether) {
		mac_ether_offload_info(mp, &meoi, &inner_meoi);
	} else {
		mac_header_info_t non_ether_mhi;
		if (mac_header_info((mac_handle_t)mcip->mci_mip,
		    mp, &non_ether_mhi) != 0) {
			mac_drop_pkt(mp, "illegal L2 info");
			return (NULL);
		}
		meoi.meoi_l2hlen = non_ether_mhi.mhi_hdrsize;
		meoi.meoi_l3proto = non_ether_mhi.mhi_bindsap;
		meoi.meoi_flags = MEOI_L2INFO_SET;
		(void) mac_partial_offload_info(mp, 0, &meoi);
		meoi.meoi_tuntype = mac_ether_tun_type(mp);
		force_set_info = true;
	}

	if ((meoi.meoi_flags & MEOI_L2INFO_SET) == 0) {
		mac_drop_pkt(mp, "illegal L2 info");
		return (NULL);
	}
	size_t needed_len = meoi.meoi_l2hlen;
	if ((meoi.meoi_flags & MEOI_L3INFO_SET) != 0) {
		needed_len += meoi.meoi_l3hlen;
	}
	if ((meoi.meoi_flags & MEOI_L4INFO_SET) != 0) {
		needed_len += meoi.meoi_l4hlen;
	} else if ((meoi.meoi_flags & MEOI_L3INFO_SET) != 0 &&
	    meoi.meoi_l4proto == IPPROTO_ESP) {
		/*
		 * While MEOI is unable to parse ESP headers, for the purposes
		 * of classification here, we treat such packets like UDP, so we
		 * can grant it a reprieve here.  This is acceptable since we
		 * will not go rooting around in the ESP headers.
		 *
		 * ESP header should consist of at least 8 octets
		 */
		meoi.meoi_l4hlen = 8;
		meoi.meoi_flags |= MEOI_L4INFO_SET;
		needed_len += meoi.meoi_l4hlen;
	}
	const size_t head_len = MBLKL(mp);
	const uint8_t *l3_start = mp->b_rptr + meoi.meoi_l2hlen;
	const bool need_align = !OK_32PTR(l3_start);

	/*
	 * Enforce parsed headers are all contiguous. If we're doing a pullup
	 * for any reason, make sure that we can guarantee L3+ alignment since
	 * we're copying out these bytes anyway.
	 */
	if (DB_REF(mp) > 1 || need_align || head_len < needed_len) {
		const size_t pad = (4 - (meoi.meoi_l2hlen % 4)) % 4;
		mblk_t *new_mp = msgpullup_pad(mp, needed_len, pad);
		if (new_mp != NULL) {
			if (DB_CKSUMFLAGS(mp) != 0) {
				mac_hcksum_clone(mp, new_mp);
			}
			freemsg(mp);
			mp = new_mp;
		} else {
			freemsg(mp);
			return (NULL);
		}
	}

	/*
	 * Assume that if any info is set, the client should be trusted to have
	 * filled out all relevant information.
	 */
	if (force_set_info || !mac_ether_any_set_pktinfo(mp)) {
		mac_ether_set_pktinfo(mp, &meoi,
		    ((meoi.meoi_tuntype == METT_NONE) ? NULL :
		    &inner_meoi));
	}

	return (mp);
}

/*
 * Ensure that a set of packets meet the constraints described in
 * `mac_standardise_pkt`.
 *
 * Callers must check the packet count on `set` before/after this function is
 * called to determine whether any packets were dropped, especially where SRS
 * state and poll packet counts are concerned.
 *
 * Returns whether all packets belong to a single flow.
 */
static bool
mac_standardise_pkts(const mac_client_impl_t *mcip, mac_pkt_list_t *set,
    mblk_t *mp)
{
	bool single_flow = true;
	mblk_t *flow_head = NULL;

	/*
	 * TODO(ky): tunnel awareness?
	 * TODO(ky): same frag/vlan state?
	 */

	/*
	 * State of the first packet for flow comparison.
	 */
	int32_t l3ty = -1;
	int16_t l4ty = -1;
	size_t l3off = 0;
	size_t l4off = 0;

	/*
	 * Called on *entry* to mac_rx_srs_drain. All packets should be as-yet
	 * unclassified in this flowtree.
	 */
	while (mp != NULL) {
		mblk_t *curr = mp;
		mp = mp->b_next;
		curr->b_next = NULL;

		mblk_t *processed = mac_standardise_pkt(mcip, curr);
		if (processed == NULL) {
			continue;
		}
		mac_pkt_list_append(set, processed);

		if (!single_flow || mp == NULL)
			continue;

		if (flow_head == NULL) {
			flow_head = processed;
			l3ty = meoi_fast_l3proto(processed);
			l4ty = meoi_fast_l4proto(processed);
			l3off = MAX(0, meoi_fast_l2hlen(processed));
			l4off = l3off + MAX(0, meoi_fast_l3hlen(processed));

			continue;
		}

		/* Compare against existing flow_head */
		single_flow &= (meoi_fast_l3proto(processed) == l3ty &&
		    meoi_fast_l4proto(processed) == l4ty);
		if (!single_flow)
			continue;

		single_flow &= (bcmp(flow_head->b_rptr, processed->b_rptr,
		    2 * sizeof (struct ether_header)) == 0);
		if (!single_flow || l3ty < 0)
			continue;

		const size_t curr_l3off = MAX(0, meoi_fast_l2hlen(processed));

		if (l3ty == ETHERTYPE_IP) {
			const uint64_t *src = (uint64_t *)(flow_head->b_rptr +
			    l3off + offsetof(ipha_t, ipha_src));
			const uint64_t *dst = (uint64_t *)(processed->b_rptr +
			    curr_l3off + offsetof(ipha_t, ipha_src));

			single_flow &= (*src == *dst);
		} else if (l3ty == ETHERTYPE_IPV6) {
			const uint64_t *src = (uint64_t *)(flow_head->b_rptr +
			    l3off + offsetof(ip6_t, ip6_src));
			const uint64_t *dst = (uint64_t *)(processed->b_rptr +
			    curr_l3off + offsetof(ip6_t, ip6_src));

			single_flow &= (src[0] == dst[0] && src[1] == dst[1] &&
			    src[2] == dst[2] && src[3] == dst[3]);
		} else {
			/* cannot make guarantees about this traffic */
			single_flow = false;
		}

		if (!single_flow || l4ty < 0)
			continue;

		const size_t curr_l4off = curr_l3off +
		    MAX(0, meoi_fast_l3hlen(processed));

		switch (l4ty) {
		case IPPROTO_UDP:
		case IPPROTO_TCP:
		case IPPROTO_SCTP:
		case IPPROTO_ESP: {
			const uint32_t *src = (uint32_t *)(flow_head->b_rptr +
			    l4off);
			const uint32_t *dst = (uint32_t *)(processed->b_rptr +
			    curr_l4off);

			single_flow &= (*src == *dst);
			break;
		}
		default:
			/* cannot make guarantees about this traffic */
			single_flow = false;
			break;
		}
	}

	return (single_flow);
}

/*
 * Determine whether a packet matches a target subflow, in the context of a
 * flowtree walk. Subflows matched using this function are more expensive,
 * as they do not rely on MEOI parse information.
 *
 * This code duplicates `mac_flow_lookup`, and should be retired once all
 * subflows can be represented as `mac_flow_match_t`s.
 */
static bool
mac_subflow_is_match(flow_entry_t *flent, mblk_t *mp)
{
	flow_state_t	s;
	boolean_t	retried = B_FALSE;
	int		err;

	s.fs_flags = FLOW_INBOUND;
retry:
	s.fs_mp = mp;

	ASSERT3P(flent, !=, NULL);
	mac_client_impl_t *mcip = (mac_client_impl_t *)flent->fe_mcip;
	ASSERT3P(mcip, !=, NULL);
	flow_tab_t *ft = mcip->mci_subflow_tab;
	ASSERT3P(ft, !=, NULL);
	flow_ops_t *ops = &ft->ft_ops;

	/*
	 * Walk the list of predeclared accept functions.
	 * Each of these would accumulate enough state to allow the next
	 * accept routine to make progress.
	 */
	for (int i = 0; i < FLOW_MAX_ACCEPT && ops->fo_accept[i] != NULL; i++) {
		if ((err = (ops->fo_accept[i])(ft, &s)) != 0) {
			mblk_t	*last;

			/*
			 * ENOBUFS indicates that the mp could be too short
			 * and may need a pullup.
			 */
			if (err != ENOBUFS || retried)
				return (false);

			/*
			 * The pullup is done on the last processed mblk, not
			 * the starting one. pullup is not done if the mblk
			 * has references or if b_cont is NULL.
			 */
			last = s.fs_mp;
			if (DB_REF(last) > 1 || last->b_cont == NULL ||
			    pullupmsg(last, -1) == 0)
				return (false);

			retried = B_TRUE;
			DTRACE_PROBE2(need_pullup, flow_tab_t *, ft,
			    flow_state_t *, &s);
			goto retry;
		}
	}

	/*
	 * Hash functions can initialise parts of flow_state_t used in the match
	 * itself.
	 */
	(void) ops->fo_hash(ft, &s);
	return (flent->fe_match(ft, flent, &s));
}

/*
 * Returns whether a packet successfully matches a packet filter associated
 * with a flow.
 */
static bool
mac_pkt_is_flow_match(flow_entry_t *flent, const mac_flow_match_t *match,
    mblk_t *mp)
{
	ASSERT3P(flent, !=, NULL);
	ASSERT3P(mp, !=, NULL);

	if (match->mfm_cond != 0) {
		if ((match->mfm_cond & MFC_NOFRAG) != 0) {
			if (meoi_fast_fragmented(mp)) {
				return (false);
			}
		}
		if ((match->mfm_cond & MFC_UNICAST) != 0) {
			const bool too_small = meoi_fast_l2hlen(mp) <
			    sizeof (struct ether_header);
			const struct ether_header *ether =
			    (struct ether_header *)mp->b_rptr;
			if (too_small || (ether->ether_dhost.ether_addr_octet[0]
			    & 0x01) != 0) {
				return (false);
			}
		}
	}

	/* Perform the actual match here */
	switch (match->mfm_type) {
	case MFM_L3_PROTO:
		return (meoi_fast_l3proto(mp) == match->mfm_l3_proto);
	case MFM_L4_PROTO:
		return (meoi_fast_l4proto(mp) == match->mfm_l4_proto);
	case MFM_L2_DST:
		return (meoi_fast_l2hlen(mp) >= sizeof (struct ether_header) &&
		    bcmp(mp->b_rptr, match->mfm_l2addr, ETHERADDRL) == 0);
	case MFM_L2_SRC:
		return (meoi_fast_l2hlen(mp) >= sizeof (struct ether_header) &&
		    bcmp(mp->b_rptr + ETHERADDRL, match->mfm_l2addr,
		    ETHERADDRL) == 0);
	case MFM_L2_VID:
		return (meoi_fast_is_vlan(mp) &&
		    meoi_fast_l2hlen(mp) >= sizeof (struct ether_vlan_header) &&
		    ((struct ether_vlan_header *)mp->b_rptr)->ether_tci ==
		    match->mfm_vid);
	case MFM_L4_SRC: {
		const ssize_t l4off = meoi_fast_l4off(mp);
		return (l4off >= 0 && meoi_fast_l4hlen(mp) >= PORTS_SIZE &&
		    *((uint16_t *)(mp->b_rptr + l4off)) ==
		    match->mfm_l4addr);
	}
	case MFM_L4_DST: {
		const ssize_t l4off = meoi_fast_l4off(mp);
		return (l4off >= 0 && meoi_fast_l4hlen(mp) >= PORTS_SIZE &&
		    *((uint16_t *)(mp->b_rptr + l4off + sizeof (uint16_t))) ==
		    match->mfm_l4addr);
	}
	case MFM_SUBFLOW:
		return (mac_subflow_is_match(flent, mp));
	case MFM_ALL: {
		const mac_flow_match_list_t *list = match->mfm_list;
		ASSERT3P(list, !=, NULL);
		for (size_t i = 0; i < list->mfml_len; i++) {
			const mac_flow_match_t *el = &list->mfml_match[i];
			if (!mac_pkt_is_flow_match(flent, el, mp)) {
				return (false);
			}
		}
		return (true);
	}
	case MFM_ANY: {
		const mac_flow_match_list_t *list = match->mfm_list;
		ASSERT3P(list, !=, NULL);
		for (size_t i = 0; i < list->mfml_len; i++) {
			const mac_flow_match_t *el = &list->mfml_match[i];
			if (mac_pkt_is_flow_match(flent, match, mp)) {
				return (true);
			}
		}
		return (false);
	}
	/*
	 * Any remote/local matches should have been converted to
	 * source/destination matches during flowtree construction.
	 */
	case MFM_L4_REMOTE:
	case MFM_L4_LOCAL:
	default:
		return (false);
	}
}

/*
 * Refund credit to a `mac_bw_ctl_t` for any packets which were policed by
 * a subsequent bandwidth control.
 */
static void
mac_bw_ctl_do_refund(flow_tree_bw_refund_t *bw)
{
	if (bw->ftbr_size != 0) {
		mutex_enter(&bw->ftbr_bw->mac_bw_lock);
		bw->ftbr_bw->mac_bw_sz -= MIN(bw->ftbr_size,
		    bw->ftbr_bw->mac_bw_sz);
		if (bw->ftbr_bw->mac_bw_used < bw->ftbr_bw->mac_bw_limit) {
			bw->ftbr_bw->mac_bw_state &= ~BW_ENFORCED;
		}
		mutex_exit(&bw->ftbr_bw->mac_bw_lock);
	}
}

/*
 * Move all packets matching the flow at enode from the packet list to_class
 * into classed.
 *
 * The flag single_flow is used when MAC has believes that all packets in
 * to_class belong to the same flow. This allows us to only classify the first
 * packet and leave or move the entire chain on that basis as an optimisation.
 */
static void
mac_walk_flow_tree_match(const flow_tree_enter_node_t *enode,
    mac_pkt_list_t *to_class, mac_pkt_list_t *classed, const bool single_flow)
{
	mblk_t *curr = to_class->mpl_head;
	mblk_t *prev = NULL;

	/*
	 * curr can be NULL here. The most common reason this can be the case
	 * is due to sibling flows visited after dropping off all packets. We
	 * may want to more readily perform an early return from the walker in
	 * the single-flow case and/or store a parent enode index to make this
	 * case less likely.
	 */
	if (curr == NULL)
		return;

	if (single_flow) {
		const bool is_match = curr != NULL &&
		    mac_pkt_is_flow_match(enode->ften_flent, &enode->ften_match,
		    curr);
		if (is_match) {
			mac_pkt_list_append_list(classed, to_class);
		}
		return;
	}

	while (curr != NULL) {
		mblk_t **to_curr = (prev != NULL) ? &prev->b_next :
		    &to_class->mpl_head;
		const bool is_match = mac_pkt_is_flow_match(enode->ften_flent,
		    &enode->ften_match, curr);
		if (is_match) {
			*to_curr = curr->b_next;
			curr->b_next = NULL;
			if (to_class->mpl_tail == curr) {
				to_class->mpl_tail = prev;
			}

			const size_t lsz = msgdsize(curr);

			to_class->mpl_count--;
			to_class->mpl_size -= lsz;

			mac_pkt_list_append_pkt(classed, curr, lsz);
		} else {
			to_curr = &curr->b_next;
			prev = curr;
		}
		curr = *to_curr;
	}
}

/*
 * Move all packets matching the flow at `enode` from the packet list to_class
 * into classed which can be admitted by the set of bandwidth controls on
 * enode's SRS.
 */
static uint32_t
mac_walk_flow_tree_match_bw(const flow_tree_enter_node_t *enode,
    mac_pkt_list_t *to_class, mac_pkt_list_t *classed, const bool single_flow,
    const bool is_rx, const flow_tree_baked_t *ft, const ssize_t depth,
    flow_tree_bw_refund_t *bwr, size_t *policed_bytes)
{
	mblk_t *curr = to_class->mpl_head;
	mblk_t *prev = NULL;
	uint32_t dropped_pkts = 0;

	mac_pkt_list_t drop_list = { 0 };
	mac_bw_ctl_t *flent_bw = is_rx ? &enode->ften_flent->fe_rx_bw :
	    &enode->ften_flent->fe_tx_bw;
	flow_tree_bw_refund_t *my_bw = &bwr[depth];

	/*
	 * We determine whether we're bandwidth limited here by making an
	 * optimistic read of mac_bw_state before taking the lock for real.
	 * Even when we have one or more bandwidth-controlled nodes, we expect
	 * that many nodes will *not* have any bw_ctl that we nede to check
	 * against (e.g., any nodes corresponding to DLS bypass).
	 *
	 * If bandwidth control doesn't appear to be enabled, we do not take the
	 * lock and continue on the assumption that the this flow is not
	 * limited.
	 *
	 * If it does appear to be enabled, we take the lock and check the
	 * enabled state again to read the true state. If it is disabled, we
	 * drop the lock and handle the packets as above. If it is enabled, we
	 * hold the lock for the duration of packet matching and determine
	 * whether there is space to enqueue each matched packet.
	 */
	const bool likely_ctld = (flent_bw->mac_bw_state & BW_ENABLED) != 0;
	if (likely_ctld) {
		mutex_enter(&flent_bw->mac_bw_lock);
	}

	const bool is_ctld = likely_ctld && mac_bw_ctl_is_enabled(flent_bw);

	if (is_ctld) {
		my_bw->ftbr_bw = flent_bw;
	} else if (likely_ctld) {
		mutex_exit(&flent_bw->mac_bw_lock);
	}

	IMPLY(is_ctld, MUTEX_HELD(&flent_bw->mac_bw_lock));

	const ssize_t queue_avail = mac_bw_ctl_enqueue_bound(flent_bw);

	if (single_flow && !is_ctld) {
		const bool is_match = mac_pkt_is_flow_match(enode->ften_flent,
		    &enode->ften_match, curr);
		if (is_match) {
			mac_pkt_list_append_list(classed, to_class);
		}
		goto class_done;
	}

	bool early_exit = false;
	bool flow_hit = false;
	while (curr != NULL && !early_exit) {
		mblk_t **to_curr = (prev != NULL) ? &prev->b_next :
		    &to_class->mpl_head;
		const bool is_match = flow_hit || mac_pkt_is_flow_match(
		    enode->ften_flent, &enode->ften_match,
		    curr);
		early_exit = single_flow && (!is_match);
		flow_hit = single_flow && is_match;
		if (is_match) {
			*to_curr = curr->b_next;
			curr->b_next = NULL;
			if (to_class->mpl_tail == curr) {
				to_class->mpl_tail = prev;
			}

			const size_t lsz = msgdsize(curr);
			const bool is_space = !is_ctld ||
			    ((classed->mpl_size + lsz) <= queue_avail) ||
			    (classed->mpl_count == 0 && queue_avail > 0);

			to_class->mpl_count--;
			to_class->mpl_size -= lsz;

			mac_pkt_list_append_pkt(is_space ? classed : &drop_list,
			    curr, lsz);
		} else {
			to_curr = &curr->b_next;
			prev = curr;
		}
		curr = *to_curr;
	}

class_done:
	if (is_ctld) {
		flent_bw->mac_bw_sz += classed->mpl_size;
		flent_bw->mac_bw_drop_bytes += drop_list.mpl_size;
		mutex_exit(&flent_bw->mac_bw_lock);

		/*
		 * Any packets dropped due to a nested b/w control should be
		 * refunded, if possible. Mark those up now, and perform the
		 * refunds at exit time.
		 */
		for (size_t i = 0; i < depth; i++) {
			flow_tree_bw_refund_t *rf = &bwr[i];
			if (rf->ftbr_bw == NULL) {
				continue;
			}
			rf->ftbr_size += drop_list.mpl_size;
		}

		if (!mac_pkt_list_is_empty(&drop_list)) {
			freemsgchain(drop_list.mpl_head);
			dropped_pkts += drop_list.mpl_count;
			if (policed_bytes != NULL) {
				*policed_bytes += drop_list.mpl_size;
			}
		}
	} else {
		ASSERT(mac_pkt_list_is_empty(&drop_list));
	}

	return (dropped_pkts);
}

/*
 * Place the packets in `deliver_from` onto the SRS if it has any enabled
 * bandwidth controls. This allows the worker to shape the rate of packet
 * egress for delivery.
 *
 * This contrasts non-Bw & non-delegate delivery, where packets are placed
 * onto the *soft rings* instead to reduce latency.
 */
static bool
mac_walk_flow_tree_deliver_bw(mac_soft_ring_set_t *send_to,
    mac_pkt_list_t *deliver_from, const bool is_rx, const uintptr_t hint)
{
	bool delivered = false;
	mutex_enter(&send_to->srs_lock);
	if (mac_srs_is_bw_controlled(send_to)) {
		ASSERT3U(send_to->srs_type & SRST_FORWARD, !=, 0);
		if (!is_rx && hint != 0) {
			mac_stash_chain_hints(deliver_from->mpl_head, hint);
		}
		MAC_SRS_ENQUEUE_CHAIN(send_to, deliver_from->mpl_head,
		    deliver_from->mpl_tail, deliver_from->mpl_count,
		    deliver_from->mpl_size);
		MAC_SRS_WORKER_WAKEUP(send_to);
		deliver_from->mpl_head = NULL;
		deliver_from->mpl_tail = NULL;
		deliver_from->mpl_count = 0;
		deliver_from->mpl_size = 0;
		delivered = true;
	}
	mutex_exit(&send_to->srs_lock);
	return (delivered);
}

/*
 * Walk the flowtree classifier to deliver a chain of packets which may be split
 * among one or more flows. This is a shared flowtree walker implementation for
 * Rx and Tx packet processing, with the expectation that inlining with constant
 * propagation will eliminate Tx/Rx/Bw logic as appropriate. Packet delivery
 * code should not call this function directly, but should use one of the
 * specialised `mac_*_srs_walk_flowtree*` functions.
 *
 * Returns the number of dropped packets.
 *
 * Packets are classified by walking a list of nodes unrolled by performing
 * a depth-first traversal on the flowtree. Each node in the flowtree creates
 * an entry and exit node in this unrolled (baked) formulation. We have a
 * preallocated packet list for each layer of the tree, to store ongoing
 * classification state.
 *
 * At each entry node, we match every packet belonging to our parent (or root)
 * against the current flow. All matched packets are split out into a separate
 * packet list for the current level of the subtree. Packets which do not match
 * remain in the parent node's packet list (and may be matched by a sibling
 * node of the current one). Each entry node contains the distance to its
 * corresponding exit node at the same depth -- if no packets are matched, we
 * skip to that node to avoid descending the tree further.
 *
 * At each exit node, we are left with the set of packets which we know belong
 * to a given flent -- we will pass these off to the SRS as required.
 *
 * We can determine whether a node is entry/exit based on the type of the
 * previous node, and how we are altering `depth`:
 *
 * - If the skip parameter of an entry node is 1, the next node in the list is
 *   its exit node. Else, it is an entry node at `++depth`.
 *
 * - If we are at an exit node, then `ftex_ascend` implies the next node is
 *   the exit node for our parent (`--depth`). Else, it is the entry node for
 *   our sibling.
 *
 * Tx and Rx differ, in that Tx will never deliver packets to a node/SRS
 * *unless* that node is bandwidth-limited. The main value of the recursive
 * classification for non-BW-limited flows is in pkt/byte stat accumulation.
 *
 * Bandwidth control lock ordering and granularity differs from
 * mac_rx_srs_drain_bw_inner() and mac_srs_pick_chain(). An SRS's bandwidth list
 * is initialised by mac_flow_tree_new_srs(), and is organised from the leaf to
 * the root of the flow tree. To classify packets we walk the tree from root to
 * leaf, and so we apply and lock *one* bandwidth limit at a time to avoid
 * deadlocking due to a lock ordering violation. The reason we do this rather
 * than performing a mac_srs_bw_lock() at each node is that this prevents child
 * flows from being given preferential treatment with respect to bandwidth
 * policing. Say we have flows which all impose bandwidth limits organised like:
 *
 * A
 * ^
 * |
 * B <--(sibling)-- C
 *
 * I.e., B is subject to limits [B, A] and C is subject to [C, A]. If we lock
 * the BW list on delivery of a complete owned chain, then flow B can easily
 * take all remaining space in A before processing C, and before delivery of any
 * packets to be handled by A itself. Working layer-by-layer for policing
 * instead takes as many bytes in A as can be admitted by policing (ideally a
 * healthy packet mixture), and then we admit chains in B and/or C from there.
 */
static inline __ALWAYS_INLINE uint32_t
mac_walk_flowtree_inner(mac_soft_ring_set_t *mac_srs, flow_tree_pkt_set_t *pkts,
    const bool is_rx, const bool is_bw, const uintptr_t hint,
    size_t *policed_bytes)
{
	const flow_tree_baked_t *ft = &mac_srs->srs_flowtree;
	ASSERT3U(ft->ftb_len, >, 0);
	ASSERT3U(ft->ftb_depth, >, 0);
	ASSERT3P(ft->ftb_subtree, !=, NULL);

	/*
	 * In the Tx case, we do not have exclusive use of the SRS, so we must
	 * acquire a list of flow_tree_pkt_set_t from a preallocated set.
	 */
	flow_tree_pcpu_scratch_t *pcpu;
	const flow_tree_scratch_t *sc;
	ASSERT3B(is_rx, ==, !ft->ftb_is_pcpu);
	if (is_rx) {
		sc = &ft->ftb_scratch;
	} else {
		ASSERT3P(ft->ftb_pcpu, !=, NULL);
		/*
		 * mac_tx_percpu_cnt contains a mask rather than the true count.
		 */
		pcpu = &ft->ftb_pcpu[CPU->cpu_seqid & mac_tx_percpu_cnt];
		sc = &pcpu->ftp_data.ftp_scratch;
		mutex_enter(&pcpu->ftp_data.ftp_lock);
	}

	flow_tree_pkt_set_t *chainset = sc->fts_chains;
	flow_tree_bw_refund_t *bw_refund = sc->fts_bw_refund;

	ASSERT3P(chainset, !=, NULL);
	ASSERT3P(bw_refund, !=, NULL);

	/*
	 * The transmit path allows for a chain of packets to be assigned an
	 * optional 'hint' value for fanout purposes. When specified, this
	 * implies that all packets were sent in one batch as part of the same
	 * flow.
	 *
	 * The Rx pathway might be able to offer this in, e.g., loopback paths.
	 * There we have a reasonable pathway to specify both the fanout
	 * hash *and* a guarantee from the sender that all packets do belong
	 * together. Generally all of this logic should work with Rx if it
	 * can make this determination.
	 */
	const bool single_flow = hint != 0;
	// IMPLY(single_flow, !is_rx);

	//
	// COUNTER OF UNHANDLED PACKETS
	// THIS WILL NOT DECREMENT IF PACKETS ARE DROPPED FOR BW PURPOSES
	// THIS ENSURES THAT WE ALWAYS HANDLE REFUNDS EVEN IF THAT COSTS MORE
	//
	uint32_t pkts_left = pkts->ftp_avail.mpl_count;
	uint32_t dropped_pkts = 0;
	ssize_t depth = 0;
	bool is_enter = true;
	const flow_tree_baked_node_t *node = ft->ftb_subtree;
	const flow_tree_baked_node_t *const done = node +
	    (ft->ftb_len << 1) - 1;

	if (policed_bytes != NULL) {
		*policed_bytes = 0;
	}

	while (node <= done) {
		ASSERT3S(depth, <, ft->ftb_depth);
		ASSERT3S(depth, >=, 0);
		flow_tree_pkt_set_t *my_pkts = &chainset[depth];
		flow_tree_pkt_set_t *par_pkts = (depth > 0) ?
		    &chainset[depth-1] : pkts;

		if (is_enter) {
			const flow_tree_enter_node_t *enode = &node->enter;
			mac_pkt_list_t *to_class = &par_pkts->ftp_avail;
			mac_pkt_list_t *classed = &my_pkts->ftp_avail;

			if (is_bw) {
				dropped_pkts += mac_walk_flow_tree_match_bw(
				    enode, to_class, classed, single_flow,
				    is_rx, ft, depth, bw_refund, policed_bytes);
			} else {
				mac_walk_flow_tree_match(enode, to_class,
				    classed, single_flow);
			}

			/* (head == NULL) <=> (tail == NULL) for both layers */
			ASSERT3B(to_class->mpl_head == NULL, ==,
			    to_class->mpl_tail == NULL);
			ASSERT3B(to_class->mpl_head == NULL, ==,
			    to_class->mpl_count == 0);
			ASSERT3B(classed->mpl_head == NULL, ==,
			    classed->mpl_tail == NULL);
			ASSERT3B(classed->mpl_head == NULL, ==,
			    classed->mpl_count == 0);

			if (mac_pkt_list_is_empty(classed)) {
				/*
				 * No packets were taken, thus do not call
				 * children or attempt to deliver to this flent.
				 * Skip to the corresponding exit node.
				 */
				node += enode->ften_skip;
				const flow_tree_exit_node_t *xnode =
				    &node->exit;
				if (xnode->ftex_ascend) {
					depth--;
					is_enter = false;
				}

				ASSERT(mac_pkt_list_is_empty(
				    &my_pkts->ftp_deleg));

				node++;
				continue;
			}

			if (enode->ften_skip != 1) {
				depth++;
			} else {
				is_enter = false;
			}
		} else {
			const flow_tree_exit_node_t *xnode = &node->exit;

			const bool have_avail =
			    !mac_pkt_list_is_empty(&my_pkts->ftp_avail);
			const bool have_deli =
			    !mac_pkt_list_is_empty(&my_pkts->ftp_deleg);
			const bool is_ctld = is_bw &&
			    bw_refund[depth].ftbr_bw != NULL;

			/*
			 * Any stats for exact matches come from the
			 * _available_ packet list. These packets were not in
			 * turn matched by any subflow.
			 */
			const uint64_t matched_pkts =
			    my_pkts->ftp_avail.mpl_count;
			const uint64_t matched_bytes =
			    my_pkts->ftp_avail.mpl_size;

			/*
			 * This list recombination here should *not* reorder
			 * packets within a flow, given that flows will be moved
			 * around together. Flows may be reordered wrt. one
			 * another, however.
			 */
			mac_pkt_list_t *deliver_from = (have_deli) ?
			    &my_pkts->ftp_deleg : &my_pkts->ftp_avail;
			if (have_deli && have_avail) {
				mac_pkt_list_append_list(&my_pkts->ftp_deleg,
				    &my_pkts->ftp_avail);
			}

			switch (xnode->ftex_do) {
			case MFA_TYPE_DELEGATE:
			case MFA_TYPE_DELIVER: {
				mac_soft_ring_set_t *send_to =
				    xnode->arg.ftex_srs;
				const bool handle = is_rx &&
				    xnode->ftex_do == MFA_TYPE_DELIVER;
				if (matched_pkts != 0) {
					atomic_add_64(&send_to->srs_match_pkts,
					    matched_pkts);
					atomic_add_64(&send_to->srs_match_bytes,
					    matched_bytes);
				}

				pkts_left -= matched_pkts;

				/*
				 * If we're in a bandwidth-checking case,
				 * `is_ctld` does not suffice here, since it
				 * only covers _this SRS's flent's BW_. Check
				 * whether the SRS has any limits from its
				 * ancestors.
				 */
				if (is_bw &&
				    (mac_pkt_list_is_empty(deliver_from) ||
				    mac_walk_flow_tree_deliver_bw(send_to,
				    deliver_from, is_rx, hint))) {
					break;
				}

				if (handle) {
					mac_rx_srs_deliver(send_to,
					    deliver_from);
				} else {
					mac_pkt_list_append_list(
					    &par_pkts->ftp_deleg, deliver_from);
				}
				break;
			}
			case MFA_TYPE_DROP: {
				flow_entry_t *stat_into = xnode->arg.ftex_flent;
				if (is_rx) {
					atomic_add_64(
					    &stat_into->fe_match_pkts_in,
					    matched_pkts);
					atomic_add_64(
					    &stat_into->fe_match_bytes_in,
					    matched_bytes);
					atomic_add_64(
					    &stat_into->fe_act_pkts_in,
					    deliver_from->mpl_count);
					atomic_add_64(
					    &stat_into->fe_act_bytes_in,
					    deliver_from->mpl_size);
				} else {
					atomic_add_64(
					    &stat_into->fe_match_pkts_out,
					    matched_pkts);
					atomic_add_64(
					    &stat_into->fe_match_bytes_out,
					    matched_bytes);
					atomic_add_64(
					    &stat_into->fe_act_pkts_out,
					    deliver_from->mpl_count);
					atomic_add_64(
					    &stat_into->fe_act_bytes_out,
					    deliver_from->mpl_size);
				}

				freemsgchain(deliver_from->mpl_head);

				/*
				 * Intentionally dropped packets need to be
				 * removed from prior BW limits' queue occupancy
				 */
				if (is_bw) {
					for (size_t i = 0; i < depth; i++) {
						flow_tree_bw_refund_t *rf =
						    &bw_refund[i];
						if (rf->ftbr_bw == NULL) {
							continue;
						}
						rf->ftbr_size +=
						    deliver_from->mpl_size;
					}
				}

				dropped_pkts += deliver_from->mpl_count;
				deliver_from->mpl_head = NULL;
				deliver_from->mpl_tail = NULL;
				deliver_from->mpl_count = 0;
				deliver_from->mpl_size = 0;

				pkts_left -= matched_pkts;
				break;
			}
			}
			ASSERT(mac_pkt_list_is_empty(&my_pkts->ftp_avail));
			ASSERT(mac_pkt_list_is_empty(&my_pkts->ftp_deleg));

			/* Process any outstanding refunds */
			if (is_ctld) {
				flow_tree_bw_refund_t *my_bw =
				    &bw_refund[depth];
				mac_bw_ctl_do_refund(my_bw);
				bzero(my_bw, sizeof (*my_bw));
			}

			/*
			 * Exit from the whole tree if we finish early.
			 */
			if (pkts_left == 0)
				goto done;

			if (xnode->ftex_ascend) {
				depth--;
			} else {
				is_enter = true;
			}
		}
		node++;
	}
	ASSERT3S(depth, ==, -1);

done:
	if (!is_rx) {
		ASSERT(pcpu != NULL);
		mutex_exit(&pcpu->ftp_data.ftp_lock);
	}

	return (dropped_pkts);
}

static uint32_t
mac_rx_srs_walk_flowtree(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts)
{
	return (mac_walk_flowtree_inner(mac_srs, pkts, true, false, 0, NULL));
}

static uint32_t
mac_rx_srs_walk_flowtree_sf(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts)
{
	return (mac_walk_flowtree_inner(mac_srs, pkts, true, false, 1, NULL));
}

static uint32_t
mac_rx_srs_walk_flowtree_bw(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts, size_t *policed_bytes)
{
	return (mac_walk_flowtree_inner(mac_srs, pkts, true, true, 0,
	    policed_bytes));
}

static uint32_t
mac_rx_srs_walk_flowtree_bw_sf(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts, size_t *policed_bytes)
{
	return (mac_walk_flowtree_inner(mac_srs, pkts, true, true, 1,
	    policed_bytes));
}

void
mac_tx_srs_walk_flowtree_bw(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts, const uintptr_t hint)
{
	(void) mac_walk_flowtree_inner(mac_srs, pkts, false, true, hint, NULL);
}

void
mac_tx_srs_walk_flowtree_stat(mac_soft_ring_set_t *mac_srs,
    flow_tree_pkt_set_t *pkts, const uintptr_t hint)
{
	(void) mac_walk_flowtree_inner(mac_srs, pkts, false, false, hint, NULL);
}

/*
 * Rechecks any packets to ensure that they match the classifier(s) at
 * `mac_srs`, moving them to `ftp_deleg` if they fail classification so that
 * they are not seen by the flowtree.
 */
static void
mac_rx_srs_swcheck(mac_soft_ring_set_t *mac_srs, flow_tree_pkt_set_t *pktset,
    const bool single_flow)
{
	flow_entry_t *flent = mac_srs->srs_flent;
	mac_pkt_list_t *from = &pktset->ftp_avail;
	mac_pkt_list_t *to = &pktset->ftp_deleg;
	mblk_t *curr = from->mpl_head;
	mblk_t *prev = NULL;
	while (curr != NULL) {
		mblk_t **to_curr = (prev != NULL) ?
		    &prev->b_next : &from->mpl_head;
		const bool is_match = mac_pkt_is_flow_match(flent,
		    &flent->fe_ft_match, curr);

		if (single_flow) {
			if (!is_match) {
				mac_pkt_list_append_list(to, from);
			}
			return;
		}

		if (!is_match) {
			*to_curr = curr->b_next;
			curr->b_next = NULL;
			if (from->mpl_tail == curr) {
				from->mpl_tail = prev;
			}
			from->mpl_count--;
			mac_pkt_list_append(to, curr);
		} else {
			to_curr = &curr->b_next;
			prev = curr;
		}
		curr = *to_curr;
	}
}

/*
 * mac_rx_srs_drain
 *
 * The SRS drain routine. Gets to run to clear the queue. Any thread
 * (worker, interrupt, poll) can call this based on processing model.
 * The first thing we do is disable interrupts if possible and then
 * drain the queue. we also try to poll the underlying hardware if
 * there is a dedicated hardware Rx ring assigned to this SRS.
 *
 * This function is shared as the core of several SRS drain routined. There is
 * an equivalent shared drain routine in bandwidth control mode,
 * mac_rx_srs_drain_bw_inner(). There is some code duplication between the two
 * routines but they are highly performance sensitive and are easier to
 * read/debug if they stay separate. Any code changes here might also apply to
 * mac_rx_srs_drain_bw_inner as well.
 *
 * This function can only be called on valid entry SRSes from the
 * datapath (e.g., SRST_COMPLETE).
 */
static inline __ALWAYS_INLINE void
mac_rx_srs_drain_inner(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type, const bool has_subtree,
    const bool subtree_has_bw)
{
	mblk_t			*in_chain = NULL;
	timeout_id_t		tid;
	mac_client_impl_t	*mcip = mac_srs->srs_mcip;
	mac_srs_rx_t		*srs_rx = &mac_srs->srs_rx;

	ASSERT(MUTEX_HELD(&mac_srs->srs_lock));
	ASSERT(!mac_srs_is_bw_controlled(mac_srs));

	if ((mac_srs->srs_state & SRS_PAUSE) != 0 ||
	    mac_srs->srs_first == NULL) {
		goto out;
	}

	if (!mac_srs_is_latency_opt(mac_srs) &&
	    srs_rx->sr_poll_pkt_cnt <= srs_rx->sr_lowat) {
		/*
		 * In the normal case, the SRS worker thread does no
		 * work and we wait for a backlog to build up before
		 * we switch into polling mode. In case we are
		 * optimizing for throughput, we use the worker thread
		 * as well. The goal is to let worker thread process
		 * the queue and poll thread to feed packets into
		 * the queue. As such, we should signal the poll
		 * thread to try and get more packets.
		 *
		 * We could have pulled this check in the POLL_RING
		 * macro itself but keeping it explicit here makes
		 * the architecture more human understandable.
		 */
		MAC_SRS_POLL_RING(mac_srs);
	}

	flow_tree_pkt_set_t pktset = { 0 };
again:
	ASSERT3P(mac_srs->srs_first, !=, NULL);
	ASSERT3P(mac_srs->srs_last, !=, NULL);
	in_chain = mac_srs->srs_first;
	const uint32_t initial_count = mac_srs->srs_count;
	mac_srs->srs_first = NULL;
	mac_srs->srs_last = NULL;
	mac_srs->srs_count = 0;
	mac_srs->srs_size = 0;

	if ((tid = mac_srs->srs_tid) != NULL) {
		mac_srs->srs_tid = NULL;
	}

	mac_srs->srs_state |= (SRS_PROC|proc_type);

	/*
	 * Assert that we're being called on a valid entrypoint.
	 * Broadcast and multicast flows cannot have an MCIP, but they should
	 * be served by the lowest level flow table in mac_rx_flow ->
	 * mac_bcast_send (via fe_cb_fn).
	 */
	ASSERT3P(mac_srs->srs_mcip, !=, NULL);
	ASSERT3S(mac_srs->srs_soft_ring_count, >, 0);

	/*
	 * Generally, we'd expect when promiscuous mode is enabled that any
	 * extra frames would land on the default group, with all of the
	 * broadcast and multicast traffic. The confounding case is L2 flows on
	 * NICs which expose a single group, and thus that traffic can land on a
	 * unicast flow ring -- the group is shared between all clients for such
	 * hardware.
	 *
	 * In this case, we need to manually check the L2 match, and divert any
	 * unicast packets which fail this check straight to DLS (no flow
	 * tree, which is predicated on an L2 match).
	 */
	const bool is_promisc_on = mcip->mci_promisc_list != NULL;
	const bool needs_sw_check = has_subtree &&
	    is_promisc_on &&
	    srs_rx->sr_ring != NULL &&
	    srs_rx->sr_ring->mr_classify_type == MAC_HW_CLASSIFIER &&
	    (mac_srs->srs_type & (SRST_LINK | SRST_DEFAULT_GRP)) ==
	    (SRST_LINK | SRST_DEFAULT_GRP);

	mutex_exit(&mac_srs->srs_lock);

	ASSERT(mac_pkt_list_is_empty(&pktset.ftp_avail));
	ASSERT(mac_pkt_list_is_empty(&pktset.ftp_deleg));

	if (is_promisc_on) {
		mac_promisc_client_dispatch(mcip, in_chain);
	}
	if (MAC_PROTECT_ENABLED(mcip, MPT_IPNOSPOOF)) {
		mac_protect_intercept_dynamic(mcip, in_chain);
	}

	const bool single_flow = mac_standardise_pkts(mcip, &pktset.ftp_avail,
	    in_chain);
	uint32_t dropped_pkts = initial_count - pktset.ftp_avail.mpl_count;

	if (tid != NULL) {
		(void) untimeout(tid);
		tid = NULL;
	}

	if (needs_sw_check) {
		mac_rx_srs_swcheck(mac_srs, &pktset, single_flow);
	}

	/*
	 * Generally we *should* have a subtree here, due to DLS bypass.
	 * Clients like viona (and some vnic/etherstub/... topologies) will
	 * create effectively L2-only clients.
	 */
	if (has_subtree && !mac_pkt_list_is_empty(&pktset.ftp_avail)) {
		ASSERT3P(mac_srs->srs_flowtree.ftb_subtree, !=, NULL);
		if (!subtree_has_bw) {
			if (single_flow) {
				dropped_pkts += mac_rx_srs_walk_flowtree_sf(
				    mac_srs, &pktset);
			} else {
				dropped_pkts += mac_rx_srs_walk_flowtree(
				    mac_srs, &pktset);
			}
		} else {
			size_t policed_bytes = 0;
			if (single_flow) {
				dropped_pkts += mac_rx_srs_walk_flowtree_bw_sf(
				    mac_srs, &pktset, &policed_bytes);
			} else {
				dropped_pkts += mac_rx_srs_walk_flowtree_bw(
				    mac_srs, &pktset, &policed_bytes);
			}
		}
	}

	if (!has_subtree || !mac_pkt_list_is_empty(&pktset.ftp_avail)) {
		atomic_add_64(&mac_srs->srs_match_pkts,
		    pktset.ftp_avail.mpl_count);
		atomic_add_64(&mac_srs->srs_match_bytes,
		    pktset.ftp_avail.mpl_size);
	}

	if (has_subtree) {
		/* Combine any unpicked packets with those delegated. */
		mac_pkt_list_append_list(&pktset.ftp_avail, &pktset.ftp_deleg);
	}

	/* Everything leftover is for delivery to *THIS* SRS. */
	mac_rx_srs_deliver(mac_srs, &pktset.ftp_avail);

	if (dropped_pkts != 0) {
		mac_update_srs_count(mac_srs, dropped_pkts);
	}

	mutex_enter(&mac_srs->srs_lock);
	if ((mac_srs->srs_state & SRS_PAUSE) == 0 &&
	    mac_srs->srs_first != NULL) {
		/*
		 * More packets arrived while we were clearing the
		 * SRS. This can be possible because of one of
		 * three conditions below:
		 * 1) The driver is using multiple worker threads
		 *    to send the packets to us.
		 * 2) The driver has a race in switching
		 *    between interrupt and polling mode or
		 * 3) Packets are arriving in this SRS via the
		 *    S/W classification as well.
		 *
		 * We should switch to polling mode and see if we
		 * need to send the poll thread down. Also, signal
		 * the worker thread to process whats just arrived.
		 */
		MAC_SRS_POLLING_ON(mac_srs);
		if (srs_rx->sr_poll_pkt_cnt <= srs_rx->sr_lowat) {
			srs_rx->sr_drain_poll_sig++;
			MAC_SRS_POLL_RING(mac_srs);
		}

		/*
		 * If we didn't signal the poll thread, we need
		 * to deal with the pending packets ourselves.
		 */
		if (proc_type == SRS_WORKER) {
			srs_rx->sr_drain_again++;
			goto again;
		} else {
			srs_rx->sr_drain_worker_sig++;
			cv_signal(&mac_srs->srs_async);
		}
	}

out:
	if (mac_srs->srs_state & SRS_GET_PKTS) {
		/*
		 * Poll thread is already running. Leave the
		 * SRS_PROC set and hand over the control to
		 * poll thread.
		 */
		mac_srs->srs_state &= ~proc_type;
		srs_rx->sr_drain_poll_running++;
		return;
	}

	/*
	 * Even if there are no packets queued in SRS, we
	 * need to make sure that the shared counter is
	 * clear and any associated softrings have cleared
	 * all the backlog. Otherwise, leave the interface
	 * in polling mode and the poll thread will get
	 * signalled once the count goes down to zero.
	 *
	 * If someone is already draining the queue (SRS_PROC is
	 * set) when the srs_poll_pkt_cnt goes down to zero,
	 * then it means that drain is already running and we
	 * will turn off polling at that time if there is
	 * no backlog.
	 *
	 * As long as there are packets queued either
	 * in soft ring set or its soft rings, we will leave
	 * the interface in polling mode (even if the drain
	 * was done being the interrupt thread). We signal
	 * the poll thread as well if we have dipped below
	 * low water mark.
	 *
	 * NOTE: We can't use the MAC_SRS_POLLING_ON macro
	 * since that turn polling on only for worker thread.
	 * Its not worth turning polling on for interrupt
	 * thread (since NIC will not issue another interrupt)
	 * unless a backlog builds up.
	 */
	if ((srs_rx->sr_poll_pkt_cnt > 0) &&
	    (mac_srs->srs_state & SRS_POLLING_CAPAB)) {
		mac_srs->srs_state &= ~(SRS_PROC|proc_type);
		srs_rx->sr_drain_keep_polling++;
		MAC_SRS_POLLING_ON(mac_srs);
		if (srs_rx->sr_poll_pkt_cnt <= srs_rx->sr_lowat) {
			MAC_SRS_POLL_RING(mac_srs);
		}
		return;
	}

	/* Nothing else to do. Get out of poll mode */
	MAC_SRS_POLLING_OFF(mac_srs);
	mac_srs->srs_state &= ~(SRS_PROC|proc_type);
	srs_rx->sr_drain_finish_intr++;
}

void
mac_rx_srs_drain(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_inner(mac_srs, proc_type, false, false);
}

void
mac_rx_srs_drain_subtree(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_inner(mac_srs, proc_type, true, false);
}

void
mac_rx_srs_drain_subtree_bw(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_inner(mac_srs, proc_type, true, true);
}

/*
 * mac_rx_srs_drain_bw
 *
 * The SRS BW drain routine. Gets to run to clear the queue. Any thread
 * (worker, interrupt, poll) can call this based on processing model.
 * The first thing we do is disable interrupts if possible and then
 * drain the queue. we also try to poll the underlying hardware if
 * there is a dedicated hardware Rx ring assigned to this SRS.
 *
 * There is a equivalent drain routine in non bandwidth control mode
 * mac_rx_srs_drain. There is some code duplication between the two
 * routines but they are highly performance sensitive and are easier
 * to read/debug if they stay separate. Any code changes here might
 * also apply to mac_rx_srs_drain as well.
 */
static inline __ALWAYS_INLINE void
mac_rx_srs_drain_bw_inner(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type, const bool has_subtree,
    const bool subtree_has_bw)
{
	mblk_t			*head;
	mblk_t			*tail;
	timeout_id_t		tid;
	mac_client_impl_t	*mcip = mac_srs->srs_mcip;
	mac_srs_rx_t		*srs_rx = &mac_srs->srs_rx;

	ASSERT(MUTEX_HELD(&mac_srs->srs_lock));
	ASSERT(mac_srs_is_bw_controlled(mac_srs));

	flow_tree_pkt_set_t pktset = { 0 };
again:
	/* Check if we are doing B/W control */
	mac_srs_bw_lock(mac_srs);
	if ((mac_srs->srs_state & SRS_PAUSE) != 0 ||
	    !mac_srs_bw_try_refresh(mac_srs)) {
		mac_srs_bw_unlock(mac_srs);
		goto done;
	}

	size_t sz = 0;
	uint32_t cnt = 0;
	if ((head = mac_srs_pick_chain(mac_srs, &tail, &sz, &cnt)) == NULL) {
		/*
		 * We couldn't pick up a single packet, which implies either:
		 *  - none of the active BW controls currently has room -- even
		 *    one byte free will allow us to admit one packet and take a
		 *    loan on a later refresh occurring.
		 *  - we had packets enqueued, and then one or more BW controls
		 *    was reconfigured to zero.
		 *  Check for the latter case -- if this is detected, drop the
		 *  chain and return to interrupt mode.
		 */
		if (mac_srs_any_bw_zeroed(mac_srs)) {
			srs_rx->sr_stat.mrs_sdrops += mac_srs->srs_count;
			mac_srs_bw_dequeue(mac_srs, mac_srs->srs_size);
			for (size_t i = 0; i < mac_srs->srs_bw_len; i++) {
				mac_bw_ctl_t *bw = mac_srs->srs_bw[i];
				bw->mac_bw_used = 0;
			}
			mac_srs_bw_stat_dropped(mac_srs, mac_srs->srs_size);
			mac_srs_bw_unlock(mac_srs);

			mac_drop_chain(mac_srs->srs_first,
			    "dequeue no bandwidth");

			mac_srs->srs_first = NULL;
			mac_srs->srs_last = NULL;
			mac_srs->srs_count = 0;
			mac_srs->srs_size = 0;
			goto leave_poll;
		}
		mac_srs_bw_unlock(mac_srs);
		goto done;
	}
	mac_srs_bw_unlock(mac_srs);

	ASSERT3P(head, !=, NULL);
	ASSERT3P(tail, !=, NULL);

	if ((tid = mac_srs->srs_tid) != NULL) {
		mac_srs->srs_tid = NULL;
	}

	mac_srs->srs_state |= (SRS_PROC|proc_type);
	MAC_SRS_WORKER_POLLING_ON(mac_srs);

	/*
	 * Assert that we're being called on a valid entrypoint.
	 * Broadcast and multicast flows cannot have an MCIP, but they should
	 * be served by the lowest level flow table in mac_rx_flow ->
	 * mac_bcast_send (via fe_cb_fn).
	 */
	ASSERT3P(mac_srs->srs_mcip, !=, NULL);
	ASSERT3S(mac_srs->srs_soft_ring_count, >, 0);

	/*
	 * Generally, we'd expect when promiscuous mode is enabled that any
	 * extra frames would land on the default group, with all of the
	 * broadcast and multicast traffic. The confounding case is L2 flows on
	 * NICs which expose a single group, and thus that traffic can land on a
	 * unicast flow ring -- the group is shared between all clients for such
	 * hardware.
	 *
	 * In this case, we need to manually check the L2 match, and divert any
	 * unicast packets which fail this check straight to DLS (no flow
	 * tree, which is predicated on an L2 match).
	 */
	const bool is_promisc_on = mcip->mci_promisc_list != NULL;
	const bool needs_sw_check = has_subtree &&
	    is_promisc_on &&
	    srs_rx->sr_ring != NULL &&
	    srs_rx->sr_ring->mr_classify_type == MAC_HW_CLASSIFIER &&
	    (mac_srs->srs_type & (SRST_LINK | SRST_DEFAULT_GRP)) ==
	    (SRST_LINK | SRST_DEFAULT_GRP);

	mutex_exit(&mac_srs->srs_lock);

	ASSERT(mac_pkt_list_is_empty(&pktset.ftp_avail));
	ASSERT(mac_pkt_list_is_empty(&pktset.ftp_deleg));

	if (is_promisc_on) {
		mac_promisc_client_dispatch(mcip, head);
	}
	if (MAC_PROTECT_ENABLED(mcip, MPT_IPNOSPOOF)) {
		mac_protect_intercept_dynamic(mcip, head);
	}

	const bool single_flow = mac_standardise_pkts(mcip, &pktset.ftp_avail,
	    head);
	uint32_t dropped_pkts = cnt - pktset.ftp_avail.mpl_count;

	if (tid != NULL) {
		(void) untimeout(tid);
		tid = NULL;
	}

	if (needs_sw_check) {
		mac_rx_srs_swcheck(mac_srs, &pktset, single_flow);
	}

	/*
	 * Generally we *should* have a subtree here, due to DLS bypass.
	 * Clients like viona (and some vnic/etherstub/... topologies) will
	 * create effectively L2-only clients.
	 */
	size_t policed_bytes = 0;
	if (has_subtree) {
		ASSERT3P(mac_srs->srs_flowtree.ftb_subtree, !=, NULL);
		if (!subtree_has_bw) {
			if (single_flow) {
				dropped_pkts += mac_rx_srs_walk_flowtree_sf(
				    mac_srs, &pktset);
			} else {
				dropped_pkts += mac_rx_srs_walk_flowtree(
				    mac_srs, &pktset);
			}
		} else {
			if (single_flow) {
				dropped_pkts += mac_rx_srs_walk_flowtree_bw_sf(
				    mac_srs, &pktset, &policed_bytes);
			} else {
				dropped_pkts += mac_rx_srs_walk_flowtree_bw(
				    mac_srs, &pktset, &policed_bytes);
			}
		}
	}

	if (!has_subtree || !mac_pkt_list_is_empty(&pktset.ftp_avail)) {
		atomic_add_64(&mac_srs->srs_match_pkts,
		    pktset.ftp_avail.mpl_count);
		atomic_add_64(&mac_srs->srs_match_bytes,
		    pktset.ftp_avail.mpl_size);
	}

	if (has_subtree) {
		/* Combine any unpicked packets with those delegated. */
		mac_pkt_list_append_list(&pktset.ftp_avail, &pktset.ftp_deleg);
	}

	/* Everything leftover is for delivery to *THIS* SRS. */
	mac_rx_srs_deliver(mac_srs, &pktset.ftp_avail);

	if (dropped_pkts != 0) {
		mac_update_srs_count(mac_srs, dropped_pkts);
		mac_srs_bw_lock(mac_srs);
		mac_srs_bw_refund_tx(mac_srs, policed_bytes);
		mac_srs_bw_unlock(mac_srs);
	}

	mutex_enter(&mac_srs->srs_lock);

	/*
	 * Send the poll thread to pick up any packets arrived
	 * so far. This also serves as the last check in case
	 * nothing else is queued in the SRS. The poll thread
	 * is signalled only in the case the drain was done
	 * by the worker thread and SRS_WORKER is set. The
	 * worker thread can run in parallel as long as the
	 * SRS_WORKER flag is set. We we have nothing else to
	 * process, we can exit while leaving SRS_PROC set
	 * which gives the poll thread control to process and
	 * cleanup once it returns from the NIC.
	 *
	 * If we have nothing else to process, we need to
	 * ensure that we keep holding the srs_lock till
	 * all the checks below are done and control is
	 * handed to the poll thread if it was running.
	 */
	mac_srs_bw_lock(mac_srs);
	if (!mac_srs_any_bw_enforced(mac_srs)) {
		if (mac_srs->srs_first != NULL) {
			if (proc_type == SRS_WORKER) {
				mac_srs_bw_unlock(mac_srs);
				if (srs_rx->sr_poll_pkt_cnt <=
				    srs_rx->sr_lowat) {
					MAC_SRS_POLL_RING(mac_srs);
				}
				goto again;
			} else {
				cv_signal(&mac_srs->srs_async);
			}
		}
	}
	mac_srs_bw_unlock(mac_srs);

done:

	if (mac_srs->srs_state & SRS_GET_PKTS) {
		/*
		 * Poll thread is already running. Leave the
		 * SRS_PROC set and hand over the control to
		 * poll thread.
		 */
		mac_srs->srs_state &= ~proc_type;
		srs_rx->sr_drain_poll_running++;
		return;
	}

	/*
	 * If we can't process packets because we have exceeded
	 * B/W limit for this tick, just set the timeout
	 * and leave.
	 *
	 * Even if there are no packets queued in SRS, we
	 * need to make sure that the shared counter is
	 * clear and any associated softrings have cleared
	 * all the backlog. Otherwise, leave the interface
	 * in polling mode and the poll thread will get
	 * signalled once the count goes down to zero.
	 *
	 * If someone is already draining the queue (SRS_PROC is
	 * set) when the srs_poll_pkt_cnt goes down to zero,
	 * then it means that drain is already running and we
	 * will turn off polling at that time if there is
	 * no backlog. As long as there are packets queued either
	 * in the soft ring set or its soft rings, we will leave
	 * the interface in polling mode.
	 */
	mac_srs_bw_lock(mac_srs);
	if ((mac_srs->srs_state & SRS_POLLING_CAPAB) != 0 &&
	    (mac_srs_any_bw_enforced(mac_srs) ||
	    (srs_rx->sr_poll_pkt_cnt > 0))) {
		MAC_SRS_POLLING_ON(mac_srs);
		mac_srs->srs_state &= ~(SRS_PROC|proc_type);
		if ((mac_srs->srs_first != NULL) &&
		    (mac_srs->srs_tid == NULL)) {
			mac_srs->srs_tid = timeout(mac_srs_fire, mac_srs, 1);
		}
		mac_srs_bw_unlock(mac_srs);
		return;
	}
	mac_srs_bw_unlock(mac_srs);

leave_poll:

	/* Nothing else to do. Get out of poll mode */
	MAC_SRS_POLLING_OFF(mac_srs);
	mac_srs->srs_state &= ~(SRS_PROC|proc_type);
}

void
mac_rx_srs_drain_bw(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_bw_inner(mac_srs, proc_type, false, false);
}

void
mac_rx_srs_drain_bw_subtree(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_bw_inner(mac_srs, proc_type, true, false);
}

void
mac_rx_srs_drain_bw_subtree_bw(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mac_rx_srs_drain_bw_inner(mac_srs, proc_type, true, true);
}

/*
 * mac_srs_worker
 *
 * The SRS worker routine. Drains the queue when no one else is
 * processing it.
 */
void
mac_srs_worker(mac_soft_ring_set_t *mac_srs)
{
	kmutex_t		*lock = &mac_srs->srs_lock;
	kcondvar_t		*async = &mac_srs->srs_async;
	callb_cpr_t		cprinfo;

	CALLB_CPR_INIT(&cprinfo, lock, callb_generic_cpr, "srs_worker");
	mutex_enter(lock);

	const bool is_tx = mac_srs_is_tx(mac_srs);

start:
	for (;;) {
		bool bw_ctl_flag = false;
		if (mac_srs_is_bw_controlled(mac_srs)) {
			mac_srs_bw_lock(mac_srs);
			bw_ctl_flag = !mac_srs_bw_try_refresh(mac_srs);
			mac_srs_bw_unlock(mac_srs);
		}
		/*
		 * The BW_ENFORCED flag may change since we have dropped
		 * the mac_bw_lock. However the drain function can handle both
		 * a drainable SRS or a bandwidth controlled SRS, and the
		 * effect of scheduling a timeout is to wakeup the worker
		 * thread which in turn will call the drain function. Since
		 * we release the srs_lock atomically only in the cv_wait there
		 * isn't a fear of waiting forever.
		 */
		while (((mac_srs->srs_state & SRS_PROC) ||
		    (mac_srs->srs_first == NULL) || bw_ctl_flag ||
		    (mac_srs->srs_state & SRS_TX_BLOCKED)) &&
		    !(mac_srs->srs_state & SRS_PAUSE)) {
			/*
			 * If we have packets queued and we are here
			 * because B/W control is in place, we better
			 * schedule the worker wakeup after 1 tick
			 * to see if bandwidth control can be relaxed.
			 */
			if (bw_ctl_flag && mac_srs->srs_tid == NULL) {
				/*
				 * We need to ensure that a timer is already
				 * scheduled or we force schedule one for
				 * later so that we can continue processing
				 * after this quanta is over.
				 */
				mac_srs->srs_tid = timeout(mac_srs_fire,
				    mac_srs, 1);
			}
wait:
			CALLB_CPR_SAFE_BEGIN(&cprinfo);
			cv_wait(async, lock);
			CALLB_CPR_SAFE_END(&cprinfo, lock);

			if (mac_srs->srs_state & SRS_PAUSE)
				goto done;
			if (mac_srs->srs_state & SRS_PROC)
				goto wait;

			if (mac_srs->srs_first != NULL &&
			    mac_srs_is_bw_controlled(mac_srs)) {
				mac_srs_bw_lock(mac_srs);
				bw_ctl_flag =
				    mac_srs_any_bw_enforced(mac_srs) &&
				    !mac_srs_bw_try_refresh(mac_srs);
				mac_srs_bw_unlock(mac_srs);
			}
		}

		if (mac_srs->srs_state & SRS_PAUSE)
			goto done;

		mac_srs->srs_drain_func(mac_srs, SRS_WORKER);
	}
done:
	/*
	 * The Rx SRS quiesce logic first cuts off packet supply to the SRS
	 * from both hard and soft classifications and waits for such threads
	 * to finish before signaling the worker. So at this point the only
	 * thread left that could be competing with the worker is the poll
	 * thread. In the case of Tx, there shouldn't be any thread holding
	 * SRS_PROC at this point.
	 */
	if ((mac_srs->srs_state & SRS_PROC) == 0) {
		mac_srs->srs_state |= SRS_PROC;
	} else {
		/*
		 * Poll thread still owns the SRS and is still running.
		 */
		VERIFY(!mac_srs_is_tx(mac_srs));
		VERIFY((mac_srs->srs_rx.sr_poll_thr == NULL) ||
		    ((mac_srs->srs_state & SRS_POLL_THR_OWNER) ==
		    SRS_POLL_THR_OWNER));
	}
	mac_srs_worker_quiesce(mac_srs);
	/*
	 * Wait for the SRS_RESTART or SRS_CONDEMNED signal from the initiator
	 * of the quiesce operation
	 */
	while (!(mac_srs->srs_state & (SRS_CONDEMNED | SRS_RESTART)))
		cv_wait(&mac_srs->srs_async, &mac_srs->srs_lock);

	if (mac_srs->srs_state & SRS_RESTART) {
		ASSERT(!(mac_srs->srs_state & SRS_CONDEMNED));
		mac_srs_worker_restart(mac_srs);
		mac_srs->srs_state &= ~SRS_PROC;
		goto start;
	}

	if (!(mac_srs->srs_state & SRS_CONDEMNED_DONE))
		mac_srs_worker_quiesce(mac_srs);

	mac_srs->srs_state &= ~SRS_PROC;
	/* The macro drops the srs_lock */
	CALLB_CPR_EXIT(&cprinfo);
	thread_exit();
}

/*
 * MAC SRS receive side routine. If the data is coming from the
 * network (i.e. from a NIC) then this is called in interrupt context.
 * If the data is coming from a local sender (e.g. mac_tx_send() or
 * bridge_forward()) then this is not called in interrupt context.
 *
 * loopback is set to force a context switch on the loopback
 * path between MAC clients.
 */
/* ARGSUSED */
void
mac_rx_srs_process(void *arg, mac_resource_handle_t srs, mblk_t *mp_chain,
    boolean_t loopback)
{
	mac_soft_ring_set_t	*mac_srs = (mac_soft_ring_set_t *)srs;
	mblk_t			*tail = NULL;
	uint_t			count = 0;
	size_t			sz = 0;
	mac_srs_rx_t		*srs_rx = &mac_srs->srs_rx;
	mac_client_impl_t	*mcip = mac_srs->srs_mcip;

	if (mp_chain == NULL)
		return;

	/*
	 * Set the tail, count and sz. We set the sz irrespective
	 * of whether we are doing B/W control or not for the
	 * purpose of updating the stats.
	 */
	mblk_t *count_mp = mp_chain;
	while (count_mp != NULL) {
		tail = count_mp;
		count++;
		sz += msgdsize(count_mp);
		count_mp = count_mp->b_next;
	}

	mutex_enter(&mac_srs->srs_lock);

	if (loopback) {
		SRS_RX_STAT_UPDATE(mac_srs, lclbytes, sz);
		SRS_RX_STAT_UPDATE(mac_srs, lclcnt, count);
	} else {
		SRS_RX_STAT_UPDATE(mac_srs, intrbytes, sz);
		SRS_RX_STAT_UPDATE(mac_srs, intrcnt, count);
	}

	/*
	 * If the SRS in already being processed; has been blanked;
	 * can be processed by worker thread only; or the B/W limit
	 * has been reached, then queue the chain and check if
	 * worker thread needs to be awakened.
	 */
	if (mac_srs_is_bw_controlled(mac_srs)) {
		mac_srs_bw_lock(mac_srs);
		mac_srs_bw_stat_intr(mac_srs, sz);
		ssize_t admit_at_most = 0;
		const bool limited =
		    mac_srs_bw_enqueue_bound(mac_srs, &admit_at_most);

		if (limited && admit_at_most <= 0) {
			/*
			 * No queue allocation left, drop everything.
			 */
			srs_rx->sr_stat.mrs_sdrops += count;
			mac_srs_bw_stat_dropped(mac_srs, sz);
			mac_srs_bw_unlock(mac_srs);
			mutex_exit(&mac_srs->srs_lock);
			mac_drop_chain(mp_chain, "Rx no bandwidth");
			return;
		}

		/*
		 * If we can admit any bytes, then we admit at least one packet.
		 * This allows for fine-grained bandwidth policing on dequeue.
		 */
		if (!limited || sz <= admit_at_most || count == 1) {
			MAC_RX_SRS_ENQUEUE_CHAIN(mac_srs, mp_chain,
			    tail, count, sz, true);
			mp_chain = NULL;
		} else {
			mblk_t *mp = mp_chain;
			size_t chain_sz = 0;
			size_t sub_count = 0;
			tail = NULL;

			while (mp != NULL) {
				const size_t sz1 = msgdsize(mp);
				if (chain_sz + sz1 > admit_at_most &&
				    sub_count > 0) {
					break;
				}

				chain_sz += sz1;
				sub_count++;
				tail = mp;
				mp = mp->b_next;
			}

			ASSERT(tail != NULL);
			mblk_t *drop_head = tail->b_next;
			tail->b_next = NULL;
			MAC_RX_SRS_ENQUEUE_CHAIN(mac_srs, mp_chain, tail,
			    sub_count, chain_sz, B_TRUE);
			sz -= chain_sz;
			count -= sub_count;

			if (drop_head != NULL) {
				/* Drop any packet over the threshold */
				srs_rx->sr_stat.mrs_sdrops += count;
				mac_srs_bw_stat_dropped(mac_srs, sz);
			}

			mp_chain = drop_head;
		}
		mac_srs_bw_unlock(mac_srs);
		MAC_SRS_WORKER_WAKEUP(mac_srs);
		mutex_exit(&mac_srs->srs_lock);

		freemsgchain(mp_chain);
		return;
	}

	ASSERT(!mac_srs_is_bw_controlled(mac_srs));

	/*
	 * If the total number of packets queued in the SRS and
	 * its associated soft rings exceeds the max allowed,
	 * then drop the chain. If we are polling capable, this
	 * shouldn't be happening.
	 */
	if (srs_rx->sr_poll_pkt_cnt > srs_rx->sr_hiwat) {
		srs_rx->sr_stat.mrs_sdrops += count;
		mutex_exit(&mac_srs->srs_lock);

		freemsgchain(mp_chain);
		return;
	}

	MAC_RX_SRS_ENQUEUE_CHAIN(mac_srs, mp_chain, tail, count, sz, B_FALSE);

	if (!(mac_srs->srs_state & SRS_PROC)) {
		/*
		 * If we are coming via loopback, if we are not optimizing for
		 * latency, or if our stack is running deep, we should signal
		 * the worker thread.
		 */
		if (loopback || !mac_srs_is_latency_opt(mac_srs)) {
			/*
			 * For loopback, We need to let the worker take
			 * over as we don't want to continue in the same
			 * thread even if we can. This could lead to stack
			 * overflows and may also end up using
			 * resources (cpu) incorrectly.
			 */
			cv_signal(&mac_srs->srs_async);
		} else if (STACK_BIAS + (uintptr_t)getfp() -
		    (uintptr_t)curthread->t_stkbase < mac_rx_srs_stack_needed) {
			if (++mac_rx_srs_stack_toodeep == 0)
				mac_rx_srs_stack_toodeep = 1;
			cv_signal(&mac_srs->srs_async);
		} else {
			/*
			 * Seems like no one is processing the SRS and
			 * there is no backlog. We also inline process
			 * our packet if its a single packet in non
			 * latency optimized case (in latency optimized
			 * case, we inline process chains of any size).
			 */
			mac_srs->srs_drain_func(mac_srs, SRS_PROC_FAST);
		}
	}
	mutex_exit(&mac_srs->srs_lock);
}

/* TX SIDE ROUTINES (RUNTIME) */

/*
 * mac_tx_srs_no_desc
 *
 * This routine is called by Tx single ring default mode
 * when Tx ring runs out of descs.
 */
mac_tx_cookie_t
mac_tx_srs_no_desc(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uint16_t flag, mblk_t **ret_mp)
{
	mac_tx_cookie_t cookie = 0;
	mac_srs_tx_t *srs_tx = &mac_srs->srs_tx;
	boolean_t wakeup_worker = B_TRUE;
	mac_tx_srs_mode_t tx_mode = srs_tx->st_mode;
	int cnt, sz;
	mblk_t *tail;

	ASSERT(tx_mode == SRS_TX_DEFAULT || tx_mode == SRS_TX_BW);
	if (flag & MAC_DROP_ON_NO_DESC) {
		MAC_TX_SRS_DROP_MESSAGE(mac_srs, mp_chain, cookie,
		    "Tx no desc");
	} else {
		if (mac_srs->srs_first != NULL)
			wakeup_worker = B_FALSE;
		MAC_COUNT_CHAIN(mac_srs, mp_chain, tail, cnt, sz);
		if (flag & MAC_TX_NO_ENQUEUE) {
			/*
			 * If TX_QUEUED is not set, queue the
			 * packet and let mac_tx_srs_drain()
			 * set the TX_BLOCKED bit for the
			 * reasons explained above. Otherwise,
			 * return the mblks.
			 */
			if (wakeup_worker) {
				MAC_TX_SRS_ENQUEUE_CHAIN(mac_srs,
				    mp_chain, tail, cnt, sz);
			} else {
				MAC_TX_SET_NO_ENQUEUE(mac_srs,
				    mp_chain, ret_mp, cookie);
			}
		} else {
			MAC_TX_SRS_TEST_HIWAT(mac_srs, mp_chain,
			    tail, cnt, sz, cookie);
		}
		if (wakeup_worker)
			cv_signal(&mac_srs->srs_async);
	}
	return (cookie);
}

/*
 * mac_tx_srs_enqueue
 *
 * This routine is called when Tx SRS is operating in either serializer
 * or bandwidth mode. In serializer mode, a packet will get enqueued
 * when a thread cannot enter SRS exclusively. In bandwidth mode,
 * packets gets queued if allowed byte-count limit for a tick is
 * exceeded. The action that gets taken when MAC_DROP_ON_NO_DESC and
 * MAC_TX_NO_ENQUEUE is set is different than when operaing in either
 * the default mode or fanout mode. Here packets get dropped or
 * returned back to the caller only after hi-watermark worth of data
 * is queued.
 */
mac_tx_cookie_t
mac_tx_srs_enqueue(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uint16_t flag, uintptr_t fanout_hint, mblk_t **ret_mp)
{
	mac_tx_cookie_t cookie = 0;
	int cnt, sz;
	mblk_t *tail;
	boolean_t wakeup_worker = B_TRUE;

	/*
	 * Ignore fanout hint if we don't have multiple tx rings.
	 */
	if (!MAC_TX_SOFT_RINGS(mac_srs))
		fanout_hint = 0;

	if (mac_srs->srs_first != NULL)
		wakeup_worker = B_FALSE;
	MAC_COUNT_CHAIN(mac_srs, mp_chain, tail, cnt, sz);
	if (flag & MAC_DROP_ON_NO_DESC) {
		if (mac_srs->srs_count > mac_srs->srs_tx.st_hiwat) {
			MAC_TX_SRS_DROP_MESSAGE(mac_srs, mp_chain, cookie,
			    "Tx SRS hiwat");
		} else {
			MAC_TX_SRS_ENQUEUE_CHAIN(mac_srs,
			    mp_chain, tail, cnt, sz);
		}
	} else if (flag & MAC_TX_NO_ENQUEUE) {
		if ((mac_srs->srs_count > mac_srs->srs_tx.st_hiwat) ||
		    (mac_srs->srs_state & SRS_TX_WAKEUP_CLIENT)) {
			MAC_TX_SET_NO_ENQUEUE(mac_srs, mp_chain,
			    ret_mp, cookie);
		} else {
			mac_stash_chain_hints(mp_chain, fanout_hint);
			MAC_TX_SRS_ENQUEUE_CHAIN(mac_srs,
			    mp_chain, tail, cnt, sz);
		}
	} else {
		/*
		 * If you are BW_ENFORCED, just enqueue the
		 * packet. srs_worker will drain it at the
		 * prescribed rate. Before enqueueing, save
		 * the fanout hint.
		 */
		mac_stash_chain_hints(mp_chain, fanout_hint);
		MAC_TX_SRS_TEST_HIWAT(mac_srs, mp_chain,
		    tail, cnt, sz, cookie);
	}
	if (wakeup_worker)
		cv_signal(&mac_srs->srs_async);
	return (cookie);
}

/*
 * There are seven tx modes:
 *
 * 1) Default mode (SRS_TX_DEFAULT)
 * 2) Serialization mode (SRS_TX_SERIALIZE)
 * 3) Fanout mode (SRS_TX_FANOUT)
 * 4) Bandwdith mode (SRS_TX_BW)
 * 5) Fanout and Bandwidth mode (SRS_TX_BW_FANOUT)
 * 6) aggr Tx mode (SRS_TX_AGGR)
 * 7) aggr Tx bw mode (SRS_TX_BW_AGGR)
 *
 * The tx mode in which an SRS operates is decided in mac_tx_srs_setup()
 * based on the number of Tx rings requested for an SRS and whether
 * bandwidth control is requested or not.
 *
 * The default mode (i.e., no fanout/no bandwidth) is used when the
 * underlying NIC does not have Tx rings or just one Tx ring. In this mode,
 * the SRS acts as a pass-thru. Packets will go directly to mac_tx_send().
 * When the underlying Tx ring runs out of Tx descs, it starts queueing up
 * packets in SRS. When flow-control is relieved, the srs_worker drains
 * the queued packets and informs blocked clients to restart sending
 * packets.
 *
 * In the SRS_TX_SERIALIZE mode, all calls to mac_tx() are serialized. This
 * mode is used when the link has no Tx rings or only one Tx ring.
 *
 * In the SRS_TX_FANOUT mode, packets will be fanned out to multiple
 * Tx rings. Each Tx ring will have a soft ring associated with it.
 * These soft rings will be hung off the Tx SRS. Queueing if it happens
 * due to lack of Tx desc will be in individual soft ring (and not srs)
 * associated with Tx ring.
 *
 * In the TX_BW mode, tx srs will allow packets to go down to Tx ring
 * only if bw is available. Otherwise the packets will be queued in
 * SRS. If fanout to multiple Tx rings is configured, the packets will
 * be fanned out among the soft rings associated with the Tx rings.
 *
 * In SRS_TX_AGGR mode, mac_tx_aggr_mode() routine is called. This routine
 * invokes an aggr function, aggr_find_tx_ring(), to find a pseudo Tx ring
 * belonging to a port on which the packet has to be sent. Aggr will
 * always have a pseudo Tx ring associated with it even when it is an
 * aggregation over a single NIC that has no Tx rings. Even in such a
 * case, the single pseudo Tx ring will have a soft ring associated with
 * it and the soft ring will hang off the SRS.
 *
 * If a bandwidth is specified for an aggr, SRS_TX_BW_AGGR mode is used.
 * In this mode, the bandwidth is first applied on the outgoing packets
 * and later mac_tx_addr_mode() function is called to send the packet out
 * of one of the pseudo Tx rings.
 *
 * Four flags are used in srs_state for indicating flow control
 * conditions : SRS_TX_BLOCKED, SRS_TX_HIWAT, SRS_TX_WAKEUP_CLIENT.
 * SRS_TX_BLOCKED indicates out of Tx descs. SRS expects a wakeup from the
 * driver below.
 * SRS_TX_HIWAT indicates packet count enqueued in Tx SRS exceeded Tx hiwat
 * and flow-control pressure is applied back to clients. The clients expect
 * wakeup when flow-control is relieved.
 * SRS_TX_WAKEUP_CLIENT get set when (flag == MAC_TX_NO_ENQUEUE) and mblk
 * got returned back to client either due to lack of Tx descs or due to bw
 * control reasons. The clients expect a wakeup when condition is relieved.
 *
 * The fourth argument to mac_tx() is the flag. Normally it will be 0 but
 * some clients set the following values too: MAC_DROP_ON_NO_DESC,
 * MAC_TX_NO_ENQUEUE
 * Mac clients that do not want packets to be enqueued in the mac layer set
 * MAC_DROP_ON_NO_DESC value. The packets won't be queued in the Tx SRS or
 * Tx soft rings but instead get dropped when the NIC runs out of desc. The
 * behaviour of this flag is different when the Tx is running in serializer
 * or bandwidth mode. Under these (Serializer, bandwidth) modes, the packet
 * get dropped when Tx high watermark is reached.
 * There are some mac clients like vsw, aggr that want the mblks to be
 * returned back to clients instead of being queued in Tx SRS (or Tx soft
 * rings) under flow-control (i.e., out of desc or exceeding bw limits)
 * conditions. These clients call mac_tx() with MAC_TX_NO_ENQUEUE flag set.
 * In the default and Tx fanout mode, the un-transmitted mblks will be
 * returned back to the clients when the driver runs out of Tx descs.
 * SRS_TX_WAKEUP_CLIENT (or S_RING_WAKEUP_CLIENT) will be set in SRS (or
 * soft ring) so that the clients can be woken up when Tx desc become
 * available. When running in serializer or bandwidth mode mode,
 * SRS_TX_WAKEUP_CLIENT will be set when tx hi-watermark is reached.
 */

mac_tx_func_t
mac_tx_get_func(mac_tx_srs_mode_t mode)
{
	return (mac_tx_mode_list[mode].mac_tx_func);
}

/* ARGSUSED */
static mac_tx_cookie_t
mac_tx_single_ring_mode(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uintptr_t fanout_hint, uint16_t flag, mblk_t **ret_mp)
{
	mac_srs_tx_t		*srs_tx = &mac_srs->srs_tx;
	mac_tx_stats_t		stats;
	mac_tx_cookie_t		cookie = 0;

	ASSERT(srs_tx->st_mode == SRS_TX_DEFAULT);

	/* Regular case with a single Tx ring */
	/*
	 * SRS_TX_BLOCKED is set when underlying NIC runs
	 * out of Tx descs and messages start getting
	 * queued. It won't get reset until
	 * tx_srs_drain() completely drains out the
	 * messages.
	 */
	if ((mac_srs->srs_state & SRS_ENQUEUED) != 0) {
		/* Tx descs/resources not available */
		mutex_enter(&mac_srs->srs_lock);
		if ((mac_srs->srs_state & SRS_ENQUEUED) != 0) {
			cookie = mac_tx_srs_no_desc(mac_srs, mp_chain,
			    flag, ret_mp);
			mutex_exit(&mac_srs->srs_lock);
			return (cookie);
		}
		/*
		 * While we were computing mblk count, the
		 * flow control condition got relieved.
		 * Continue with the transmission.
		 */
		mutex_exit(&mac_srs->srs_lock);
	}

	mp_chain = mac_tx_send(srs_tx->st_arg1, srs_tx->st_arg2,
	    mp_chain, &stats);

	/*
	 * Multiple threads could be here sending packets.
	 * Under such conditions, it is not possible to
	 * automically set SRS_TX_BLOCKED bit to indicate
	 * out of tx desc condition. To atomically set
	 * this, we queue the returned packet and do
	 * the setting of SRS_TX_BLOCKED in
	 * mac_tx_srs_drain().
	 */
	if (mp_chain != NULL) {
		mutex_enter(&mac_srs->srs_lock);
		cookie = mac_tx_srs_no_desc(mac_srs, mp_chain, flag, ret_mp);
		mutex_exit(&mac_srs->srs_lock);
		return (cookie);
	}
	SRS_TX_STATS_UPDATE(mac_srs, &stats);

	return (0);
}

/*
 * mac_tx_serialize_mode
 *
 * This is an experimental mode implemented as per the request of PAE.
 * In this mode, all callers attempting to send a packet to the NIC
 * will get serialized. Only one thread at any time will access the
 * NIC to send the packet out.
 */
/* ARGSUSED */
static mac_tx_cookie_t
mac_tx_serializer_mode(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uintptr_t fanout_hint, uint16_t flag, mblk_t **ret_mp)
{
	mac_tx_stats_t		stats;
	mac_tx_cookie_t		cookie = 0;
	mac_srs_tx_t		*srs_tx = &mac_srs->srs_tx;

	/* Single ring, serialize below */
	ASSERT(srs_tx->st_mode == SRS_TX_SERIALIZE);
	mutex_enter(&mac_srs->srs_lock);
	if ((mac_srs->srs_first != NULL) ||
	    (mac_srs->srs_state & SRS_PROC)) {
		/*
		 * In serialization mode, queue all packets until
		 * TX_HIWAT is set.
		 * If drop bit is set, drop if TX_HIWAT is set.
		 * If no_enqueue is set, still enqueue until hiwat
		 * is set and return mblks after TX_HIWAT is set.
		 */
		cookie = mac_tx_srs_enqueue(mac_srs, mp_chain,
		    flag, 0, ret_mp);
		mutex_exit(&mac_srs->srs_lock);
		return (cookie);
	}
	/*
	 * No packets queued, nothing on proc and no flow
	 * control condition. Fast-path, ok. Do inline
	 * processing.
	 */
	mac_srs->srs_state |= SRS_PROC;
	mutex_exit(&mac_srs->srs_lock);

	mp_chain = mac_tx_send(srs_tx->st_arg1, srs_tx->st_arg2,
	    mp_chain, &stats);

	mutex_enter(&mac_srs->srs_lock);
	mac_srs->srs_state &= ~SRS_PROC;
	if (mp_chain != NULL) {
		cookie = mac_tx_srs_enqueue(mac_srs,
		    mp_chain, flag, 0, ret_mp);
	}
	if (mac_srs->srs_first != NULL) {
		/*
		 * We processed inline our packet and a new
		 * packet/s got queued while we were
		 * processing. Wakeup srs worker
		 */
		cv_signal(&mac_srs->srs_async);
	}
	mutex_exit(&mac_srs->srs_lock);

	if (cookie == 0)
		SRS_TX_STATS_UPDATE(mac_srs, &stats);

	return (cookie);
}

/*
 * mac_tx_fanout_mode
 *
 * In this mode, the SRS will have access to multiple Tx rings to send
 * the packet out. The fanout hint that is passed as an argument is
 * used to find an appropriate ring to fanout the traffic. Each Tx
 * ring, in turn,  will have a soft ring associated with it. If a Tx
 * ring runs out of Tx desc's the returned packet will be queued in
 * the soft ring associated with that Tx ring. The srs itself will not
 * queue any packets.
 */

#define	MAC_TX_SOFT_RING_PROCESS(chain) {				\
	index = COMPUTE_INDEX(hash, mac_srs->srs_soft_ring_count),	\
	softring = mac_srs->srs_soft_rings[index];			\
	cookie = mac_tx_soft_ring_process(softring, chain, flag, ret_mp); \
	DTRACE_PROBE2(tx__fanout, uint64_t, hash, uint_t, index);	\
}

static mac_tx_cookie_t
mac_tx_fanout_mode(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uintptr_t fanout_hint, uint16_t flag, mblk_t **ret_mp)
{
	mac_soft_ring_t		*softring;
	uint64_t		hash;
	uint_t			index;
	mac_tx_cookie_t		cookie = 0;

	ASSERT(mac_srs->srs_tx.st_mode == SRS_TX_FANOUT ||
	    mac_srs->srs_tx.st_mode == SRS_TX_BW_FANOUT);
	if (fanout_hint != 0) {
		/*
		 * The hint is specified by the caller, simply pass the
		 * whole chain to the soft ring.
		 */
		hash = HASH_HINT(fanout_hint);
		MAC_TX_SOFT_RING_PROCESS(mp_chain);
	} else {
		mblk_t *last_mp, *cur_mp, *sub_chain;
		uint64_t last_hash = 0;
		uint_t media = mac_srs->srs_mcip->mci_mip->mi_info.mi_media;

		/*
		 * Compute the hash from the contents (headers) of the
		 * packets of the mblk chain. Split the chains into
		 * subchains of the same conversation.
		 *
		 * Since there may be more than one ring used for
		 * sub-chains of the same call, and since the caller
		 * does not maintain per conversation state since it
		 * passed a zero hint, unsent subchains will be
		 * dropped.
		 */

		flag |= MAC_DROP_ON_NO_DESC;
		ret_mp = NULL;

		ASSERT(ret_mp == NULL);

		sub_chain = NULL;
		last_mp = NULL;

		for (cur_mp = mp_chain; cur_mp != NULL;
		    cur_mp = cur_mp->b_next) {
			hash = mac_pkt_hash(media, cur_mp, MAC_PKT_HASH_L4,
			    B_TRUE);
			if (last_hash != 0 && hash != last_hash) {
				/*
				 * Starting a different subchain, send current
				 * chain out.
				 */
				ASSERT(last_mp != NULL);
				last_mp->b_next = NULL;
				MAC_TX_SOFT_RING_PROCESS(sub_chain);
				sub_chain = NULL;
			}

			/* add packet to subchain */
			if (sub_chain == NULL)
				sub_chain = cur_mp;
			last_mp = cur_mp;
			last_hash = hash;
		}

		if (sub_chain != NULL) {
			/* send last subchain */
			ASSERT(last_mp != NULL);
			last_mp->b_next = NULL;
			MAC_TX_SOFT_RING_PROCESS(sub_chain);
		}

		cookie = 0;
	}

	return (cookie);
}

/*
 * mac_tx_bw_mode
 *
 * In the bandwidth mode, Tx srs will allow packets to go down to Tx ring
 * only if bw is available. Otherwise the packets will be queued in
 * SRS. If the SRS has multiple Tx rings, then packets will get fanned
 * out to a Tx rings.
 */
static mac_tx_cookie_t
mac_tx_bw_mode(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uintptr_t fanout_hint, uint16_t flag, mblk_t **ret_mp)
{
	mac_tx_cookie_t		cookie = 0;
	mac_srs_tx_t		*srs_tx = &mac_srs->srs_tx;

	mutex_enter(&mac_srs->srs_lock);

	ASSERT(TX_BANDWIDTH_MODE(mac_srs));
	ASSERT(mac_srs_is_bw_controlled(mac_srs));

	mac_srs_bw_lock(mac_srs);

	/*
	 * The choice made historically is that Tx SRSes do not check against
	 * mac_bw_sz, and we will not drop packets for going past the
	 * two-tick queue limit. This is likely justified given that the system
	 * is already holding underlying buffers etc. relating to every packet
	 * we see here (at least for TCP), whereas in the Rx case we are
	 * having resource use pushed onto us.
	 */
	if (mac_srs_any_bw_zeroed(mac_srs)) {
		/*
		 * zero bandwidth, no traffic is sent: drop the packets,
		 * or return the whole chain if the caller requests all
		 * unsent packets back.
		 */
		if (flag & MAC_TX_NO_ENQUEUE) {
			*ret_mp = mp_chain;
		} else {
			MAC_TX_SRS_DROP_MESSAGE(mac_srs, mp_chain, cookie,
			    "Tx no bandwidth");
		}
		mac_srs_bw_unlock(mac_srs);
		mutex_exit(&mac_srs->srs_lock);
		return (cookie);
	} else if (mac_srs->srs_first != NULL ||
	    mac_srs_any_bw_enforced(mac_srs)) {
		cookie = mac_tx_srs_enqueue(mac_srs, mp_chain, flag,
		    fanout_hint, ret_mp);
		mac_srs_bw_unlock(mac_srs);
		mutex_exit(&mac_srs->srs_lock);
		return (cookie);
	}

	/*
	 * This fact allows us to use the SRS as a scratch space and call into
	 * `mac_srs_pick_chain` without fear that we'll pick up packets which
	 * belong to other flows.
	 */
	ASSERT3P(mac_srs->srs_first, ==, NULL);

	uint32_t cnt = 0;
	size_t sz = 0;
	mblk_t *tail = NULL;

	MAC_COUNT_CHAIN(mac_srs, mp_chain, tail, cnt, sz);

	if (!mac_srs_bw_try_refresh(mac_srs)) {
		/*
		 * Wakeup worker thread. Note that worker
		 * thread has to be woken up so that it
		 * can fire up the timer to be woken up
		 * on the next tick. Also once
		 * BW_ENFORCED is set, it can only be
		 * reset by srs_worker thread. Until then
		 * all packets will get queued up in SRS
		 * and hence this this code path won't be
		 * entered until BW_ENFORCED is reset.
		 */
		MAC_TX_SRS_ENQUEUE_CHAIN(mac_srs, mp_chain, tail, cnt, sz);
		mac_srs_bw_unlock(mac_srs);
		cv_signal(&mac_srs->srs_async);
		mutex_exit(&mac_srs->srs_lock);
		return (cookie);
	}

	/*
	 * Don't use the `TX` variant to avoid setting the SRS_ENQUEUED flag. As
	 * above, we're using the SRS queue as scratch space, and don't want
	 * clients to unnecessarily enqueue packets due to its presence.
	 */
	MAC_SRS_ENQUEUE_CHAIN(mac_srs, mp_chain, tail, cnt, sz);

	uint32_t admit_cnt = 0;
	size_t admit_sz = 0;
	mblk_t *admit_tail = NULL;
	mblk_t *admit_head = mac_srs_pick_chain(mac_srs, &admit_tail,
	    &admit_sz, &admit_cnt);
	mac_srs_bw_unlock(mac_srs);

	/*
	 * mp_chain, tail, sz, cnt now contain the packets which we are rate
	 * limiting. Return the SRS packet queue's state to how we found it, and
	 * send down `admit_head`..`admit_tail` to the NIC.
	 */
	mp_chain = mac_srs->srs_first;
	tail = mac_srs->srs_last;
	cnt = mac_srs->srs_count;
	sz = mac_srs->srs_size;
	mac_srs->srs_first = NULL;
	mac_srs->srs_last = NULL;
	mac_srs->srs_count = 0;
	mac_srs->srs_size = 0;
	mutex_exit(&mac_srs->srs_lock);

	mblk_t *my_ret_mp = NULL;

	if (srs_tx->st_mode == SRS_TX_BW_FANOUT) {
		cookie = mac_tx_fanout_mode(mac_srs, admit_head,
		    fanout_hint, flag, &my_ret_mp);
	} else if (srs_tx->st_mode == SRS_TX_BW_AGGR) {
		cookie = mac_tx_aggr_mode(mac_srs, admit_head,
		    fanout_hint, flag, &my_ret_mp);
	} else {
		mac_tx_stats_t stats = { 0 };
		my_ret_mp = mac_tx_send(srs_tx->st_arg1, srs_tx->st_arg2,
		    admit_head, &stats);
		SRS_TX_STATS_UPDATE(mac_srs, &stats);
	}

	/*
	 * We may now have two chains:
	 *
	 * - my_ret_mp contains all of the packets the BW admitted, which the
	 *   NIC lacked descriptors for. Subtract those packets from the used
	 *   budget.
	 *
	 * - mp_chain contains all of the packets which we would have either
	 *   enqueued, dropped, or returned to the caller because they shot
	 *   past the bandwidth constraint.
	 *
	 * Recombine these, using my_ret_mp as the head if it exists to prevent
	 * packet reordering. Afterwards, attempt to enqueue this chain
	 * depending on flag state.
	 */
	mblk_t *to_enqueue = NULL;
	mblk_t *my_ret_tail = NULL;
	if (my_ret_mp != NULL) {
		to_enqueue = my_ret_mp;
		MAC_COUNT_CHAIN(mac_srs, to_enqueue, my_ret_tail, cnt, sz);

		mac_srs_bw_lock(mac_srs);
		mac_srs_bw_refund_tx(mac_srs, sz);
		mac_srs_bw_unlock(mac_srs);
	}
	if (mp_chain != NULL) {
		if (to_enqueue == NULL) {
			to_enqueue = mp_chain;
		} else {
			ASSERT3P(my_ret_tail, !=, NULL);
			my_ret_tail->b_next = mp_chain;
		}
	}

	if (to_enqueue != NULL) {
		mutex_enter(&mac_srs->srs_lock);
		cookie = mac_tx_srs_enqueue(mac_srs, to_enqueue, flag,
		    fanout_hint, ret_mp);
		mutex_exit(&mac_srs->srs_lock);
	}

	return (cookie);
}

/*
 * mac_tx_aggr_mode
 *
 * This routine invokes an aggr function, aggr_find_tx_ring(), to find
 * a (pseudo) Tx ring belonging to a port on which the packet has to
 * be sent. aggr_find_tx_ring() first finds the outgoing port based on
 * L2/L3/L4 policy and then uses the fanout_hint passed to it to pick
 * a Tx ring from the selected port.
 *
 * Note that a port can be deleted from the aggregation. In such a case,
 * the aggregation layer first separates the port from the rest of the
 * ports making sure that port (and thus any Tx rings associated with
 * it) won't get selected in the call to aggr_find_tx_ring() function.
 * Later calls are made to mac_group_rem_ring() passing pseudo Tx ring
 * handles one by one which in turn will quiesce the Tx SRS and remove
 * the soft ring associated with the pseudo Tx ring. Unlike Rx side
 * where a cookie is used to protect against mac_rx_ring() calls on
 * rings that have been removed, no such cookie is needed on the Tx
 * side as the pseudo Tx ring won't be available anymore to
 * aggr_find_tx_ring() once the port has been removed.
 */
static mac_tx_cookie_t
mac_tx_aggr_mode(mac_soft_ring_set_t *mac_srs, mblk_t *mp_chain,
    uintptr_t fanout_hint, uint16_t flag, mblk_t **ret_mp)
{
	mac_srs_tx_t		*srs_tx = &mac_srs->srs_tx;
	mac_tx_ring_fn_t	find_tx_ring_fn;
	mac_ring_handle_t	ring = NULL;
	void			*arg;
	mac_soft_ring_t		*sringp;

	find_tx_ring_fn = srs_tx->st_capab_aggr.mca_find_tx_ring_fn;
	arg = srs_tx->st_capab_aggr.mca_arg;
	if (find_tx_ring_fn(arg, mp_chain, fanout_hint, &ring) == NULL)
		return (0);
	sringp = srs_tx->st_soft_rings[((mac_ring_t *)ring)->mr_index];
	return (mac_tx_soft_ring_process(sringp, mp_chain, flag, ret_mp));
}

void
mac_tx_invoke_callbacks(mac_client_impl_t *mcip, mac_tx_cookie_t cookie)
{
	mac_cb_t *mcb;
	mac_tx_notify_cb_t *mtnfp;

	/* Wakeup callback registered clients */
	MAC_CALLBACK_WALKER_INC(&mcip->mci_tx_notify_cb_info);
	for (mcb = mcip->mci_tx_notify_cb_list; mcb != NULL;
	    mcb = mcb->mcb_nextp) {
		mtnfp = (mac_tx_notify_cb_t *)mcb->mcb_objp;
		mtnfp->mtnf_fn(mtnfp->mtnf_arg, cookie);
	}
	MAC_CALLBACK_WALKER_DCR(&mcip->mci_tx_notify_cb_info,
	    &mcip->mci_tx_notify_cb_list);
}

void
mac_tx_srs_drain(mac_soft_ring_set_t *mac_srs,
    const mac_soft_ring_set_state_t proc_type)
{
	mblk_t			*head, *tail;
	mac_tx_stats_t		stats;
	mac_srs_tx_t		*srs_tx = &mac_srs->srs_tx;
	mac_tx_srs_mode_t	tx_mode = srs_tx->st_mode;

	ASSERT(mutex_owned(&mac_srs->srs_lock));
	ASSERT3U(mac_srs->srs_state & SRS_PROC, ==, 0);

	mac_srs->srs_state |= (proc_type | SRS_PROC);

	switch (tx_mode) {
	case SRS_TX_DEFAULT:
	case SRS_TX_SERIALIZE: {
		if (mac_srs->srs_first != NULL) {
			head = mac_srs->srs_first;
			tail = mac_srs->srs_last;
			mac_srs->srs_first = NULL;
			mac_srs->srs_last = NULL;
			mac_srs->srs_count = 0;
			mutex_exit(&mac_srs->srs_lock);

			mac_strip_chain_hints(head);
			head = mac_tx_send(srs_tx->st_arg1, srs_tx->st_arg2,
			    head, &stats);

			mutex_enter(&mac_srs->srs_lock);
			if (head != NULL) {
				mac_tx_srs_block(mac_srs, head, false);
			} else {
				srs_tx->st_woken_up = B_FALSE;
				SRS_TX_STATS_UPDATE(mac_srs, &stats);
			}
		}
		break;
	}
	case SRS_TX_BW: {
		/*
		 * We are here because the timer fired and we have some data
		 * to transmit. Also mac_srs_worker should have reset
		 * BW_ENFORCED flag.
		 */
		mac_srs_bw_lock(mac_srs);
		if (!mac_srs_bw_try_refresh(mac_srs)) {
			mac_srs_bw_unlock(mac_srs);
			goto done;
		}

		size_t chain_sz = 0;
		uint32_t chain_ct = 0;
		head = mac_srs_pick_chain(mac_srs, &tail, &chain_sz, &chain_ct);
		mac_srs_bw_unlock(mac_srs);

		ASSERT3B(head == NULL, ==, tail == NULL);

		if (head != NULL) {
			mutex_exit(&mac_srs->srs_lock);

			mac_strip_chain_hints(head);
			head = mac_tx_send(srs_tx->st_arg1, srs_tx->st_arg2,
			    head, &stats);

			mutex_enter(&mac_srs->srs_lock);
			if (head != NULL) {
				mac_tx_srs_block(mac_srs, head, true);
			} else {
				srs_tx->st_woken_up = B_FALSE;
				SRS_TX_STATS_UPDATE(mac_srs, &stats);
			}
		}
		break;
	}
	case SRS_TX_BW_FANOUT:
	case SRS_TX_BW_AGGR:
	case SRS_TX_FANOUT:
	case SRS_TX_AGGR: {
		/*
		 * In the BW cases, we are here because the timer fired and we
		 * have some quota to transmit. In the non-BW cases, the Tx
		 * methods should never enqueue any packets on the SRS and
		 * should instead go to the softrings when flow control happens.
		 * However, if we are BW_ENFORCED then we will enqueue packets
		 * on this SRS -- and if we then transition back to a non-BW
		 * case we need to clear that backlog. `mac_srs_pick_chain`
		 * correctly handles the case where no BW limit is applied,
		 * allowing us to clean up after this case.
		 */
		mac_srs_bw_lock(mac_srs);
		if (!mac_srs_bw_try_refresh(mac_srs)) {
			mac_srs_bw_unlock(mac_srs);
			goto done;
		}

		size_t chain_sz = 0;
		uint32_t chain_ct = 0;
		head = mac_srs_pick_chain(mac_srs, &tail, &chain_sz, &chain_ct);
		mac_srs_bw_unlock(mac_srs);
		mutex_exit(&mac_srs->srs_lock);

		ASSERT3B(head == NULL, ==, tail == NULL);

		/*
		 * Fanout packets based on the `hint` value stashed in `b_prev`,
		 * preserving chains with identical hints.
		 */
		mblk_t *curr = head;
		mblk_t *sub_tail = head;
		uintptr_t hint = 0;
		while (curr != NULL) {
			hint = (uintptr_t)curr->b_prev;

			/*
			 * Hint changed, break the chain and move head->sub_tail
			 * off to the target softring/aggr member. Begin a new
			 * chain at `head`.
			 */
			if ((uintptr_t)sub_tail->b_prev != hint) {
				const uintptr_t s_hint =
				    (uintptr_t)sub_tail->b_prev;
				sub_tail->b_next = NULL;
				mac_strip_chain_hints(head);
				TX_SRS_TO_SOFT_RING(mac_srs, head, s_hint);
				head = curr;
			}

			sub_tail = curr;
			curr = curr->b_next;
		}

		/*
		 * Last chain, or all packets had the same hint.
		 */
		ASSERT3B(head == NULL, ==, sub_tail == NULL);
		if (head != NULL) {
			ASSERT3P(sub_tail->b_next, ==, NULL);
			mac_strip_chain_hints(head);
			TX_SRS_TO_SOFT_RING(mac_srs, head, hint);
		}
		mutex_enter(&mac_srs->srs_lock);
		break;
	}
	}

done:
	/*
	 * When srs_count becomes 0, reset SRS_TX_HIWAT and
	 * SRS_TX_WAKEUP_CLIENT and wakeup registered clients.
	 */
	if (mac_srs->srs_count == 0 && (mac_srs->srs_state &
	    (SRS_TX_HIWAT | SRS_TX_WAKEUP_CLIENT | SRS_ENQUEUED))) {
		mac_client_impl_t *mcip = mac_srs->srs_mcip;
		boolean_t wakeup_required = B_FALSE;

		if (mac_srs->srs_state &
		    (SRS_TX_HIWAT|SRS_TX_WAKEUP_CLIENT)) {
			wakeup_required = B_TRUE;
		}
		mac_srs->srs_state &= ~(SRS_TX_HIWAT |
		    SRS_TX_WAKEUP_CLIENT | SRS_ENQUEUED);
		mutex_exit(&mac_srs->srs_lock);
		if (wakeup_required) {
			mac_tx_invoke_callbacks(mcip, (mac_tx_cookie_t)mac_srs);
			/*
			 * If the client is not the primary MAC client, then we
			 * need to send the notification to the clients upper
			 * MAC, i.e. mci_upper_mip.
			 */
			mac_tx_notify(mcip->mci_upper_mip != NULL ?
			    mcip->mci_upper_mip : mcip->mci_mip);
		}
		mutex_enter(&mac_srs->srs_lock);
	}
	mac_srs->srs_state &= ~(proc_type | SRS_PROC);
}

/*
 * Given a packet, get the flow_entry that identifies the flow
 * to which that packet belongs. The flow_entry will contain
 * the transmit function to be used to send the packet. If the
 * function returns NULL, the packet should be sent using the
 * underlying NIC.
 */
static flow_entry_t *
mac_tx_classify(mac_impl_t *mip, mblk_t *mp)
{
	flow_entry_t		*flent = NULL;
	mac_client_impl_t	*mcip;
	int	err;

	/*
	 * Do classification on the packet.
	 */
	err = mac_flow_lookup(mip->mi_flow_tab, mp, FLOW_OUTBOUND, &flent);
	if (err != 0)
		return (NULL);

	/*
	 * This flent might just be an additional one on the MAC client,
	 * i.e. for classification purposes (different fdesc), however
	 * the resources, SRS et. al., are in the mci_flent, so if
	 * this isn't the mci_flent, we need to get it.
	 */
	if ((mcip = flent->fe_mcip) != NULL && mcip->mci_flent != flent) {
		FLOW_REFRELE(flent);
		flent = mcip->mci_flent;
		FLOW_TRY_REFHOLD(flent, err);
		if (err != 0)
			return (NULL);
	}

	return (flent);
}

/*
 * This macro is only meant to be used by mac_tx_send().
 */
#define	CHECK_VID_AND_ADD_TAG(mp) {			\
	if (vid_check) {				\
		int err = 0;				\
							\
		MAC_VID_CHECK(src_mcip, (mp), err);	\
		if (err != 0) {				\
			freemsg((mp));			\
			(mp) = next;			\
			oerrors++;			\
			continue;			\
		}					\
	}						\
	if (add_tag) {					\
		(mp) = mac_add_vlan_tag((mp), 0, vid);	\
		if ((mp) == NULL) {			\
			(mp) = next;			\
			oerrors++;			\
			continue;			\
		}					\
	}						\
}

mblk_t *
mac_tx_send(mac_client_impl_t *src_mcip, mac_ring_t *ring, mblk_t *mp_chain,
    mac_tx_stats_t *stats)
{
	mac_impl_t *mip = src_mcip->mci_mip;
	uint_t obytes = 0, opackets = 0, oerrors = 0;
	mblk_t *mp = NULL, *next;
	boolean_t vid_check, add_tag;
	uint16_t vid = 0;

	if (mip->mi_nclients > 1) {
		vid_check = MAC_VID_CHECK_NEEDED(src_mcip);
		add_tag = MAC_TAG_NEEDED(src_mcip);
		if (add_tag)
			vid = mac_client_vid((mac_client_handle_t)src_mcip);
	} else {
		ASSERT(mip->mi_nclients == 1);
		vid_check = add_tag = B_FALSE;
	}

	/*
	 * Fastpath: if there's only one client, we simply send
	 * the packet down to the underlying NIC.
	 */
	if (mip->mi_nactiveclients == 1) {
		DTRACE_PROBE2(fastpath,
		    mac_client_impl_t *, src_mcip, mblk_t *, mp_chain);

		mp = mp_chain;
		while (mp != NULL) {
			next = mp->b_next;
			mp->b_next = NULL;
			opackets++;
			obytes += msgdsize(mp);

			CHECK_VID_AND_ADD_TAG(mp);
			mp = mac_provider_tx(mip, (mac_ring_handle_t)ring, mp,
			    src_mcip);

			/*
			 * If the driver is out of descriptors and does a
			 * partial send it will return a chain of unsent
			 * mblks. Adjust the accounting stats.
			 */
			if (mp != NULL) {
				opackets--;
				obytes -= msgdsize(mp);
				mp->b_next = next;
				break;
			}
			mp = next;
		}
		goto done;
	}

	/*
	 * No fastpath, we either have more than one MAC client
	 * defined on top of the same MAC, or one or more MAC
	 * client promiscuous callbacks.
	 */
	DTRACE_PROBE3(slowpath, mac_client_impl_t *,
	    src_mcip, int, mip->mi_nclients, mblk_t *, mp_chain);

	mp = mp_chain;
	while (mp != NULL) {
		flow_entry_t *dst_flow_ent;
		void *flow_cookie;
		size_t	pkt_size;

		next = mp->b_next;
		mp->b_next = NULL;
		opackets++;
		pkt_size = msgdsize(mp);
		obytes += pkt_size;
		CHECK_VID_AND_ADD_TAG(mp);

		/*
		 * Find the destination.
		 */
		dst_flow_ent = mac_tx_classify(mip, mp);

		if (dst_flow_ent != NULL) {
			/*
			 * Got a matching flow. It's either another
			 * MAC client, or a broadcast/multicast flow.
			 */
			flow_cookie = mac_flow_get_client_cookie(dst_flow_ent);

			if (flow_cookie != NULL) {
				/*
				 * The vnic_bcast_send function expects
				 * to receive the sender MAC client
				 * as value for arg2.
				 */
				mac_bcast_send(flow_cookie, src_mcip, mp,
				    B_TRUE);
			} else {
				/*
				 * loopback the packet to a local MAC
				 * client. We force a context switch
				 * if both source and destination MAC
				 * clients are used by IP, i.e.
				 * bypass is set.
				 */
				boolean_t do_switch;

				mac_client_impl_t *dst_mcip =
				    dst_flow_ent->fe_mcip;

				/*
				 * Check if there are promiscuous mode
				 * callbacks defined. This check is
				 * done here in the 'else' case and
				 * not in other cases because this
				 * path is for local loopback
				 * communication which does not go
				 * through MAC_TX(). For paths that go
				 * through MAC_TX(), the promisc_list
				 * check is done inside the MAC_TX()
				 * macro.
				 */
				if (mip->mi_promisc_list != NULL) {
					mac_promisc_dispatch(mip, mp, src_mcip,
					    B_TRUE);
				}

				do_switch = ((src_mcip->mci_state_flags &
				    dst_mcip->mci_state_flags &
				    MCIS_CLIENT_POLL_CAPABLE) != 0);

				mac_hw_emul(&mp, NULL, NULL, MAC_ALL_EMULS);
				if (mp != NULL) {
					(dst_flow_ent->fe_cb_fn)(
					    dst_flow_ent->fe_cb_arg1,
					    dst_flow_ent->fe_cb_arg2,
					    mp, do_switch);
				}

			}
			FLOW_REFRELE(dst_flow_ent);
		} else {
			/*
			 * Unknown destination, send via the underlying
			 * NIC.
			 */
			mp = mac_provider_tx(mip, (mac_ring_handle_t)ring, mp,
			    src_mcip);
			if (mp != NULL) {
				/*
				 * Adjust for the last packet that
				 * could not be transmitted
				 */
				opackets--;
				obytes -= pkt_size;
				mp->b_next = next;
				break;
			}
		}
		mp = next;
	}

done:
	stats->mts_obytes = obytes;
	stats->mts_opackets = opackets;
	stats->mts_oerrors = oerrors;
	return (mp);
}

/*
 * mac_tx_srs_ring_present
 *
 * Returns whether the specified ring is part of the specified SRS.
 */
boolean_t
mac_tx_srs_ring_present(mac_soft_ring_set_t *srs, mac_ring_t *tx_ring)
{
	mac_soft_ring_t *soft_ring;

	if (srs->srs_tx.st_arg2 == tx_ring)
		return (B_TRUE);

	for (uint16_t i = 0; i < srs->srs_soft_ring_count; i++) {
		soft_ring = srs->srs_soft_rings[i];
		if (soft_ring->s_ring_tx_arg2 == tx_ring)
			return (B_TRUE);
	}

	return (B_FALSE);
}

/*
 * mac_tx_srs_get_soft_ring
 *
 * Returns the TX soft ring associated with the given ring, if present.
 */
mac_soft_ring_t *
mac_tx_srs_get_soft_ring(mac_soft_ring_set_t *srs, mac_ring_t *tx_ring)
{
	mac_soft_ring_t	*soft_ring;

	if (srs->srs_tx.st_arg2 == tx_ring)
		return (NULL);

	for (uint16_t i = 0; i < srs->srs_soft_ring_count; i++) {
		soft_ring = srs->srs_soft_rings[i];
		if (soft_ring->s_ring_tx_arg2 == tx_ring)
			return (soft_ring);
	}

	return (NULL);
}

/*
 * mac_tx_srs_wakeup
 *
 * Called when Tx desc become available. Wakeup the appropriate worker
 * thread after resetting the SRS_TX_BLOCKED/S_RING_BLOCK bit in the
 * state field.
 */
void
mac_tx_srs_wakeup(mac_soft_ring_set_t *mac_srs, mac_ring_handle_t ring_h)
{
	mac_ring_t *ring = (mac_ring_t *)ring_h;
	mac_soft_ring_t *sringp;
	mac_srs_tx_t *srs_tx = &mac_srs->srs_tx;

	mutex_enter(&mac_srs->srs_lock);
	/*
	 * srs_tx_ring_count == 0 is the single ring mode case. In
	 * this mode, there will not be Tx soft rings associated
	 * with the SRS.
	 */
	if (!MAC_TX_SOFT_RINGS(mac_srs)) {
		if (srs_tx->st_arg2 == ring &&
		    mac_srs->srs_state & SRS_TX_BLOCKED) {
			mac_srs->srs_state &= ~SRS_TX_BLOCKED;
			srs_tx->st_stat.mts_unblockcnt++;
			cv_signal(&mac_srs->srs_async);
		}
		/*
		 * A wakeup can come before tx_srs_drain() could
		 * grab srs lock and set SRS_TX_BLOCKED. So
		 * always set woken_up flag when we come here.
		 */
		srs_tx->st_woken_up = B_TRUE;
		mutex_exit(&mac_srs->srs_lock);
		return;
	}

	/*
	 * If you are here, it is for FANOUT, BW_FANOUT,
	 * AGGR_MODE or AGGR_BW_MODE case
	 */
	for (uint16_t i = 0; i < mac_srs->srs_soft_ring_count; i++) {
		sringp = mac_srs->srs_soft_rings[i];
		mutex_enter(&sringp->s_ring_lock);
		if (sringp->s_ring_tx_arg2 == ring) {
			if (sringp->s_ring_state & S_RING_BLOCK) {
				sringp->s_ring_state &= ~S_RING_BLOCK;
				sringp->s_st_stat.mts_unblockcnt++;
				cv_signal(&sringp->s_ring_async);
			}
			sringp->s_ring_tx_woken_up = B_TRUE;
		}
		mutex_exit(&sringp->s_ring_lock);
	}
	mutex_exit(&mac_srs->srs_lock);
}

/*
 * Once the driver is done draining, send a MAC_NOTE_TX notification to unleash
 * the blocked clients again.
 */
void
mac_tx_notify(mac_impl_t *mip)
{
	i_mac_notify(mip, MAC_NOTE_TX);
}

/*
 * RX SOFTRING RELATED FUNCTIONS
 *
 * These functions really belong in mac_soft_ring.c and here for
 * a short period.
 */

#define	SOFT_RING_ENQUEUE_CHAIN(ringp, mp, tail, cnt, sz) {		\
	/*								\
	 * Enqueue our mblk chain.					\
	 */								\
	ASSERT(MUTEX_HELD(&(ringp)->s_ring_lock));			\
									\
	if ((ringp)->s_ring_last != NULL)				\
		(ringp)->s_ring_last->b_next = (mp);			\
	else								\
		(ringp)->s_ring_first = (mp);				\
	(ringp)->s_ring_last = (tail);					\
	(ringp)->s_ring_count += (cnt);					\
	ASSERT((ringp)->s_ring_count > 0);				\
	(ringp)->s_ring_size += sz;					\
}

/*
 * Default entry point to deliver a packet chain to a MAC client.
 * If the MAC client has flows, do the classification with these
 * flows as well.
 */
/* ARGSUSED */
void
mac_rx_deliver(void *arg1, mac_resource_handle_t mrh, mblk_t *mp_chain,
    mac_header_info_t *arg3)
{
	mac_client_impl_t *mcip = arg1;

	if (mcip->mci_nvids == 1 &&
	    !(mcip->mci_state_flags & MCIS_STRIP_DISABLE)) {
		/*
		 * If the client has exactly one VID associated with it
		 * and striping of VLAN header is not disabled,
		 * remove the VLAN tag from the packet before
		 * passing it on to the client's receive callback.
		 * Note that this needs to be done after we dispatch
		 * the packet to the promiscuous listeners of the
		 * client, since they expect to see the whole
		 * frame including the VLAN headers.
		 *
		 * The MCIS_STRIP_DISABLE is only issued when sun4v
		 * vsw is in play.
		 */
		mp_chain = mac_strip_vlan_tag_chain(mp_chain);
	}

	/*
	 * Today, we strip pktinfo at the mac->client boundary in the Rx
	 * path. For the rationale, please see the 'Packet Metadata in
	 * MAC' in mac_sched.c,
	 * Strip this information here before delivery to a client, if possible.
	 */
	for (mblk_t *mp = mp_chain; mp != NULL; mp = mp->b_next)
		if (DB_REF(mp) < 2)
			mac_ether_clear_pktinfo(mp);

	mcip->mci_rx_fn(mcip->mci_rx_arg, mrh, mp_chain, B_FALSE);
}

/*
 * Process a chain for a given soft ring. If the number of packets
 * queued in the SRS and its associated soft rings (including this
 * one) is a single packet (tracked by srs_poll_pkt_cnt), then allow the
 * entering thread (interrupt or poll thread) to process the chain
 * inline. This is meant to reduce latency under low load.
 */
void
mac_rx_soft_ring_process(mac_soft_ring_t *ringp, mblk_t *mp_chain, mblk_t *tail,
    int cnt, size_t sz)
{
	mac_direct_rx_t		proc;
	void			*arg1;
	mac_resource_handle_t	arg2;
	mac_soft_ring_set_t	*my_mac_srs = ringp->s_ring_set;
	mac_soft_ring_set_t	*from_mac_srs =
	    (my_mac_srs->srs_complete_parent != NULL) ?
	    my_mac_srs->srs_complete_parent : my_mac_srs;

	ASSERT3P(ringp, !=, NULL);
	ASSERT3P(mp_chain, !=, NULL);
	ASSERT3P(tail, !=, NULL);
	ASSERT(MUTEX_NOT_HELD(&ringp->s_ring_lock));

	mutex_enter(&ringp->s_ring_lock);
	ASSERT3U(ringp->s_ring_state & ST_RING_TX, ==, 0);
	atomic_add_64(&ringp->s_ring_total_inpkt, cnt);
	atomic_add_64(&ringp->s_ring_total_rbytes, sz);
	/*
	 * `sr_poll_pkt_cnt` can be modified by a few other concurrent actors.
	 *
	 * - Another softring reduces this count by clearing its own chain.
	 *
	 * - More packets were enqueued onto this SRS behind us, because we are
	 *   the SRS worker thread.
	 *
	 * In the worst case, this read narrowly misses a slightly lower-latency
	 * processing opportunity, but the ring is arguably still loaded enough
	 * to warrant passing off frames to the softring worker. The packets
	 * will always be handled either way.
	 */
	if ((from_mac_srs->srs_rx.sr_poll_pkt_cnt <= 1) &&
	    !(ringp->s_ring_state & ST_RING_WORKER_ONLY)) {
		/* If on processor or blanking on, then enqueue and return */
		if (ringp->s_ring_state & S_RING_BLANK ||
		    ringp->s_ring_state & S_RING_PROC) {
			SOFT_RING_ENQUEUE_CHAIN(ringp, mp_chain, tail, cnt, sz);
			mutex_exit(&ringp->s_ring_lock);
			return;
		}
		proc = ringp->s_ring_rx_func;
		arg1 = ringp->s_ring_rx_arg1;
		arg2 = ringp->s_ring_rx_arg2;
		/*
		 * See if anything is already queued. If we are the
		 * first packet, do inline processing else queue the
		 * packet and do the drain.
		 */
		if (ringp->s_ring_first == NULL) {
			/*
			 * Fast-path, ok to process and nothing queued.
			 */
			ringp->s_ring_run = curthread;
			ringp->s_ring_state |= (S_RING_PROC);

			mutex_exit(&ringp->s_ring_lock);

			/*
			 * We are the chain of 1 packet so
			 * go through this fast path.
			 */
			ASSERT(mp_chain->b_next == NULL);

			(*proc)(arg1, arg2, mp_chain, NULL);

			ASSERT(MUTEX_NOT_HELD(&ringp->s_ring_lock));
			/*
			 * Update the SRS (or its complete parent's) poll
			 * packet count to make room for more to be enqueued.
			 */
			mac_update_srs_count(from_mac_srs, cnt);

			mutex_enter(&ringp->s_ring_lock);
			ringp->s_ring_run = NULL;
			ringp->s_ring_state &= ~S_RING_PROC;
			if (ringp->s_ring_state & S_RING_CLIENT_WAIT) {
				cv_signal(&ringp->s_ring_client_cv);
			}

			if ((ringp->s_ring_first == NULL) ||
			    (ringp->s_ring_state & S_RING_BLANK)) {
				/*
				 * We processed a single packet inline
				 * and nothing new has arrived or our
				 * receiver doesn't want to receive
				 * any packets. We are done.
				 */
				mutex_exit(&ringp->s_ring_lock);
				return;
			}
		} else {
			SOFT_RING_ENQUEUE_CHAIN(ringp,
			    mp_chain, tail, cnt, sz);
		}

		/*
		 * We are here because either we couldn't do inline
		 * processing (because something was already
		 * queued), or we had a chain of more than one
		 * packet, or something else arrived after we were
		 * done with inline processing.
		 */
		ASSERT(MUTEX_HELD(&ringp->s_ring_lock));
		ASSERT(ringp->s_ring_first != NULL);

		mac_rx_soft_ring_drain(ringp);
		mutex_exit(&ringp->s_ring_lock);
		return;
	} else {
		/* ST_RING_WORKER_ONLY case */
		SOFT_RING_ENQUEUE_CHAIN(ringp, mp_chain, tail, cnt, sz);
		mac_soft_ring_worker_wakeup(ringp);
		mutex_exit(&ringp->s_ring_lock);
	}
}

/*
 * TX SOFTRING RELATED FUNCTIONS
 *
 * These functions really belong in mac_soft_ring.c and here for
 * a short period.
 */

#define	TX_SOFT_RING_ENQUEUE_CHAIN(ringp, mp, tail, cnt, sz) {		\
	ASSERT(MUTEX_HELD(&ringp->s_ring_lock));			\
	ringp->s_ring_state |= S_RING_ENQUEUED;				\
	SOFT_RING_ENQUEUE_CHAIN(ringp, mp_chain, tail, cnt, sz);	\
}

/*
 * mac_tx_sring_queued
 *
 * When we are out of transmit descriptors and we already have a
 * queue that exceeds hiwat (or the client called us with
 * MAC_TX_NO_ENQUEUE or MAC_DROP_ON_NO_DESC flag), return the
 * soft ring pointer as the opaque cookie for the client enable
 * flow control.
 */
static mac_tx_cookie_t
mac_tx_sring_enqueue(mac_soft_ring_t *ringp, mblk_t *mp_chain, uint16_t flag,
    mblk_t **ret_mp)
{
	int cnt;
	size_t sz;
	mblk_t *tail;
	mac_soft_ring_set_t *mac_srs = ringp->s_ring_set;
	mac_tx_cookie_t cookie = 0;
	boolean_t wakeup_worker = B_TRUE;

	ASSERT(MUTEX_HELD(&ringp->s_ring_lock));
	MAC_COUNT_CHAIN(mac_srs, mp_chain, tail, cnt, sz);
	if (flag & MAC_DROP_ON_NO_DESC) {
		mac_drop_chain(mp_chain, "Tx softring no desc");
		/* increment freed stats */
		ringp->s_ring_drops += cnt;
		cookie = (mac_tx_cookie_t)ringp;
	} else {
		if (ringp->s_ring_first != NULL)
			wakeup_worker = B_FALSE;

		if (flag & MAC_TX_NO_ENQUEUE) {
			/*
			 * If QUEUED is not set, queue the packet
			 * and let mac_tx_soft_ring_drain() set
			 * the TX_BLOCKED bit for the reasons
			 * explained above. Otherwise, return the
			 * mblks.
			 */
			if (wakeup_worker) {
				TX_SOFT_RING_ENQUEUE_CHAIN(ringp,
				    mp_chain, tail, cnt, sz);
			} else {
				ringp->s_ring_state |= S_RING_WAKEUP_CLIENT;
				cookie = (mac_tx_cookie_t)ringp;
				*ret_mp = mp_chain;
			}
		} else {
			boolean_t enqueue = B_TRUE;

			if (ringp->s_ring_count > ringp->s_ring_tx_hiwat) {
				/*
				 * flow-controlled. Store ringp in cookie
				 * so that it can be returned as
				 * mac_tx_cookie_t to client
				 */
				ringp->s_ring_state |= S_RING_TX_HIWAT;
				cookie = (mac_tx_cookie_t)ringp;
				ringp->s_ring_hiwat_cnt++;
				if (ringp->s_ring_count >
				    ringp->s_ring_tx_max_q_cnt) {
					/* increment freed stats */
					ringp->s_ring_drops += cnt;
					/*
					 * b_prev may be set to the fanout hint
					 * hence can't use freemsg directly
					 */
					mac_drop_chain(mp_chain,
					    "Tx softring max queue");
					DTRACE_PROBE1(tx_queued_hiwat,
					    mac_soft_ring_t *, ringp);
					enqueue = B_FALSE;
				}
			}
			if (enqueue) {
				TX_SOFT_RING_ENQUEUE_CHAIN(ringp, mp_chain,
				    tail, cnt, sz);
			}
		}
		if (wakeup_worker)
			cv_signal(&ringp->s_ring_async);
	}
	return (cookie);
}


/*
 * mac_tx_soft_ring_process
 *
 * This routine is called when fanning out outgoing traffic among
 * multiple Tx rings.
 * Note that a soft ring is associated with a h/w Tx ring.
 */
mac_tx_cookie_t
mac_tx_soft_ring_process(mac_soft_ring_t *ringp, mblk_t *mp_chain,
    uint16_t flag, mblk_t **ret_mp)
{
	mac_soft_ring_set_t *mac_srs = ringp->s_ring_set;
	int	cnt;
	size_t	sz;
	mblk_t	*tail;
	mac_tx_cookie_t cookie = 0;

	ASSERT(ringp != NULL);
	ASSERT(mp_chain != NULL);
	ASSERT(MUTEX_NOT_HELD(&ringp->s_ring_lock));
	/*
	 * The following modes can come here: SRS_TX_BW_FANOUT,
	 * SRS_TX_FANOUT, SRS_TX_AGGR, SRS_TX_BW_AGGR.
	 */
	ASSERT(MAC_TX_SOFT_RINGS(mac_srs));
	ASSERT(mac_srs->srs_tx.st_mode == SRS_TX_FANOUT ||
	    mac_srs->srs_tx.st_mode == SRS_TX_BW_FANOUT ||
	    mac_srs->srs_tx.st_mode == SRS_TX_AGGR ||
	    mac_srs->srs_tx.st_mode == SRS_TX_BW_AGGR);

	if (ringp->s_ring_state & ST_RING_WORKER_ONLY) {
		/* Serialization mode */

		mutex_enter(&ringp->s_ring_lock);
		if (ringp->s_ring_count > ringp->s_ring_tx_hiwat) {
			cookie = mac_tx_sring_enqueue(ringp, mp_chain,
			    flag, ret_mp);
			mutex_exit(&ringp->s_ring_lock);
			return (cookie);
		}
		MAC_COUNT_CHAIN(mac_srs, mp_chain, tail, cnt, sz);
		TX_SOFT_RING_ENQUEUE_CHAIN(ringp, mp_chain, tail, cnt, sz);
		if (ringp->s_ring_state & (S_RING_BLOCK | S_RING_PROC)) {
			/*
			 * If ring is blocked due to lack of Tx
			 * descs, just return. Worker thread
			 * will get scheduled when Tx desc's
			 * become available.
			 */
			mutex_exit(&ringp->s_ring_lock);
			return (cookie);
		}
		mac_soft_ring_worker_wakeup(ringp);
		mutex_exit(&ringp->s_ring_lock);
		return (cookie);
	} else {
		/* Default fanout mode */
		/*
		 * S_RING_BLOCKED is set when underlying NIC runs
		 * out of Tx descs and messages start getting
		 * queued. It won't get reset until
		 * tx_srs_drain() completely drains out the
		 * messages.
		 */
		mac_tx_stats_t		stats;

		if (ringp->s_ring_state & S_RING_ENQUEUED) {
			/* Tx descs/resources not available */
			mutex_enter(&ringp->s_ring_lock);
			if (ringp->s_ring_state & S_RING_ENQUEUED) {
				cookie = mac_tx_sring_enqueue(ringp, mp_chain,
				    flag, ret_mp);
				mutex_exit(&ringp->s_ring_lock);
				return (cookie);
			}
			/*
			 * While we were computing mblk count, the
			 * flow control condition got relieved.
			 * Continue with the transmission.
			 */
			mutex_exit(&ringp->s_ring_lock);
		}

		mp_chain = mac_tx_send(ringp->s_ring_tx_arg1,
		    ringp->s_ring_tx_arg2, mp_chain, &stats);

		/*
		 * Multiple threads could be here sending packets.
		 * Under such conditions, it is not possible to
		 * automically set S_RING_BLOCKED bit to indicate
		 * out of tx desc condition. To atomically set
		 * this, we queue the returned packet and do
		 * the setting of S_RING_BLOCKED in
		 * mac_tx_soft_ring_drain().
		 */
		if (mp_chain != NULL) {
			mutex_enter(&ringp->s_ring_lock);
			cookie =
			    mac_tx_sring_enqueue(ringp, mp_chain, flag, ret_mp);
			mutex_exit(&ringp->s_ring_lock);
			return (cookie);
		}
		SRS_TX_STATS_UPDATE(mac_srs, &stats);
		SOFTRING_TX_STATS_UPDATE(ringp, &stats);

		return (0);
	}
}

/*
 * Forwards packets from a logical SRS with no softrings to the softrings of
 * another SRS.
 *
 * This function is used in bandwidth limited cases where subflows are
 * concerned:
 *
 *  - Rx: We have a bandwidth limited delegate action with identical CPU
 *    bindings to its parent.
 *
 *  - Tx: A bandwidth limit has been applied to a subflow.
 *
 * Accordingly we always check bandwidth state. In the Tx case we deliver to the
 * target SRS, rather than the softrings due to differences in accounting.
 *
 * As with other BW cases, packets which we take off the SRS need to be taken
 * off our own queue policing limits, and checked against the target's
 * rate limit(s).
 */
void
mac_srs_drain_forward(mac_soft_ring_set_t *srs,
    const mac_soft_ring_set_state_t proc_type)
{
	ASSERT(mac_srs_is_logical(srs));
	ASSERT3U(srs->srs_type & SRST_FORWARD, !=, 0);
	ASSERT(MUTEX_HELD(&srs->srs_lock));
	ASSERT3U(srs->srs_state & SRS_PROC, ==, 0);

	mac_pkt_list_t pkts = { 0 };
	const bool is_tx = mac_srs_is_tx(srs);
	mac_soft_ring_set_t *give_to = srs->srs_give_to;
	ASSERT3P(srs->srs_give_to, !=, NULL);
	ASSERT3B(mac_srs_is_tx(srs->srs_give_to), ==, is_tx);

	srs->srs_state |= (SRS_PROC | proc_type);

	mac_srs_bw_lock(srs);
	if (!mac_srs_bw_try_refresh(srs)) {
		mac_srs_bw_unlock(srs);
		goto done;
	}
	pkts.mpl_head = mac_srs_pick_chain(srs, &pkts.mpl_tail, &pkts.mpl_size,
	    &pkts.mpl_count);
	mac_srs_bw_unlock(srs);

	if (mac_pkt_list_is_empty(&pkts)) {
		goto done;
	}

	mutex_exit(&srs->srs_lock);

	if (is_tx) {
		/*
		 * In the Tx case, we have applied all our bandwidth limits
		 * _except_ that of the underlying client, if one is set.
		 * Delivery here requires that we check for underlying Tx
		 * quiesce like `mac_tx` would impose, to ensure that st_mode is
		 * valid and not about to change.
		 */
		int error = 0;
		mac_tx_percpu_t *mytx;
		const mac_srs_tx_t *srs_tx = &give_to->srs_tx;
		MAC_TX_TRY_HOLD(give_to->srs_mcip, mytx, error);

		if (error == 0) {
			/*
			 * `mac_tx` will have left us a fanout hint in b_prev.
			 * As in other BW fanout cases, we must extract this.
			 * Any packet chains will have been pushed as adjacent
			 * runs with the fanout hint stashed in b_prev.
			 *
			 * This is almost identical to the code used in
			 * `mac_tx_srs_drain` for the BW_FANOUT case.
			 *
			 * As there, we do not set `ret_mp` because packets have
			 * already signed up for being enqueued etc. as part of
			 * bandwidth control.
			 */
			mblk_t *curr = pkts.mpl_head;
			mblk_t *sub_tail = pkts.mpl_head;
			uintptr_t hint = 0;
			while (curr != NULL) {
				hint = (uintptr_t)curr->b_prev;
				if ((uintptr_t)sub_tail->b_prev != hint) {
					const uintptr_t s_hint =
					    (uintptr_t)sub_tail->b_prev;
					sub_tail->b_next = NULL;
					mac_strip_chain_hints(pkts.mpl_head);
					(void) srs_tx->st_func(give_to,
					    pkts.mpl_head, s_hint, 0, NULL);
					pkts.mpl_head = curr;
				}

				sub_tail = curr;
				curr = curr->b_next;
			}

			mac_strip_chain_hints(pkts.mpl_head);
			(void) srs_tx->st_func(give_to, pkts.mpl_head, hint, 0,
			    NULL);

			bzero(&pkts, sizeof (pkts));

			MAC_TX_RELE(give_to->srs_mcip, mytx);
		}

		mutex_enter(&srs->srs_lock);
		if (pkts.mpl_head != NULL) {
			/*
			 * Assume that the quiesce is temporary and
			 * refund/requeue the packets. If it's permanent then
			 * our own SRS cleanup will free packets etc.
			 */
			mac_tx_srs_block(srs, pkts.mpl_head, true);
		}
	} else {
		/*
		 * In the Rx case, all bandwidth limits have been applied.
		 * Go straight to `srs_give_to`'s softrings. This is safe to do
		 * without locking as adjustment of softring count happens
		 * behind Rx quiesce of *all* SRSes in the client.
		 */
		mac_rx_srs_deliver(srs->srs_give_to, &pkts);
		mutex_enter(&srs->srs_lock);
	}

done:
	srs->srs_state &= ~(SRS_PROC | proc_type);
}

bool
mac_pkt_list_is_empty(const mac_pkt_list_t *list)
{
	const bool empty = list->mpl_head == NULL;
	ASSERT3B(empty, ==, list->mpl_tail == NULL);
	ASSERT3B(empty, ==, list->mpl_count == 0);
	/*
	 * One-way implication to leave bandwidth mode out of consideration.
	 */
	IMPLY(empty, list->mpl_size == 0);
	return (empty);
}

void
mac_pkt_list_append_list(mac_pkt_list_t *into, mac_pkt_list_t *from)
{
	if (mac_pkt_list_is_empty(from)) {
		return;
	}

	if (!mac_pkt_list_is_empty(into)) {
		ASSERT3P(into->mpl_tail->b_next, ==, NULL);
		into->mpl_tail->b_next = from->mpl_head;
	} else {
		into->mpl_head = from->mpl_head;
	}
	into->mpl_tail = from->mpl_tail;
	into->mpl_count += from->mpl_count;
	into->mpl_size += from->mpl_size;

	from->mpl_head = NULL;
	from->mpl_tail = NULL;
	from->mpl_count = 0;
	from->mpl_size = 0;
}

void
mac_pkt_list_append_pkt(mac_pkt_list_t *into, mblk_t *mp, const size_t sz)
{
	ASSERT3P(mp, !=, NULL);
	ASSERT3U(sz, ==, msgdsize(mp));

	if (!mac_pkt_list_is_empty(into)) {
		ASSERT3P(into->mpl_tail->b_next, ==, NULL);
		into->mpl_tail->b_next = mp;
	} else {
		into->mpl_head = mp;
	}
	into->mpl_tail = mp;
	into->mpl_size += sz;
	into->mpl_count++;
}

void
mac_pkt_list_append(mac_pkt_list_t *into, mblk_t *mp)
{
	mac_pkt_list_append_pkt(into, mp, msgdsize(mp));
}
