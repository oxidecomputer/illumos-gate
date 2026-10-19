/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2026 Oxide Computer Company
 */

#ifndef _SYS_FCH_ESPI_CTL_H
#define	_SYS_FCH_ESPI_CTL_H

/*
 * User interface to fch_espi(4D), the eSPI controller nexus driver.
 *
 * A controller that the driver owns has a "ctl" minor node, a general control
 * interface for the controller and its target. The ioctls on it are defined
 * here.
 */

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define	FCH_ESPI_IOC		(('e' << 24) | ('s' << 16) | ('p' << 8))

/*
 * FCH_ESPI_IOC_CFG_READ reads one of the target's configuration registers with
 * GET_CONFIGURATION. FCH_ESPI_IOC_CFG_WRITE writes one of its platform-specific
 * registers, those from ESPI_CFG_PLATFORM_START in sys/espi.h, with
 * SET_CONFIGURATION and requires the device to be open for writing.
 */
#define	FCH_ESPI_IOC_CFG_READ	(FCH_ESPI_IOC | 1)
#define	FCH_ESPI_IOC_CFG_WRITE	(FCH_ESPI_IOC | 2)

/*
 * The argument to FCH_ESPI_IOC_CFG_READ and FCH_ESPI_IOC_CFG_WRITE. ec_offset
 * names the register. ec_value is filled in by a read and gives the value for a
 * write.
 */
typedef struct fch_espi_cfg {
	uint32_t	ec_offset;
	uint32_t	ec_value;
} fch_espi_cfg_t;

/*
 * FCH_ESPI_IOC_VW_READ returns the virtual wire groups that the controller
 * captures from the target. ev_count is the number of groups being captured,
 * which is at most FCH_ESPI_VW_CAPTURE_MAX. For each it gives the index of the
 * group and the data byte most recently received for it, which is in the
 * format the eSPI specification gives for a virtual wire group, with the
 * levels of the wires in the low four bits and a valid bit for each in the
 * high four.
 */
#define	FCH_ESPI_IOC_VW_READ	(FCH_ESPI_IOC | 3)

/*
 * The most virtual wire groups that FCH_ESPI_IOC_VW_READ can return. A
 * controller may capture fewer.
 */
#define	FCH_ESPI_VW_CAPTURE_MAX	8

typedef struct fch_espi_vw {
	uint32_t	ev_count;
	uint8_t		ev_index[FCH_ESPI_VW_CAPTURE_MAX];
	uint8_t		ev_data[FCH_ESPI_VW_CAPTURE_MAX];
} fch_espi_vw_t;

#ifdef __cplusplus
}
#endif

#endif /* _SYS_FCH_ESPI_CTL_H */
