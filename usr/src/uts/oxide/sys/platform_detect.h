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

#ifndef	_SYS_PLATFORM_DETECT_H
#define	_SYS_PLATFORM_DETECT_H

#include <sys/types.h>
#include <sys/stdbool.h>
#include <sys/dw_apb_uart.h>
#include <sys/x86_archext.h>
#include <sys/amdzen/fch.h>
#include <sys/io/zen/platform.h>
#include <sys/io/zen/oxio.h>
#include <sys/io/zen/fabric_limits.h>

#ifdef	__cplusplus
extern "C" {
#endif

typedef enum {
	OXIDE_BOARD_UNKNOWN = 0,
	OXIDE_BOARD_GIMLET,
	OXIDE_BOARD_ETHANOLX,
	OXIDE_BOARD_COSMO,
	OXIDE_BOARD_RUBY,
	OXIDE_BOARD_RUBYRED,	/* Ruby + Grapefruit */
	OXIDE_BOARD_METRO,
} oxide_board_t;

typedef enum {
	IPCC_MODE_DISABLED = 0,
	IPCC_MODE_UART1,
	IPCC_MODE_ESPI0,
} oxide_ipcc_mode_t;

typedef enum {
	IPCC_SPINTR_DISABLED = 0,
	IPCC_SPINTR_SP3_AGPIO139,	/* Gimlet */
	IPCC_SPINTR_SP5_AGPIO2,		/* Cosmo */
} oxide_ipcc_spintr_t;

/*
 * The role of each of the FCH's eSPI controllers on a board.
 */
typedef enum {
	/* No target is attached or the controller is not used. */
	OXIDE_ESPI_ROLE_NONE = 0,
	/* Driven directly by the kernel for IPCC. */
	OXIDE_ESPI_ROLE_IPCC,
	/* Driven by the fch_espi(4D) nexus driver. */
	OXIDE_ESPI_ROLE_NEXUS,
} oxide_espi_role_t;

#define	OXIDE_BOARD_BSU_NUM	2
#define	OXIDE_BOARD_NESPI	2

#define	OXIDE_MAX_PERST_GPIOS	4

typedef struct oxide_board_cpuinfo {
	x86_chiprev_t		obc_chiprev;
	const char		*obc_chiprevstr;
	x86_uarchrev_t		obc_uarchrev;
	uint32_t		obc_socket;
	fch_kind_t		obc_fchkind;
} oxide_board_cpuinfo_t;

typedef struct oxide_board_iomux {
	const uint32_t		obp_gpio;
	const uint32_t		obp_iomux;
	const bool		obp_valid;
} oxide_board_iomux_t;

typedef struct oxide_board_data {
	/*
	 * The derived system board type.
	 */
	const oxide_board_t	obd_board;
	/*
	 * The string used for the `mfg-name` system property. This becomes the
	 * name of the system root nexus.
	 */
	const char		*obd_rootnexus;
	/*
	 * A list of PCIe slots corresponding to different boot storage units.
	 */
	const uint16_t		obd_bsu_slot[OXIDE_BOARD_BSU_NUM];
	/*
	 * The mode in which IPCC should operate. This specifies if IPCC should
	 * be disabled (for boards that don't support it) or the transport that
	 * should be used.
	 */
	oxide_ipcc_mode_t	obd_ipccmode;
	/*
	 * Specifies the mechanism by which the IPCC out of band interrupt line
	 * from the SP operates.
	 */
	oxide_ipcc_spintr_t	obd_ipccspintr;
	/*
	 * The role of each eSPI controller, indexed by controller number. A
	 * controller used for IPCC is driven directly by the kernel and the
	 * fch_espi(4D) nexus driver does not take it over. The nexus driver
	 * only configures controllers marked as its own.
	 */
	const oxide_espi_role_t	obd_espi[OXIDE_BOARD_NESPI];
	/*
	 * The size in bytes of the flash attached to the target behind each
	 * eSPI controller, indexed by controller number, or 0 if it is not
	 * known. eSPI provides no way to discover this.
	 */
	const uint64_t		obd_espi_flash_size[OXIDE_BOARD_NESPI];
	/*
	 * Specifies whether the APOB blob should be sent down to the SP over
	 * IPCC. These data can be used for Enhanced Memory Context Restore
	 * (eMCR) to speed up memory training on subsequent boots.
	 */
	bool			obd_ipccemcr;
	/*
	 * Specifies whether the root filesystem should be measured. If enabled,
	 * the verified phase 2 image will have its SHA2-384 digest computed.
	 */
	bool			obd_measure_root;
	/*
	 * The set of system startup options that should be used. This is for
	 * systems that do not support IPCC and replaces the startup options
	 * that would usually be retrieved over that channel.
	 */
	const uint64_t		obd_startupopts;

	/*
	 * Oxide DXIO (oxio) data. These define the I/O structures that are then
	 * transformed into the corresponding form that firmware can understand.
	 * There is one set of engines per I/O die. Effectively this is per
	 * socket as we only support single I/O die platforms. This information
	 * will be transformed into the I/O die structures and should not be
	 * accessed directly outside of the code that sets that up.
	 */
	const oxio_engine_t	*const obd_engines[ZEN_FABRIC_MAX_IO_DIES];
	const size_t		*const obd_nengines[ZEN_FABRIC_MAX_IO_DIES];


	/*
	 * The following structure is populated by oxide_derive_platform() once
	 * it has successfully identified the board.
	 */
	oxide_board_cpuinfo_t	obd_cpuinfo;

	/*
	 * If we have to wiggle a GPIO pin to release devices from PERST,
	 * the specific pins will be listed here.
	 */
	const uint16_t		obd_perst_gpios[OXIDE_MAX_PERST_GPIOS];
	size_t			obd_perst_gpios_len;

	/*
	 * Similarly, oxide_derive_platform() will set this pointer to the
	 * appropriate Zen platform structure.
	 */
	const zen_platform_t	*obd_zen_platform;

	/*
	 * Platform-specific power and current limits. If a platform does not
	 * fill these in then the CPU's fused default is used.
	 */
	const uint32_t		obd_tdp;	/* Thermal design power (W) */
	const uint32_t		obd_ppt;	/* Package Power Tracking (W) */
	const uint32_t		obd_edc;	/* Electrical Design curr (A) */
	const uint32_t		obd_tdc;	/* Thermal design current (A) */

	/*
	 * Some platforms toggle a GPIO in a high-level cyclic as an indication
	 * that they're alive. These settings are ignored if the board does not
	 * enable the watchdog explicitly.
	 */
	oxide_board_iomux_t	obd_wd;
} oxide_board_data_t;

extern const oxide_board_data_t *oxide_board_data;

extern void oxide_derive_platform(void);
extern void oxide_report_platform(void);

static inline const zen_platform_t *
oxide_zen_platform(void)
{
	ASSERT3P(oxide_board_data, !=, NULL);
	return (oxide_board_data->obd_zen_platform);
}

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_PLATFORM_DETECT_H */
