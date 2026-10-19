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

/*
 * FCH eSPI Nexus Driver
 *
 * This driver attaches to the eSPI controllers in the FCH, which appear as
 * children of fch(4D) named fch_espi@<unit>. An eSPI controller talks to a
 * single target over one of up to four channels, and the children of this
 * nexus are the drivers for those channels. This file is the controller side
 * of that.
 *
 * This is a driver for the eSPI controller in AMD's FCH on the oxide platform
 * and not a general eSPI framework. The interface that it provides to its
 * children is independent of the controller, but everything else here is
 * specific to it.
 *
 * Controller Roles
 *
 * Not every controller has a target behind it, and one of them is normally
 * used by the kernel itself to talk to the service processor (IPCC), without
 * going through the DDI at all. The board data defines which is which. A
 * controller with no target does not attach at all. We fail in probe(9E) so
 * that the node remains in the tree without an instance. A controller used
 * for IPCC attaches in passive mode, in which the driver maps the registers
 * and reports on the state of the controller but never issues a command and
 * creates no children. A controller marked for this driver attaches in owner
 * mode and is fully configured and driven from here.
 *
 * NB: sharing the controller with IPCC would take more than the semaphore.
 * The kernel takes that as the same owner as we do and expects to find it
 * free. IPCC's out-of-band traffic arrives through the upstream registers
 * and interrupt status that our command path polls and clears. Resetting or
 * reconfiguring the link would break IPCC and undo what the firmware set up.
 * Perhaps most importantly, IPCC must also work from kmdb and at panic,
 * where it cannot wait for us.
 *
 * Register Access
 *
 * The registers are mapped through the DDI using the reg property that
 * fch(4D) places on our node. The polled eSPI routines in unix only operate
 * on blocks mapped outside the DDI, as required early in boot, and so are
 * not used here.
 *
 * Commands
 *
 * Every command to the target goes through one set of downstream header
 * registers and data FIFO, whatever channel it belongs to. The header
 * registers are programmed, the DNCMD_STATUS bit is set to send the command,
 * and the controller clears that bit and raises the DNCMD interrupt status
 * bit when the command has completed. Errors are reported through other bits
 * of the same interrupt status register, which are cleared before each
 * command so that whatever is found afterwards belongs to it. The command
 * path is serialised by en_lock and polled.
 *
 * Link Initialisation
 *
 * For the controller that the system booted through, the PSP and ABL
 * initialise the link before the OS runs. No firmware does that for the other
 * controllers, so in owner mode this driver performs the initialisation
 * sequence described by the PPR. A target that gives no response to
 * GET_CONFIGURATION is taken to be absent, which the specification does not
 * treat as an error during initialisation.
 *
 * Flash Access Channel
 *
 * We support only target attached flash sharing, in which the flash is
 * behind the target and the controller asks for reads, writes and erases
 * with PUT_FLASH_NP requests. A request is non-posted. The target may answer
 * it in the response phase of the command itself or, more usually, defer it
 * and raise an alert once the completion is ready, whereupon the controller
 * fetches the completion itself with GET_FLASH_C. Either way the completion
 * header is placed in FCH::ITF::ESPI::UP_RXHDR_0 and any data in the upstream
 * FIFO, and DN_TXHDR_0th[PUT_FLASH_NP_TRAN_ACTIVE] remains set until the
 * request has been answered. Only one request is outstanding at a time. The
 * functions exported to the child driver for the channel split larger
 * transfers up so that no request crosses a boundary of the negotiated
 * maximum size.
 *
 * Children
 *
 * The children of this nexus are static and managed with the ndi_static
 * helper. There is one potential child per channel, named for the channel and
 * with the channel number as its unit address, and a child exists on an
 * instance only if the channel was enabled during link initialisation. The
 * child drivers reach the controller through the espi_c_* functions declared in
 * espi_client.h, which find the controller from the child's dev_info_t.
 *
 * Userland Access
 *
 * A controller that we own has a ctl minor node, a general control interface,
 * with ioctls defined in sys/fch_espi_ctl.h. At present they give access to the
 * target's configuration registers, reading any of them and writing those in
 * the platform-specific range from 800h, where a target defines registers of
 * its own.
 */

#include <sys/types.h>
#include <sys/stdbool.h>
#include <sys/conf.h>
#include <sys/ddi.h>
#include <sys/sunddi.h>
#include <sys/sunndi.h>
#include <sys/modctl.h>
#include <sys/devops.h>
#include <sys/cmn_err.h>
#include <sys/systm.h>
#include <sys/ksynch.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/open.h>
#include <sys/cred.h>
#include <sys/zone.h>
#include <sys/sysmacros.h>
#include <sys/cpuvar.h>
#include <sys/x86_archext.h>
#include <sys/platform_detect.h>
#include <sys/ndi_static.h>
#include <sys/espi.h>
#include <sys/fch_espi_ctl.h>
#include <sys/espi_flash.h>
#include <sys/amdzen/mmioreg.h>
#include <sys/amdzen/fch/iomux.h>
#include <sys/io/fch/espi.h>

#include "amdzen_data.h"
#include "espi_client.h"

/*
 * The name of the control minor node of a controller that we own. Its minor
 * number is the instance number.
 */
#define	FCH_ESPI_CTL_MINOR_NAME	"ctl"

/*
 * The controller IRQ line that we map its command completion and error events
 * to. The line is masked, as we poll for both.
 */
#define	FCH_ESPI_IRQ	23

/*
 * The virtual wire groups that we have the controller capture from the target.
 */
static const uint8_t fch_espi_vw_capture[] = {
	ESPI_VW_IDX_SYSEV_WAKE,
	ESPI_VW_IDX_SYSEV_BOOT,
	ESPI_VW_IDX_SYSEV_SCI
};
CTASSERT(ARRAY_SIZE(fch_espi_vw_capture) <= FCH_ESPI_S0_RXVW_NGRPS);
CTASSERT(ARRAY_SIZE(fch_espi_vw_capture) <= FCH_ESPI_VW_CAPTURE_MAX);

/*
 * How we treat a controller. A passive controller belongs to someone else, in
 * practice the kernel's IPCC code, so we look at its registers but never
 * change them or send a command. One that we own is reset and configured by
 * us, and is the only kind that has a control node and children.
 */
typedef enum fch_espi_mode {
	FCH_ESPI_M_PASSIVE,
	FCH_ESPI_M_OWNER
} fch_espi_mode_t;

/*
 * The state of the controller's pins, as last established by fch_espi_iomux().
 */
typedef enum fch_espi_pin_state {
	FCH_ESPI_PINS_UNKNOWN,	/* no pin data for this processor */
	FCH_ESPI_PINS_OK,
	FCH_ESPI_PINS_WRONG
} fch_espi_pin_state_t;

/*
 * Flash access channel parameters negotiated with the target.
 */
typedef struct fch_espi_flash {
	bool		ef_enabled;
	uint32_t	ef_payload;	/* bytes, per write or completion */
	uint32_t	ef_maxread;	/* bytes, per read request */
	uint32_t	ef_erase_sizes;	/* bit n set: 2^n KiB erase supported */
} fch_espi_flash_t;

typedef struct fch_espi {
	dev_info_t		*en_dip;
	uint_t			en_unit;
	oxide_espi_role_t	en_role;
	fch_espi_mode_t		en_mode;
	fch_espi_pin_state_t	en_pins;
	mmio_reg_block_t	en_regs;
	/*
	 * en_lock serialises use of the downstream command path and the
	 * controller configuration that goes with it.
	 */
	kmutex_t		en_lock;
	uint32_t		en_master_cap;
	/*
	 * The remaining members are only valid in owner mode. en_target is set
	 * once a target has answered GET_CONFIGURATION. The register copies
	 * are the target's configuration as last read after initialisation.
	 */
	bool			en_target;
	uint32_t		en_ident;
	uint32_t		en_gen_cap;
	uint32_t		en_chan_cap[ESPI_NCHAN];
	fch_espi_flash_t	en_flash;
	/*
	 * The tag given to the next flash request. Tags are only used to match
	 * completions to requests, and with one request outstanding at a time
	 * any sequence will do.
	 */
	uint8_t			en_flash_tag;
	ndis_t			*en_ndis;
	/*
	 * en_open_lock protects the open state of the ctl minor node, which
	 * exists only in owner mode.
	 */
	kmutex_t		en_open_lock;
	bool			en_open;
	bool			en_excl;
} fch_espi_t;

static void *fch_espi_state;

/*
 * Tunables. fch_espi_force_owner and fch_espi_force_passive are debugging aids.
 * A bit set in the first makes the corresponding controller behave as though
 * the board data marked it for this driver. A bit set in the second makes a
 * controller that the board data gives no role attach passively, so that its
 * state can be examined. The remainder control how long we wait for the
 * controller, and set the fastest link parameters and the largest flash
 * transfers we will negotiate. The flash sizes use the encodings of the
 * target's capability registers.
 *
 * Each wait for the controller polls up to a number of times. The first
 * fch_espi_cmd_spins polls are 10 microseconds apart, as most operations
 * complete quickly, and the rest are fch_espi_cmd_delay_us apart. With the
 * defaults, fch_espi_cmd_retries gives a command about 80 milliseconds. A
 * deferred flash completion takes as long as the flash operation behind it, and
 * the eSPI specification doesn't give a limit for that, so
 * fch_espi_flash_cpl_retries allows it about 5 seconds. That is a little over
 * twice the longest that a NOR flash device typically specifies for erasing a
 * 64 KiB block.
 */
uint_t fch_espi_force_owner = 0;
uint_t fch_espi_force_passive = 0;
uint_t fch_espi_cmd_spins = 20;
uint_t fch_espi_cmd_retries = 100;
uint_t fch_espi_cmd_delay_us = 1000;
uint_t fch_espi_flash_cpl_retries = 5000;
uint_t fch_espi_max_freq = ESPI_REG_GEN_CAP_FREQ_66MHZ;
uint_t fch_espi_max_iomode = ESPI_REG_GEN_CAP_IOMODE_QUAD;
uint_t fch_espi_flash_max_payload = ESPI_REG_CHAN3_CAP_PAYLOAD_256;
uint_t fch_espi_flash_max_read = ESPI_REG_CHAN3_CAP_READ_256;

/*
 * The I/O mux pins that each controller uses, and the pin function that selects
 * the eSPI signal on each. Which pin carries a signal, and as which function,
 * comes from the pin data for the socket in the zen_data module.
 * fch_espi_pins_valid is false if we have no list of signals or no pin data for
 * the socket we are running on.
 */
#define	FCH_ESPI_NPINS	7

typedef struct fch_espi_pin {
	uint32_t	ep_pin;
	uint32_t	ep_func;
} fch_espi_pin_t;

/*
 * The alert signals have the names that the PPR and the SP5 pin data give
 * them.
 */
static const sp5_signal_t fch_espi_sp5_signals[FCH_MAX_ESPI][FCH_ESPI_NPINS] = {
	{
		SP5_SIGNAL_ESPI_CLK0,
		SP5_SIGNAL_ESPI0_ALERT_D1,
		SP5_SIGNAL_ESPI_CS0_L,
		SP5_SIGNAL_ESPI0_DATA0,
		SP5_SIGNAL_ESPI0_DATA1,
		SP5_SIGNAL_ESPI0_DATA2,
		SP5_SIGNAL_ESPI0_DATA3
	},
	{
		SP5_SIGNAL_ESPI_CLK1,
		SP5_SIGNAL_ESPI1_ALERT_D1,
		SP5_SIGNAL_ESPI_CS1_L,
		SP5_SIGNAL_ESPI1_DATA0,
		SP5_SIGNAL_ESPI1_DATA1,
		SP5_SIGNAL_ESPI1_DATA2,
		SP5_SIGNAL_ESPI1_DATA3
	}
};

static fch_espi_pin_t fch_espi_pins[FCH_MAX_ESPI][FCH_ESPI_NPINS];
static bool fch_espi_pins_valid;

static uint32_t
fch_espi_read(const mmio_reg_t reg)
{
	return ((uint32_t)x_ddi_reg_get(reg));
}

static void
fch_espi_write(const mmio_reg_t reg, uint32_t val)
{
	x_ddi_reg_put(reg, val);
}

/*
 * Wait between polls of the controller. The first few waits are short spins,
 * as most operations complete quickly, and the rest are sleeps.
 */
static void
fch_espi_pause(uint_t iter)
{
	if (iter < fch_espi_cmd_spins)
		drv_usecwait(10);
	else
		delay(drv_usectohz(fch_espi_cmd_delay_us));
}

/*
 * The size encodings used for payload and read request sizes throughout the
 * target's channel capability registers. 1 is 64 bytes and each step doubles.
 * 0 is only valid for the target's maximum read request size, where it also
 * means 64 bytes.
 */
static uint32_t
fch_espi_size_bytes(uint32_t code)
{
	return ((code == 0) ? 64 : 32U << code);
}

/*
 * Determine which controller this node represents from its unit address,
 * which fch(4D) assigns from its own definition of the child.
 */
static bool
fch_espi_unit(dev_info_t *dip, uint_t *unitp)
{
	const char *ua = ddi_get_name_addr(dip);
	unsigned long val;
	char *end;

	if (ua == NULL || *ua == '\0' ||
	    ddi_strtoul(ua, &end, 16, &val) != 0 || *end != '\0' ||
	    val >= FCH_MAX_ESPI) {
		return (false);
	}

	*unitp = (uint_t)val;
	return (true);
}

static oxide_espi_role_t
fch_espi_role(uint_t unit)
{
	if ((fch_espi_force_owner & (1U << unit)) != 0)
		return (OXIDE_ESPI_ROLE_NEXUS);

	if (unit >= OXIDE_BOARD_NESPI)
		return (OXIDE_ESPI_ROLE_NONE);

	return (oxide_board_data->obd_espi[unit]);
}

/*
 * Pin Muxing
 *
 * Each controller's signals are multiplexed onto FCH GPIO pins, which must be
 * set to their eSPI function before the controller can be used. For the
 * controller used for IPCC the firmware does this, as the system boots
 * through it. For a controller that this driver owns it does so itself here,
 * since the board's platform data confines itself to what is needed to identify
 * the board and to reach the service processor. In passive mode the pins are
 * only checked. The I/O mux registers belong to another part of the FCH, so
 * this uses the kernel's own mapping of them rather than a DDI mapping.
 */

/*
 * Find the pin that carries a signal and the function that selects it. Only
 * pins in the main I/O mux block are considered, as that is the block that
 * fch_espi_iomux() programs.
 */
static bool
fch_espi_pin_find(const zen_gpio_pindata_t *pins, size_t npins, uint32_t signal,
    fch_espi_pin_t *ep)
{
	for (size_t i = 0; i < npins; i++) {
		const zen_gpio_pindata_t *pin = &pins[i];

		if ((pin->zg_cap & ZEN_GPIO_C_REMOTE) != 0)
			continue;

		for (uint32_t f = 0; f < ARRAY_SIZE(pin->zg_iomux); f++) {
			if (pin->zg_iomux[f] == signal) {
				ep->ep_pin = pin->zg_id;
				ep->ep_func = f;
				return (true);
			}
		}
	}

	return (false);
}

static void
fch_espi_pin_map(void)
{
	const zen_gpio_pindata_t *pins;
	size_t npins;

	if (cpuid_getsockettype(CPU) != X86_SOCKET_SP5)
		return;

	if ((pins = amdzen_data_pininfo(&npins)) == NULL)
		return;

	for (uint_t unit = 0; unit < FCH_MAX_ESPI; unit++) {
		for (uint_t i = 0; i < FCH_ESPI_NPINS; i++) {
			if (!fch_espi_pin_find(pins, npins,
			    fch_espi_sp5_signals[unit][i],
			    &fch_espi_pins[unit][i])) {
				return;
			}
		}
	}

	fch_espi_pins_valid = true;
}

static fch_espi_pin_state_t
fch_espi_iomux(fch_espi_t *en, bool set)
{
	mmio_reg_block_t block;
	fch_espi_pin_state_t res = FCH_ESPI_PINS_OK;

	if (!fch_espi_pins_valid) {
		dev_err(en->en_dip, CE_WARN, "!no I/O mux pin data for this "
		    "socket, assuming the pins are muxed for eSPI");
		en->en_pins = FCH_ESPI_PINS_UNKNOWN;
		return (en->en_pins);
	}

	block = fch_iomux_mmio_block();

	for (uint_t i = 0; i < FCH_ESPI_NPINS; i++) {
		const fch_espi_pin_t *ep = &fch_espi_pins[en->en_unit][i];
		const mmio_reg_t reg = FCH_IOMUX_IOMUX_MMIO(block, ep->ep_pin);
		uint32_t val = mmio_reg_read(reg);

		if (FCH_IOMUX_IOMUX_GET_AF(val) == ep->ep_func)
			continue;

		if (set) {
			dev_err(en->en_dip, CE_NOTE, "?AGPIO%u was muxed to "
			    "function %u, selecting eSPI (%u)", ep->ep_pin,
			    FCH_IOMUX_IOMUX_GET_AF(val), ep->ep_func);
			mmio_reg_write(reg,
			    FCH_IOMUX_IOMUX_SET_AF(val, ep->ep_func));
			val = mmio_reg_read(reg);
			if (FCH_IOMUX_IOMUX_GET_AF(val) == ep->ep_func)
				continue;
		}

		dev_err(en->en_dip, CE_WARN,
		    "!AGPIO%u is muxed to function %u, not eSPI (%u)",
		    ep->ep_pin, FCH_IOMUX_IOMUX_GET_AF(val), ep->ep_func);
		res = FCH_ESPI_PINS_WRONG;
	}

	mmio_reg_block_unmap(&block);
	en->en_pins = res;
	return (res);
}

/*
 * Semaphore
 *
 * FCH::ITF::ESPI::SEMAPHORE_MISC_CONTROL_REG0 arbitrates use of the controller
 * between the PSP, the SMU firmware and software on the host. We take owner 2,
 * one of the two reserved for the host, around each sequence of commands.
 *
 * To take the semaphore we wait until no owner has it, then set our request
 * bit and check that our status bit follows. To give it up we set our clear
 * bit, wait for the status bit to drop and then return the request and clear
 * bits to zero. The PPR requires a byte enable on every write so that one
 * owner cannot affect another's fields, so we write only the byte with the
 * two host owners in it.
 */

/*
 * Withdraw our request for the semaphore. This is the release sequence, and
 * it is also used to back out a request that didn't end up being granted so
 * that it is not left set.
 */
static void
fch_espi_sem_clear(fch_espi_t *en)
{
	const mmio_reg_t reg =
	    FCH_ESPI_SEM_MISC_CTL_REG0_X86_MMIO(en->en_regs);
	uint8_t val = (uint8_t)fch_espi_read(reg);

	ASSERT(MUTEX_HELD(&en->en_lock));

	val = FCH_ESPI_SEM_MISC_CTL_REG0_X86_SET_SW2_OWN_CLR(val, 1);
	fch_espi_write(reg, val);

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		val = (uint8_t)fch_espi_read(reg);
		if (FCH_ESPI_SEM_MISC_CTL_REG0_X86_GET_SW2_OWN_STAT(val) == 0)
			break;
		fch_espi_pause(i);
	}

	if (FCH_ESPI_SEM_MISC_CTL_REG0_X86_GET_SW2_OWN_STAT(val) != 0) {
		dev_err(en->en_dip, CE_WARN, "semaphore did not release");
		return;
	}

	val = FCH_ESPI_SEM_MISC_CTL_REG0_X86_SET_SW2_OWN_CLR(val, 0);
	val = FCH_ESPI_SEM_MISC_CTL_REG0_X86_SET_SW2_OWN_SET(val, 0);
	fch_espi_write(reg, val);
}

static int
fch_espi_sem_acquire(fch_espi_t *en)
{
	const mmio_reg_t reg = FCH_ESPI_SEM_MISC_CTL_REG0_MMIO(en->en_regs);
	const mmio_reg_t oreg =
	    FCH_ESPI_SEM_MISC_CTL_REG0_X86_MMIO(en->en_regs);

	ASSERT(MUTEX_HELD(&en->en_lock));

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		const uint32_t val = fch_espi_read(reg);

		if (FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW4_USER_ID(val) == 0 &&
		    FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW0_OWN_STAT(val) == 0 &&
		    FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW1_OWN_STAT(val) == 0 &&
		    FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW2_OWN_STAT(val) == 0 &&
		    FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW3_OWN_STAT(val) == 0) {
			uint8_t own = (uint8_t)fch_espi_read(oreg);

			own = FCH_ESPI_SEM_MISC_CTL_REG0_X86_SET_SW2_OWN_SET(
			    own, 1);
			own = FCH_ESPI_SEM_MISC_CTL_REG0_X86_SET_SW2_OWN_CLR(
			    own, 0);
			fch_espi_write(oreg, own);

			own = (uint8_t)fch_espi_read(oreg);
			if (FCH_ESPI_SEM_MISC_CTL_REG0_X86_GET_SW2_OWN_STAT(
			    own) == 1) {
				return (0);
			}

			fch_espi_sem_clear(en);
		}

		fch_espi_pause(i);
	}

	return (EBUSY);
}

static void
fch_espi_sem_release(fch_espi_t *en)
{
	const mmio_reg_t reg = FCH_ESPI_SEM_MISC_CTL_REG0_MMIO(en->en_regs);
	const uint32_t val = fch_espi_read(reg);

	ASSERT(MUTEX_HELD(&en->en_lock));
	VERIFY3U(FCH_ESPI_SEM_MISC_CTL_REG0_GET_SW2_OWN_STAT(val), ==, 1);

	fch_espi_sem_clear(en);
}

/*
 * Command Path
 */

/*
 * Convert the interrupt status register into an error for the command that was
 * just issued. The entries are in descending order of significance and the
 * first that has an error against it is used. A target that does not respond
 * at all is reported as ENODEV, which the initialisation code uses to tell an
 * absent target from a broken one.
 */
static int
fch_espi_intsts_error(uint32_t r)
{
	const struct {
		bool set;
		int errnum;
	} map[] = {
		{ FCH_ESPI_S0_INT_STS_GET_WDG_TO(r),		ETIMEDOUT },
		{ FCH_ESPI_S0_INT_STS_GET_MST_ABORT(r),		ECONNABORTED },
		{ FCH_ESPI_S0_INT_STS_GET_UPFIFO_WDG_TO(r),	ETIMEDOUT },

		/*
		 * These all indicate protocol errors. Either we have sent
		 * invalid data or the target has.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_PROTOERR(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_ILL_LEN(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_ILL_TAG(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_USF_CPL(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_UNK_CYC(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_UNK_RSP(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_CRC_ERR(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_WAIT_TMT(r),		EPROTO },
		{ FCH_ESPI_S0_INT_STS_GET_BUS_ERR(r),		EPROTO },

		/*
		 * These are also protocol errors. The target has sent a packet
		 * that is larger than the controller can receive.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_RXFLASH_OFLOW(r),	EOVERFLOW },
		{ FCH_ESPI_S0_INT_STS_GET_RXMSG_OFLOW(r),	EOVERFLOW },
		{ FCH_ESPI_S0_INT_STS_GET_RXOOB_OFLOW(r),	EOVERFLOW },

		/*
		 * There was no response when one was expected. This is how a
		 * controller with no target behind it is told from a target
		 * that is misbehaving. kespi reports it as ETIMEDOUT, as it
		 * only talks to a target that is known to be there.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_NO_RSP(r),		ENODEV },

		/*
		 * The target has sent a fatal error message.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_FATAL_ERR(r),		EPROTO },

		/*
		 * The target has sent a non-fatal error message. This does not
		 * affect its ability to process the command it received.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_NFATAL_ERR(r),	0 },

		/*
		 * These report completions and received data and are not
		 * errors.
		 */
		{ FCH_ESPI_S0_INT_STS_GET_RXVW_G3(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_RXVW_G2(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_RXVW_G1(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_RXVW_G0(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_FLASHREQ(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_RXOOB(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_RXMSG(r),		0 },
		{ FCH_ESPI_S0_INT_STS_GET_DNCMD(r),		0 },
	};

	for (uint_t i = 0; i < ARRAY_SIZE(map); i++) {
		if (map[i].set && map[i].errnum != 0)
			return (map[i].errnum);
	}

	return (0);
}

/*
 * Clear the error and command completion bits of the interrupt status register
 * so that what we find after the next command belongs to it. The bits that
 * announce received data (RXOOB, RXMSG, RXVW, FLASHREQ) are not cleared, as
 * they belong to the channels that use them. An overflow caused by a packet
 * that we didn't ask for would be cleared here and lost. These packets would
 * only come from the OOB and peripheral channels, neither of which is ever
 * enabled.
 */
static void
fch_espi_intsts_clear(fch_espi_t *en)
{
	uint32_t val = 0;

	/*
	 * DNCMD is set when a command has been sent, and fch_espi_cmd_submit()
	 * waits for it. It stays set until it is cleared, so it must be
	 * cleared before each command or the wait would be satisfied by the
	 * command before.
	 */
	val = FCH_ESPI_S0_INT_STS_CLEAR_DNCMD(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_WDG_TO(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_MST_ABORT(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_UPFIFO_WDG_TO(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_PROTOERR(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_RXFLASH_OFLOW(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_RXMSG_OFLOW(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_RXOOB_OFLOW(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_ILL_LEN(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_ILL_TAG(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_USF_CPL(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_UNK_CYC(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_UNK_RSP(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_NFATAL_ERR(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_FATAL_ERR(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_NO_RSP(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_CRC_ERR(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_WAIT_TMT(val);
	val = FCH_ESPI_S0_INT_STS_CLEAR_BUS_ERR(val);

	fch_espi_write(FCH_ESPI_S0_INT_STS_MMIO(en->en_regs), val);
}

/*
 * Wait for the downstream command path to be free, as indicated by
 * DN_TXHDR_0th[DNCMD_STATUS] being clear.
 */
static int
fch_espi_cmd_wait_idle(fch_espi_t *en)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);

	ASSERT(MUTEX_HELD(&en->en_lock));

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		const uint32_t val = fch_espi_read(hdr0);

		if (FCH_ESPI_DN_TXHDR0_GET_DNCMD_STATUS(val) == 0)
			return (0);
		fch_espi_pause(i);
	}

	return (ETIMEDOUT);
}

/*
 * Send a command once its header registers and data have been programmed, and
 * wait for it to complete. hdr0 is the value already written to DN_TXHDR_0th,
 * which is written again with DNCMD_STATUS set to start the command. An
 * in-band reset has no response phase, so for it the no-response indication
 * is not treated as an error.
 */
static int
fch_espi_cmd_submit(fch_espi_t *en, uint32_t hdr0, bool response)
{
	const mmio_reg_t hdr0r = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t ists = FCH_ESPI_S0_INT_STS_MMIO(en->en_regs);
	uint32_t val = 0;

	ASSERT(MUTEX_HELD(&en->en_lock));

	fch_espi_write(hdr0r, FCH_ESPI_DN_TXHDR0_SET_DNCMD_STATUS(hdr0, 1));

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		int err;

		val = fch_espi_read(ists);
		if (FCH_ESPI_S0_INT_STS_GET_DNCMD(val) == 1)
			break;

		err = fch_espi_intsts_error(val);
		if (err == ENODEV && !response)
			err = 0;
		if (err != 0)
			return (err);

		fch_espi_pause(i);
	}

	if (FCH_ESPI_S0_INT_STS_GET_DNCMD(val) != 1)
		return (ETIMEDOUT);

	/*
	 * An error may have been recorded in the same pass as the completion.
	 */
	if (response) {
		int err = fch_espi_intsts_error(val);

		if (err != 0)
			return (err);
	}

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		val = fch_espi_read(hdr0r);
		if (FCH_ESPI_DN_TXHDR0_GET_DNCMD_STATUS(val) == 0)
			return (0);
		fch_espi_pause(i);
	}

	return (ETIMEDOUT);
}

/*
 * Build DN_TXHDR_0th for a GET_CONFIGURATION or SET_CONFIGURATION of the given
 * target register. The register address is split across HDATA0 and HDATA1 and
 * HDATA2 is reserved.
 */
static uint32_t
fch_espi_cfg_hdr0(uint32_t type, uint16_t reg)
{
	uint32_t val = 0;

	val = FCH_ESPI_DN_TXHDR0_SET_DNCMD_TYPE(val, type);
	val = FCH_ESPI_DN_TXHDR0_SET_HDATA0(val, bitx16(reg, 11, 8));
	val = FCH_ESPI_DN_TXHDR0_SET_HDATA1(val, bitx16(reg, 7, 0));
	val = FCH_ESPI_DN_TXHDR0_SET_HDATA2(val, 0);

	return (val);
}

static bool
fch_espi_cfg_reg_valid(uint16_t reg)
{
	/*
	 * Configuration registers are 32 bits wide and the address space is 12
	 * bits.
	 */
	return ((reg & 0x3) == 0 && (reg >> 12) == 0);
}

static int
fch_espi_cfg_get(fch_espi_t *en, uint16_t reg, uint32_t *valp)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t hdr1 = FCH_ESPI_DN_TXHDR1_MMIO(en->en_regs);
	uint32_t val0;
	int ret;

	if (!fch_espi_cfg_reg_valid(reg))
		return (EINVAL);

	if ((ret = fch_espi_cmd_wait_idle(en)) != 0)
		return (ret);

	fch_espi_intsts_clear(en);
	val0 = fch_espi_cfg_hdr0(FCH_ESPI_DN_TXHDR0_TYPE_GETCONF, reg);
	fch_espi_write(hdr0, val0);
	/*
	 * The PPR recommends clearing the register that will receive the value
	 * before each GET_CONFIGURATION.
	 */
	fch_espi_write(hdr1, 0);

	if ((ret = fch_espi_cmd_submit(en, val0, true)) != 0)
		return (ret);

	*valp = fch_espi_read(hdr1);
	return (0);
}

static int
fch_espi_cfg_set(fch_espi_t *en, uint16_t reg, uint32_t val)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t hdr1 = FCH_ESPI_DN_TXHDR1_MMIO(en->en_regs);
	uint32_t val0;
	int ret;

	if (!fch_espi_cfg_reg_valid(reg))
		return (EINVAL);

	if ((ret = fch_espi_cmd_wait_idle(en)) != 0)
		return (ret);

	fch_espi_intsts_clear(en);
	val0 = fch_espi_cfg_hdr0(FCH_ESPI_DN_TXHDR0_TYPE_SETCONF, reg);
	fch_espi_write(hdr0, val0);
	fch_espi_write(hdr1, val);

	return (fch_espi_cmd_submit(en, val0, true));
}

/*
 * Read a target configuration register until the predicate is satisfied.
 */
typedef bool (*fch_espi_cfg_pred_f)(uint32_t);

static int
fch_espi_cfg_wait(fch_espi_t *en, uint16_t reg, fch_espi_cfg_pred_f pred,
    uint32_t *valp)
{
	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		int ret;

		if ((ret = fch_espi_cfg_get(en, reg, valp)) != 0)
			return (ret);
		if (pred(*valp))
			return (0);
		fch_espi_pause(i);
	}

	return (ETIMEDOUT);
}

static bool
fch_espi_chan1_ready(uint32_t val)
{
	return (ESPI_REG_CHAN1_CAP_GET_EN(val) == 1 &&
	    ESPI_REG_CHAN1_CAP_GET_READY(val) == 1);
}

static bool
fch_espi_chan3_ready(uint32_t val)
{
	return (ESPI_REG_CHAN3_CAP_GET_EN(val) == 1 &&
	    ESPI_REG_CHAN3_CAP_GET_READY(val) == 1);
}

/*
 * Send a single virtual wire group to the target. The data FIFO receives the
 * index byte followed by the data byte, and HDATA0 is set to the number of
 * groups minus one.
 */
static int
fch_espi_vw_put(fch_espi_t *en, uint8_t index, uint8_t data)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t hdr1 = FCH_ESPI_DN_TXHDR1_MMIO(en->en_regs);
	const mmio_reg_t hdr2 = FCH_ESPI_DN_TXHDR2_MMIO(en->en_regs);
	const mmio_reg_t txd = FCH_ESPI_DN_TXDATA_PORT_MMIO(en->en_regs);
	uint32_t val0;
	int ret;

	if ((ret = fch_espi_cmd_wait_idle(en)) != 0)
		return (ret);

	fch_espi_intsts_clear(en);
	val0 = FCH_ESPI_DN_TXHDR0_SET_DNCMD_TYPE(0, FCH_ESPI_DN_TXHDR0_TYPE_VW);
	val0 = FCH_ESPI_DN_TXHDR0_SET_HDATA0(val0, 0);
	fch_espi_write(hdr0, val0);
	fch_espi_write(hdr1, 0);
	fch_espi_write(hdr2, 0);
	fch_espi_write(txd, (uint32_t)index | ((uint32_t)data << 8));

	return (fch_espi_cmd_submit(en, val0, true));
}

/*
 * Reset the target in band. The PPR's sequence for this sets the clock to its
 * lowest rate, 16.7 MHz, before sending the reset. Afterwards both ends are
 * back at the link defaults of single I/O at 20 MHz without CRC, so the
 * controller's configuration is set to match. The target's general
 * capabilities register is the only one that the reset affects.
 */
static int
fch_espi_inband_reset(fch_espi_t *en)
{
	const mmio_reg_t cfgr = FCH_ESPI_S0_CONFIG_MMIO(en->en_regs);
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t hdr1 = FCH_ESPI_DN_TXHDR1_MMIO(en->en_regs);
	const mmio_reg_t hdr2 = FCH_ESPI_DN_TXHDR2_MMIO(en->en_regs);
	uint32_t cfg, val0;
	int ret;

	if ((ret = fch_espi_cmd_wait_idle(en)) != 0)
		return (ret);

	cfg = fch_espi_read(cfgr);
	cfg = FCH_ESPI_S0_CONFIG_SET_CLK_FREQ_SEL(cfg,
	    FCH_ESPI_S0_CONFIG_CLK_FREQ_16MHZ);
	fch_espi_write(cfgr, cfg);

	fch_espi_intsts_clear(en);
	val0 = FCH_ESPI_DN_TXHDR0_SET_DNCMD_TYPE(0,
	    FCH_ESPI_DN_TXHDR0_TYPE_RESET);
	fch_espi_write(hdr0, val0);
	fch_espi_write(hdr1, 0);
	fch_espi_write(hdr2, 0);

	ret = fch_espi_cmd_submit(en, val0, false);

	cfg = fch_espi_read(cfgr);
	cfg = FCH_ESPI_S0_CONFIG_SET_CLK_FREQ_SEL(cfg,
	    FCH_ESPI_S0_CONFIG_CLK_FREQ_20MHZ);
	cfg = FCH_ESPI_S0_CONFIG_SET_IO_MODE_SEL(cfg,
	    FCH_ESPI_S0_CONFIG_IO_MODE_SINGLE);
	cfg = FCH_ESPI_S0_CONFIG_SET_CRC_CHECK_EN(cfg, 0);
	fch_espi_write(cfgr, cfg);

	return (ret);
}

/*
 * Link Initialisation
 */

/*
 * Clear the system event virtual wire state.
 */
static void
fch_espi_rxvw_clear(fch_espi_t *en)
{
	const mmio_reg_t reg = FCH_ESPI_S0_RXVW_MMIO(en->en_regs);
	uint32_t val = 0;

	ASSERT(MUTEX_HELD(&en->en_lock));

	(void) fch_espi_read(reg);

	val = FCH_ESPI_S0_RXVW_CLEAR_CPUTEMP_REQ(val);
	val = FCH_ESPI_S0_RXVW_CLEAR_RTCTIME_REQ(val);
	val = FCH_ESPI_S0_RXVW_CLEAR_HOST_RST_ACK(val);
	val = FCH_ESPI_S0_RXVW_SET_RCIN_B(val, 1);
	val = FCH_ESPI_S0_RXVW_SET_SMI_B(val, 1);
	val = FCH_ESPI_S0_RXVW_SET_SCI_B(val, 1);
	val = FCH_ESPI_S0_RXVW_CLEAR_ERROR_NONFATAL(val);
	val = FCH_ESPI_S0_RXVW_CLEAR_ERROR_FATAL(val);
	val = FCH_ESPI_S0_RXVW_SET_PME_B(val, 1);
	val = FCH_ESPI_S0_RXVW_SET_WAKE_B(val, 1);
	val = FCH_ESPI_S0_RXVW_CLEAR_OOB_RST_ACK(val);
	/*
	 * The reserved bits are included here so that the write matches the
	 * value specified in the PPR.
	 */
	val = bitset32(val, 29, 20, 0x3ff);
	val = bitset32(val, 9, 9, 1);

	fch_espi_write(reg, val);
}

/*
 * Reset the controller with GLOBAL_CONTROL_1[SW_RST]. This returns its state
 * machines to idle, flushes any outstanding request and returns its
 * configuration registers to their defaults. The PPR does not say so, but a
 * semaphore that is held is released by the reset. It is the only way to
 * recover a controller with a downstream command that never completes. The bit
 * does not clear itself and the controller ignores writes while it is set. The
 * PPR does not say how long it must be held. The time used here is arbitrary,
 * but is well over a hundred cycles of the slowest eSPI clock.
 */
static void
fch_espi_ctrl_reset(fch_espi_t *en)
{
	const mmio_reg_t reg = FCH_ESPI_GLOBAL_CTL1_MMIO(en->en_regs);
	uint32_t val;

	ASSERT(MUTEX_HELD(&en->en_lock));
	VERIFY3U(en->en_mode, ==, FCH_ESPI_M_OWNER);

	val = fch_espi_read(reg);
	fch_espi_write(reg, FCH_ESPI_GLOBAL_CTL1_SET_SW_RST(val, 1));
	drv_usecwait(10);
	val = fch_espi_read(reg);
	fch_espi_write(reg, FCH_ESPI_GLOBAL_CTL1_SET_SW_RST(val, 0));
}

/*
 * Program the controller's own settings which do not involve the target.
 */
static void
fch_espi_ctrl_init(fch_espi_t *en)
{
	mmio_reg_t reg;
	uint32_t val;

	ASSERT(MUTEX_HELD(&en->en_lock));

	/* Clear any virtual wire state left from before we were here */
	fch_espi_rxvw_clear(en);

	/*
	 * Enable the watchdog on downstream transactions and the wait state
	 * limit. The watchdog count is set to its maximum, as recommended by
	 * the PPR when flash erases will be issued.
	 */
	reg = FCH_ESPI_GLOBAL_CTL0_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_GLOBAL_CTL0_SET_WDG_EN(val, 1);
	val = FCH_ESPI_GLOBAL_CTL0_SET_WDG_CNT(val, 0xffff);
	val = FCH_ESPI_GLOBAL_CTL0_SET_WAIT_CHKEN(val, 1);
	val = FCH_ESPI_GLOBAL_CTL0_SET_WAIT_CNT(val, 0x3f);
	fch_espi_write(reg, val);

	/*
	 * Errors are routed to SMI by default. We poll for them and do not
	 * want SMIs, so route them to the same IRQ line as command completion.
	 * The eSPI IRQ lines are masked in FCH::PM::ESPIINTRCTRL until we
	 * come to use interrupts.
	 */
	reg = FCH_ESPI_GLOBAL_CTL1_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_GLOBAL_CTL1_SET_ERR_INT_MAP(val,
	    FCH_ESPI_GLOBAL_CTL1_INT_MAP_IRQ(FCH_ESPI_IRQ));
	val = FCH_ESPI_GLOBAL_CTL1_SET_RGCMD_INT_MAP(val,
	    FCH_ESPI_GLOBAL_CTL1_INT_MAP_IRQ(FCH_ESPI_IRQ));
	val = FCH_ESPI_GLOBAL_CTL1_SET_ALERT_ENABLE(val, 0);
	val = FCH_ESPI_GLOBAL_CTL1_SET_BUS_MASTER_EN(val, 0);
	fch_espi_write(reg, val);

	/*
	 * Capture the three groups of system event virtual wires that a target
	 * sends, so that their state can be read from SLAVE0_RXVW_DATA. The
	 * controller can capture a fourth group but the remaining system
	 * event group, index 7, is sent by the controller and not the target,
	 * so that slot is left disabled.
	 */
	reg = FCH_ESPI_S0_RXVW_INDEX_MMIO(en->en_regs);
	val = 0;
	for (uint_t i = 0; i < ARRAY_SIZE(fch_espi_vw_capture); i++) {
		val = FCH_ESPI_S0_RXVW_INDEX_SET_GRP(val, i,
		    fch_espi_vw_capture[i]);
	}
	fch_espi_write(reg, val);

	reg = FCH_ESPI_S0_RXVW_MISC_CNTL_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	for (uint_t i = 0; i < FCH_ESPI_S0_RXVW_NGRPS; i++) {
		val = FCH_ESPI_S0_RXVW_MISC_CNTL_SET_GRP_EN(val, i,
		    (i < ARRAY_SIZE(fch_espi_vw_capture)) ? 1 : 0);
	}
	fch_espi_write(reg, val);

	/*
	 * Our targets signal alerts in band on I/O[1], with no channel enabled
	 * until the link has been configured. The peripheral channel is not
	 * used from the host at all.
	 */
	reg = FCH_ESPI_S0_CONFIG_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_S0_CONFIG_SET_ALERT_MODE_SEL(val,
	    FCH_ESPI_S0_CONFIG_ALERT_MODE_IO1);
	val = FCH_ESPI_S0_CONFIG_SET_PR_EN(val, 0);
	val = FCH_ESPI_S0_CONFIG_SET_VW_EN(val, 0);
	val = FCH_ESPI_S0_CONFIG_SET_OOB_EN(val, 0);
	val = FCH_ESPI_S0_CONFIG_SET_FLASH_EN(val, 0);
	fch_espi_write(reg, val);
}

/*
 * Find out whether there is a target and that it implements a version of the
 * specification we understand.
 */
static int
fch_espi_target_identify(fch_espi_t *en)
{
	int ret;

	ret = fch_espi_cfg_get(en, ESPI_REG_IDENT, &en->en_ident);
	if (ret != 0)
		return (ret);

	if (ESPI_REG_IDENT_GET_VERSION(en->en_ident) !=
	    ESPI_REG_IDENT_VERSION_1X) {
		dev_err(en->en_dip, CE_WARN,
		    "target implements eSPI version %u which is not supported",
		    ESPI_REG_IDENT_GET_VERSION(en->en_ident));
		return (ENOTSUP);
	}

	en->en_target = true;
	return (0);
}

/*
 * Negotiate the I/O mode, clock frequency and CRC use. The target's general
 * capabilities register is written first and the controller's SLAVE0_CONFIG
 * register is then set to match, as the new target settings only take effect
 * once its response to the SET_CONFIGURATION has been sent. The encodings of
 * the I/O mode and frequency fields are the same on both sides. The
 * controller's I/O mode support field is taken to use the target's encoding
 * too, which is consistent with the value documented for Turin.
 */
static int
fch_espi_link_configure(fch_espi_t *en)
{
	const mmio_reg_t cfgr = FCH_ESPI_S0_CONFIG_MMIO(en->en_regs);
	uint32_t cap, sup, iomode, freq, crc, cfg;
	int ret;

	if ((ret = fch_espi_cfg_get(en, ESPI_REG_GEN_CAP, &cap)) != 0)
		return (ret);

	/*
	 * The PPR gives no encoding of its own for the I/O modes that the
	 * controller supports, which we take to be the same as the target's.
	 */
	sup = ESPI_REG_GEN_CAP_GET_IOMODE_SUP(cap) &
	    FCH_ESPI_MASTER_CAP_GET_IOMODE(en->en_master_cap);
	iomode = ESPI_REG_GEN_CAP_IOMODE_SINGLE;
	if (fch_espi_max_iomode >= ESPI_REG_GEN_CAP_IOMODE_QUAD &&
	    (sup & ESPI_REG_GEN_CAP_IOMODE_SUP_QUAD) != 0) {
		iomode = ESPI_REG_GEN_CAP_IOMODE_QUAD;
	} else if (fch_espi_max_iomode >= ESPI_REG_GEN_CAP_IOMODE_DUAL &&
	    (sup & ESPI_REG_GEN_CAP_IOMODE_SUP_DUAL) != 0) {
		iomode = ESPI_REG_GEN_CAP_IOMODE_DUAL;
	}

	freq = MIN(ESPI_REG_GEN_CAP_GET_FREQ_SUP(cap),
	    FCH_ESPI_MASTER_CAP_GET_CLKFREQ(en->en_master_cap));
	freq = MIN(freq, fch_espi_max_freq);

	crc = FCH_ESPI_MASTER_CAP_GET_CRC(en->en_master_cap);

	cap = ESPI_REG_GEN_CAP_SET_IOMODE(cap, iomode);
	cap = ESPI_REG_GEN_CAP_SET_FREQ(cap, freq);
	cap = ESPI_REG_GEN_CAP_SET_CRC_EN(cap, crc);
	cap = ESPI_REG_GEN_CAP_SET_ALERTMODE(cap,
	    ESPI_REG_GEN_CAP_ALERTMODE_IO);

	if ((ret = fch_espi_cfg_set(en, ESPI_REG_GEN_CAP, cap)) != 0)
		return (ret);

	cfg = fch_espi_read(cfgr);
	cfg = FCH_ESPI_S0_CONFIG_SET_IO_MODE_SEL(cfg, iomode);
	cfg = FCH_ESPI_S0_CONFIG_SET_CLK_FREQ_SEL(cfg, freq);
	cfg = FCH_ESPI_S0_CONFIG_SET_CRC_CHECK_EN(cfg, crc);
	fch_espi_write(cfgr, cfg);

	/*
	 * Read the register back over the newly configured link. That shows
	 * that the link works and that the target took the settings.
	 */
	if ((ret = fch_espi_cfg_get(en, ESPI_REG_GEN_CAP,
	    &en->en_gen_cap)) != 0) {
		return (ret);
	}

	if (ESPI_REG_GEN_CAP_GET_IOMODE(en->en_gen_cap) != iomode ||
	    ESPI_REG_GEN_CAP_GET_FREQ(en->en_gen_cap) != freq ||
	    ESPI_REG_GEN_CAP_GET_CRC_EN(en->en_gen_cap) != crc) {
		dev_err(en->en_dip, CE_WARN, "target did not accept link "
		    "configuration, general capabilities are 0x%x",
		    en->en_gen_cap);
		return (EIO);
	}

	return (0);
}

/*
 * Enable the virtual wire channel and tell the target that the platform is
 * out of reset. The PPR's sequence for the boot controller also sends
 * SUS_STAT# deasserted here, which does no harm for a target that ignores it.
 */
static int
fch_espi_vw_enable(fch_espi_t *en)
{
	mmio_reg_t reg;
	uint32_t val, data;
	int ret;

	if (ESPI_REG_GEN_CAP_GET_VWIRE(en->en_gen_cap) == 0)
		return (ENOTSUP);

	if ((ret = fch_espi_cfg_get(en, ESPI_REG_CHAN1_CAP, &val)) != 0)
		return (ret);
	val = ESPI_REG_CHAN1_CAP_SET_EN(val, 1);
	if ((ret = fch_espi_cfg_set(en, ESPI_REG_CHAN1_CAP, val)) != 0)
		return (ret);
	if ((ret = fch_espi_cfg_wait(en, ESPI_REG_CHAN1_CAP,
	    fch_espi_chan1_ready, &en->en_chan_cap[ESPI_CHAN_VW])) != 0) {
		return (ret);
	}

	reg = FCH_ESPI_S0_CONFIG_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_S0_CONFIG_SET_VW_EN(val, 1);
	fch_espi_write(reg, val);

	reg = FCH_ESPI_GLOBAL_CTL1_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_GLOBAL_CTL1_SET_ALERT_ENABLE(val, 1);
	fch_espi_write(reg, val);

	data = 0;
	data = ESPI_VW_DATA_SET_VALID(data,
	    (1 << ESPI_VW_SYSEV_SUS_STAT) | (1 << ESPI_VW_SYSEV_PLTRST));
	data = ESPI_VW_DATA_SET_LEVEL(data,
	    (1 << ESPI_VW_SYSEV_SUS_STAT) | (1 << ESPI_VW_SYSEV_PLTRST));
	if ((ret = fch_espi_vw_put(en, ESPI_VW_IDX_SYSEV_PLTRST,
	    (uint8_t)data)) != 0) {
		return (ret);
	}

	/*
	 * Enabling the channel may have prompted the target to send its boot
	 * load status. Clear everything else that it may have raised.
	 */
	fch_espi_rxvw_clear(en);

	return (0);
}

/*
 * Enable the flash access channel with the target's flash attached to the
 * target (SAFS), which is the only sharing scheme we support. Read requests
 * are limited to the payload size so that each is answered by a single
 * completion.
 */
static int
fch_espi_flash_enable(fch_espi_t *en)
{
	fch_espi_flash_t *ef = &en->en_flash;
	mmio_reg_t reg;
	uint32_t cap, cap2, sup, payload, maxread, val;
	int ret;

	if (ESPI_REG_GEN_CAP_GET_FLASH(en->en_gen_cap) == 0)
		return (ENOTSUP);

	if ((ret = fch_espi_cfg_get(en, ESPI_REG_CHAN3_CAP, &cap)) != 0)
		return (ret);
	if ((ret = fch_espi_cfg_get(en, ESPI_REG_CHAN3_CAP2, &cap2)) != 0)
		return (ret);

	sup = ESPI_REG_CHAN3_CAP_GET_SHARE_SUP(cap);
	if (sup != ESPI_REG_CHAN3_CAP_SHARE_SUP_SAFS &&
	    sup != ESPI_REG_CHAN3_CAP_SHARE_SUP_BOTH) {
		dev_err(en->en_dip, CE_WARN, "!target does not support target "
		    "attached flash sharing (0x%x)", sup);
		return (ENOTSUP);
	}

	payload = MIN(ESPI_REG_CHAN3_CAP_GET_MAXPAYLOAD(cap),
	    FCH_ESPI_MASTER_CAP_GET_FLASH_MAXSZ(en->en_master_cap));
	payload = MIN(payload, fch_espi_flash_max_payload);
	payload = MAX(payload, ESPI_REG_CHAN3_CAP_PAYLOAD_64);
	maxread = ESPI_REG_CHAN3_CAP_GET2_MAXREAD(cap2);
	maxread = MIN(maxread, payload);
	maxread = MIN(maxread, fch_espi_flash_max_read);
	if (maxread == 0)
		maxread = ESPI_REG_CHAN3_CAP_READ_64;

	cap = ESPI_REG_CHAN3_CAP_SET_SHARE(cap, 1);
	cap = ESPI_REG_CHAN3_CAP_SET_SELPAYLOAD(cap, payload);
	cap = ESPI_REG_CHAN3_CAP_SET_MAXREAD(cap, maxread);
	cap = ESPI_REG_CHAN3_CAP_SET_EN(cap, 1);
	if ((ret = fch_espi_cfg_set(en, ESPI_REG_CHAN3_CAP, cap)) != 0)
		return (ret);
	if ((ret = fch_espi_cfg_wait(en, ESPI_REG_CHAN3_CAP,
	    fch_espi_chan3_ready, &en->en_chan_cap[ESPI_CHAN_FLASH])) != 0) {
		return (ret);
	}

	/*
	 * Allow the target to answer a PUT_FLASH_NP either way, with the
	 * completion header and data in the response phase, or with a deferral
	 * followed by a completion that the controller collects with
	 * GET_FLASH_C. These are the reset defaults, set here so that we do
	 * not depend on them.
	 */
	reg = FCH_ESPI_S0_CONFIG_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	val = FCH_ESPI_S0_CONFIG_SET_FLASH_SHARING_MODE(val,
	    FCH_ESPI_S0_CONFIG_FLASH_SHARING_SAFS);
	val = FCH_ESPI_S0_CONFIG_SET_FLASH_MPS(val, payload);
	val = FCH_ESPI_S0_CONFIG_SET_SAFS_DEFER_VALID_EN(val, 1);
	val = FCH_ESPI_S0_CONFIG_SET_PUT_FLASH_NP_HDR_EN(val, 1);
	val = FCH_ESPI_S0_CONFIG_SET_PUT_FLASH_NP_HDR_DATA_EN(val, 1);
	val = FCH_ESPI_S0_CONFIG_SET_FLASH_EN(val, 1);
	fch_espi_write(reg, val);

	ef->ef_enabled = true;
	ef->ef_payload = fch_espi_size_bytes(payload);
	ef->ef_maxread = fch_espi_size_bytes(maxread);
	ef->ef_erase_sizes = ESPI_REG_CHAN3_CAP_GET2_ERASE_SZ(cap2);

	return (0);
}

/*
 * Bring up the link to the target in owner mode, starting from a controller
 * reset so that the result does not depend on what an earlier instance or a
 * failed request left behind. This is used at attach and to recover from a
 * failed request. Failure to find a target is not a failure to attach. Failure
 * beyond that point leaves the controller with whatever was achieved, so that
 * its state can be inspected.
 */
static void
fch_espi_owner_link_init(fch_espi_t *en)
{
	int ret;

	ASSERT(MUTEX_HELD(&en->en_lock));

	en->en_target = false;
	en->en_flash.ef_enabled = false;

	/*
	 * The reset takes the controller away from whoever is using it, so
	 * try to take the semaphore first - the reset releases it. If we
	 * cannot get it then go ahead anyway as it's the only way to
	 * recover a controller whose semaphore is never released.
	 */
	if ((ret = fch_espi_sem_acquire(en)) != 0) {
		dev_err(en->en_dip, CE_WARN, "resetting the controller "
		    "without the eSPI semaphore: %d", ret);
	}

	fch_espi_ctrl_reset(en);
	fch_espi_ctrl_init(en);

	if ((ret = fch_espi_sem_acquire(en)) != 0) {
		dev_err(en->en_dip, CE_WARN,
		    "could not acquire the eSPI semaphore: %d", ret);
		return;
	}

	if ((ret = fch_espi_inband_reset(en)) != 0) {
		dev_err(en->en_dip, CE_WARN, "in-band reset failed: %d", ret);
		goto out;
	}

	ret = fch_espi_target_identify(en);
	if (ret == ENODEV) {
		dev_err(en->en_dip, CE_NOTE, "?no eSPI target present");
		goto out;
	} else if (ret != 0) {
		dev_err(en->en_dip, CE_WARN,
		    "failed to identify eSPI target: %d", ret);
		goto out;
	}

	if ((ret = fch_espi_link_configure(en)) != 0) {
		dev_err(en->en_dip, CE_WARN, "failed to configure link: %d",
		    ret);
		goto out;
	}

	if ((ret = fch_espi_vw_enable(en)) != 0) {
		dev_err(en->en_dip, CE_WARN,
		    "failed to enable the virtual wire channel: %d", ret);
		goto out;
	}

	ret = fch_espi_flash_enable(en);
	if (ret != 0 && ret != ENOTSUP) {
		dev_err(en->en_dip, CE_WARN,
		    "failed to enable the flash channel: %d", ret);
	}

out:
	fch_espi_sem_release(en);
}

static void
fch_espi_owner_init(fch_espi_t *en)
{
	mutex_enter(&en->en_lock);
	fch_espi_owner_link_init(en);
	mutex_exit(&en->en_lock);
}

/*
 * A request that failed with anything other than an unsuccessful flash
 * completion may have left the controller with a command that never completes
 * or the target part way through a request. Either blocks every later request,
 * so reset the controller and bring the link back up. The failed request is
 * not retried. This is called once the semaphore has been released, and
 * bringing the link back up acquires it again.
 */
static void
fch_espi_recover(fch_espi_t *en, int err)
{
	ASSERT(MUTEX_HELD(&en->en_lock));

	if (err == 0 || err == EIO)
		return;

	dev_err(en->en_dip, CE_WARN,
	    "request failed (%d), resetting the link", err);
	fch_espi_owner_link_init(en);
	if (!en->en_flash.ef_enabled)
		dev_err(en->en_dip, CE_WARN, "flash channel lost on reset");
}

/*
 * Flash Access Channel
 */

/*
 * Wait until a flash request can be issued. That requires the register
 * interface to be idle, no earlier request to be outstanding, and the target
 * to have room for a request, which it reports in the status returned with
 * every response and the controller records in MISC_CTL0.
 */
static int
fch_espi_flash_wait_ready(fch_espi_t *en)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t misc = FCH_ESPI_MISC_CTL0_MMIO(en->en_regs);

	ASSERT(MUTEX_HELD(&en->en_lock));

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		const uint32_t h = fch_espi_read(hdr0);
		const uint32_t m = fch_espi_read(misc);

		if (FCH_ESPI_DN_TXHDR0_GET_DNCMD_STATUS(h) == 0 &&
		    FCH_ESPI_DN_TXHDR0_GET_PUT_FLASH_NP_TRAN_ACTIVE(h) == 0 &&
		    FCH_ESPI_MISC_CTL0_GET_FLASH_NP_FREE(m) == 1) {
			return (0);
		}
		fch_espi_pause(i);
	}

	return (EBUSY);
}

/*
 * Wait for a flash completion to arrive in the upstream header register,
 * watching for errors meanwhile. A completion that has arrived is taken even
 * if an error has been flagged as well. The completion indicates whether the
 * request succeeded, and it has to be collected in any case so that the
 * upstream registers are released for the next one.
 */
static int
fch_espi_flash_wait_cpl(fch_espi_t *en, uint32_t *rx0p)
{
	const mmio_reg_t ists = FCH_ESPI_S0_INT_STS_MMIO(en->en_regs);
	const mmio_reg_t rxh0 = FCH_ESPI_UP_RXHDR0_MMIO(en->en_regs);

	for (uint_t i = 0; i < fch_espi_flash_cpl_retries; i++) {
		const uint32_t rx0 = fch_espi_read(rxh0);
		int err;

		if (FCH_ESPI_UP_RXHDR0_GET_UPCMD_STAT(rx0) == 1) {
			*rx0p = rx0;
			return (0);
		}

		if ((err = fch_espi_intsts_error(fch_espi_read(ists))) != 0)
			return (err);

		fch_espi_pause(i);
	}

	return (ETIMEDOUT);
}

/*
 * Wait for an outstanding flash request to be cleared by the controller once
 * its completion has been dealt with.
 */
static int
fch_espi_flash_wait_done(fch_espi_t *en)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);

	for (uint_t i = 0; i < fch_espi_cmd_retries; i++) {
		const uint32_t h = fch_espi_read(hdr0);

		if (FCH_ESPI_DN_TXHDR0_GET_PUT_FLASH_NP_TRAN_ACTIVE(h) == 0)
			return (0);
		fch_espi_pause(i);
	}

	return (ETIMEDOUT);
}

/*
 * Take len bytes of completion data out of the upstream FIFO, which is read a
 * doubleword at a time with the first byte in the low bits, and store as much
 * of it as fits in buf. The FIFO must be drained whether or not the data is
 * wanted.
 */
static void
fch_espi_flash_rx_data(fch_espi_t *en, uint8_t *buf, size_t buflen, size_t len)
{
	const mmio_reg_t port = FCH_ESPI_UP_RXDATA_PORT_MMIO(en->en_regs);

	for (size_t off = 0; off < len; off += sizeof (uint32_t)) {
		const uint32_t val = fch_espi_read(port);

		if (off < buflen) {
			/* What is left of the data that the caller wants */
			const size_t want = MIN(len, buflen) - off;

			bcopy(&val, buf + off, MIN(want, sizeof (val)));
		}
	}
}

/*
 * Issue one flash request and collect its completion. For a read, rbuf
 * receives len bytes. For a write, wbuf supplies len bytes. For an erase, len
 * is the block size encoding and both buffers are NULL. The caller must hold
 * the lock and the semaphore.
 *
 * The completion of a read may arrive in several parts. We only ask for as
 * much as fits in one completion, but handle a target that splits anyway. An
 * unsuccessful completion, which the target sends for a write or erase it will
 * not perform, is reported as EIO. Whatever happens, the FIFO is drained
 * and the upstream header register released, so that the controller is left
 * usable.
 */
static int
fch_espi_flash_cmd(fch_espi_t *en, uint8_t cycle, uint32_t addr, uint32_t len,
    const uint8_t *wbuf, uint8_t *rbuf)
{
	const mmio_reg_t hdr0 = FCH_ESPI_DN_TXHDR0_MMIO(en->en_regs);
	const mmio_reg_t hdr1 = FCH_ESPI_DN_TXHDR1_MMIO(en->en_regs);
	const mmio_reg_t hdr2 = FCH_ESPI_DN_TXHDR2_MMIO(en->en_regs);
	const mmio_reg_t txd = FCH_ESPI_DN_TXDATA_PORT_MMIO(en->en_regs);
	const mmio_reg_t rxh0 = FCH_ESPI_UP_RXHDR0_MMIO(en->en_regs);
	const mmio_reg_t ists = FCH_ESPI_S0_INT_STS_MMIO(en->en_regs);
	const size_t rbuflen = (rbuf != NULL) ? len : 0;
	const uint8_t tag = en->en_flash_tag++ & 0xf;
	uint32_t val0, val1;
	size_t received = 0;
	int ret;

	ASSERT(MUTEX_HELD(&en->en_lock));
	VERIFY3U(len, <=, ESPI_FLASH_LEN_MAX);

	if ((ret = fch_espi_flash_wait_ready(en)) != 0)
		return (ret);

	fch_espi_intsts_clear(en);
	fch_espi_write(ists, FCH_ESPI_S0_INT_STS_CLEAR_FLASHREQ(0));

	/*
	 * Write data is loaded into the FIFO before the header, a doubleword at
	 * a time with the first byte in the low bits.
	 */
	if (cycle == ESPI_CYCLE_FLASH_WRITE) {
		for (size_t off = 0; off < len; off += sizeof (uint32_t)) {
			uint32_t val = 0;

			bcopy(wbuf + off, &val, MIN(len - off, sizeof (val)));
			fch_espi_write(txd, val);
		}
	}

	val0 = FCH_ESPI_DN_TXHDR0_SET_DNCMD_TYPE(0,
	    FCH_ESPI_DN_TXHDR0_TYPE_FLASH);
	val0 = FCH_ESPI_DN_TXHDR0_SET_HDATA0(val0, cycle);
	val0 = FCH_ESPI_DN_TXHDR0_SET_TAG(val0, tag);
	val0 = FCH_ESPI_DN_TXHDR0_SET_LENH(val0, bitx32(len, 11, 8));
	val0 = FCH_ESPI_DN_TXHDR0_SET_LENL(val0, bitx32(len, 7, 0));
	fch_espi_write(hdr0, val0);

	/*
	 * The register holds the address in its natural order, with the low
	 * byte in HDATA3. The controller sends it most significant byte
	 * first.
	 */
	val1 = FCH_ESPI_DN_TXHDR1_SET_HDATA6(0, bitx32(addr, 31, 24));
	val1 = FCH_ESPI_DN_TXHDR1_SET_HDATA5(val1, bitx32(addr, 23, 16));
	val1 = FCH_ESPI_DN_TXHDR1_SET_HDATA4(val1, bitx32(addr, 15, 8));
	val1 = FCH_ESPI_DN_TXHDR1_SET_HDATA3(val1, bitx32(addr, 7, 0));
	fch_espi_write(hdr1, val1);
	fch_espi_write(hdr2, 0);

	DTRACE_PROBE3(espi__flash__req, fch_espi_t *, en, uint32_t, val0,
	    uint32_t, val1);

	if ((ret = fch_espi_cmd_submit(en, val0, true)) != 0)
		return (ret);

	for (;;) {
		uint32_t rx0, cpl_len;
		uint8_t type;
		bool data = false, last = true;

		if ((ret = fch_espi_flash_wait_cpl(en, &rx0)) != 0)
			break;

		DTRACE_PROBE2(espi__flash__cpl, fch_espi_t *, en, uint32_t,
		    rx0);

		type = FCH_ESPI_UP_RXHDR0_GET_HDATA0(rx0);
		cpl_len = (FCH_ESPI_UP_RXHDR0_GET_LENH(rx0) << 8) |
		    FCH_ESPI_UP_RXHDR0_GET_LENL(rx0);

		switch (FCH_ESPI_UP_RXHDR0_GET_UPCMD_TYPE(rx0)) {
		case FCH_ESPI_UP_RXHDR0_GET_UPCMD_TYPE_FLASH_C:
		case FCH_ESPI_UP_RXHDR0_GET_UPCMD_TYPE_PUT_FLASH_NP:
		case FCH_ESPI_UP_RXHDR0_GET_UPCMD_TYPE_GET_STATUS:
			break;
		default:
			ret = EPROTO;
			break;
		}

		if (FCH_ESPI_UP_RXHDR0_GET_TAG(rx0) != tag)
			ret = EPROTO;

		/*
		 * A successful completion without data is a cycle type of its
		 * own. The others include the split completion position.
		 */
		if (type != ESPI_CYCLE_COMPLETION) {
			const uint8_t split = ESPI_CYCLE_CPL_GET_SPLIT(type);

			switch (ESPI_CYCLE_CPL_BASE(type)) {
			case ESPI_CYCLE_COMPLETION_WITH_DATA:
				data = true;
				break;
			case ESPI_CYCLE_UNSUCCESSFUL_COMPLETION:
				if (ret == 0)
					ret = EIO;
				break;
			default:
				ret = EPROTO;
				break;
			}

			last = split == ESPI_CYCLE_CPL_SPLIT_LAST ||
			    split == ESPI_CYCLE_CPL_SPLIT_ONLY;
		}

		if (data) {
			fch_espi_flash_rx_data(en, rbuf + received,
			    (rbuflen > received) ? rbuflen - received : 0,
			    cpl_len);
			received += cpl_len;
		}

		fch_espi_write(rxh0, FCH_ESPI_UP_RXHDR0_CLEAR_UPCMD_STAT(0));
		fch_espi_write(ists, FCH_ESPI_S0_INT_STS_CLEAR_FLASHREQ(0));

		if (ret != 0 || last)
			break;
	}

	if (ret == 0)
		ret = fch_espi_flash_wait_done(en);

	if (ret == 0 && cycle == ESPI_CYCLE_FLASH_READ && received != len)
		ret = EIO;

	return (ret);
}

/*
 * Client Interface
 *
 * These are called by the drivers for our children, which identify themselves
 * by their own dev_info_t.
 */

/*
 * The size of the flash behind this controller's target, from the board data,
 * or 0 if it is not known.
 */
static uint64_t
fch_espi_flash_size(const fch_espi_t *en)
{
	if (en->en_unit >= OXIDE_BOARD_NESPI)
		return (0);

	return (oxide_board_data->obd_espi_flash_size[en->en_unit]);
}

/*
 * Find the controller for a child, checking that it is a child of this
 * instance and is the one for the given channel.
 */
static fch_espi_t *
espi_c_lookup(dev_info_t *cdip, uint32_t chan)
{
	dev_info_t *pdip = ddi_get_parent(cdip);
	const ndis_child_def_t *def;
	fch_espi_t *en;

	if (pdip == NULL)
		return (NULL);

	en = ddi_get_soft_state(fch_espi_state, ddi_get_instance(pdip));
	if (en == NULL || en->en_dip != pdip)
		return (NULL);

	def = ndis_child_def(cdip);
	if (def->ncd_unit_addr != chan)
		return (NULL);

	return (en);
}

int
espi_c_flash_caps(dev_info_t *cdip, espi_flash_caps_t *caps)
{
	fch_espi_t *en = espi_c_lookup(cdip, ESPI_CHAN_FLASH);
	int ret = 0;

	if (en == NULL)
		return (ENXIO);

	mutex_enter(&en->en_lock);
	if (en->en_flash.ef_enabled) {
		caps->efc_size = fch_espi_flash_size(en);
		caps->efc_payload = en->en_flash.ef_payload;
		caps->efc_maxread = en->en_flash.ef_maxread;
		caps->efc_erase_sizes = en->en_flash.ef_erase_sizes;
	} else {
		ret = ENOTSUP;
	}
	mutex_exit(&en->en_lock);

	return (ret);
}

/*
 * Transfer data to or from the flash in requests no larger than the negotiated
 * maximum, none of which crosses a boundary that is a multiple of that
 * maximum. That keeps each request to a single completion and, for writes,
 * within a flash page for the usual page sizes. If a request fails, the
 * previous ones will have succeeded, so *donep is set to the number of bytes
 * that were transferred whether or not there was an error.
 */
static int
espi_c_flash_xfer(dev_info_t *cdip, uint8_t cycle, uint32_t addr,
    const uint8_t *wbuf, uint8_t *rbuf, size_t len, size_t *donep)
{
	fch_espi_t *en = espi_c_lookup(cdip, ESPI_CHAN_FLASH);
	size_t off = 0;
	uint32_t max;
	int ret;

	if (donep != NULL)
		*donep = 0;

	if (en == NULL)
		return (ENXIO);
	if (len == 0)
		return (0);
	if (len - 1 > UINT32_MAX - addr)
		return (EINVAL);

	mutex_enter(&en->en_lock);

	if (!en->en_flash.ef_enabled) {
		ret = ENOTSUP;
		goto out;
	}

	max = (cycle == ESPI_CYCLE_FLASH_READ) ? en->en_flash.ef_maxread :
	    en->en_flash.ef_payload;
	VERIFY(ISP2(max));

	if ((ret = fch_espi_sem_acquire(en)) != 0)
		goto out;

	while (off < len) {
		const uint32_t a = addr + off;
		/* The space left before the next multiple of max */
		const uint32_t room = max - (a & (max - 1));
		const uint32_t n = MIN(len - off, room);

		ret = fch_espi_flash_cmd(en, cycle, a, n,
		    (wbuf != NULL) ? wbuf + off : NULL,
		    (rbuf != NULL) ? rbuf + off : NULL);
		if (ret != 0)
			break;
		off += n;
	}

	if (donep != NULL)
		*donep = off;

	fch_espi_sem_release(en);
	fch_espi_recover(en, ret);
out:
	mutex_exit(&en->en_lock);
	return (ret);
}

int
espi_c_flash_read(dev_info_t *cdip, uint32_t addr, void *buf, size_t len,
    size_t *donep)
{
	return (espi_c_flash_xfer(cdip, ESPI_CYCLE_FLASH_READ, addr, NULL, buf,
	    len, donep));
}

int
espi_c_flash_write(dev_info_t *cdip, uint32_t addr, const void *buf,
    size_t len, size_t *donep)
{
	return (espi_c_flash_xfer(cdip, ESPI_CYCLE_FLASH_WRITE, addr, buf, NULL,
	    len, donep));
}

/*
 * Erase one block. The size must be one that the protocol can encode for
 * target attached flash and, if the target advertised any erase block sizes,
 * one of those. The PPR has the controller's watchdog disabled around an
 * erase, as the operation can outlast it.
 */
int
espi_c_flash_erase(dev_info_t *cdip, uint32_t addr, uint32_t size)
{
	const struct {
		uint32_t	size;
		uint8_t		code;
	} sizes[] = {
		{ ESPI_FLASH_ERASE_4K,		ESPI_FLASH_ERASE_LEN_TAF_4K },
		{ ESPI_FLASH_ERASE_32K,		ESPI_FLASH_ERASE_LEN_TAF_32K },
		{ ESPI_FLASH_ERASE_64K,		ESPI_FLASH_ERASE_LEN_TAF_64K },
		{ ESPI_FLASH_ERASE_128K,	ESPI_FLASH_ERASE_LEN_TAF_128K }
	};
	fch_espi_t *en = espi_c_lookup(cdip, ESPI_CHAN_FLASH);
	mmio_reg_t reg;
	uint32_t val;
	uint_t i;
	int ret;

	if (en == NULL)
		return (ENXIO);

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		if (sizes[i].size == size)
			break;
	}
	if (i == ARRAY_SIZE(sizes) || (addr & (size - 1)) != 0)
		return (EINVAL);

	mutex_enter(&en->en_lock);

	if (!en->en_flash.ef_enabled) {
		ret = ENOTSUP;
		goto out;
	}

	/*
	 * The target advertises the block sizes it can erase as a mask in
	 * which bit n stands for 2^n KiB. If it advertised none we let it
	 * decide.
	 */
	if (en->en_flash.ef_erase_sizes != 0 &&
	    (en->en_flash.ef_erase_sizes & ESPI_FLASH_ERASE_MASK(size)) == 0) {
		ret = ENOTSUP;
		goto out;
	}

	if ((ret = fch_espi_sem_acquire(en)) != 0)
		goto out;

	reg = FCH_ESPI_GLOBAL_CTL0_MMIO(en->en_regs);
	val = fch_espi_read(reg);
	fch_espi_write(reg, FCH_ESPI_GLOBAL_CTL0_SET_WDG_EN(val, 0));

	ret = fch_espi_flash_cmd(en, ESPI_CYCLE_FLASH_ERASE, addr,
	    sizes[i].code, NULL, NULL);

	fch_espi_write(reg, val);
	fch_espi_sem_release(en);
	fch_espi_recover(en, ret);
out:
	mutex_exit(&en->en_lock);
	return (ret);
}

/*
 * Decode the controller version and the link parameters for the attach report.
 * The I/O mode and clock frequency encodings are shared by the target's general
 * capabilities register and the controller's SLAVE0_CONFIG register.
 */
static const char *
fch_espi_ctrl_ver_str(uint32_t cap)
{
	switch (FCH_ESPI_MASTER_CAP_GET_VER(cap)) {
	case FCH_ESPI_MASTER_CAP_VER_0_7:
		return ("0.7");
	case FCH_ESPI_MASTER_CAP_VER_0_75:
		return ("0.75");
	case FCH_ESPI_MASTER_CAP_VER_1_0:
		return ("1.0");
	default:
		return ("unknown");
	}
}

/*
 * The number of data lines that an I/O mode uses, or 0 if we do not recognise
 * it.
 */
static int
fch_espi_iomode_lines(uint32_t mode)
{
	switch (mode) {
	case ESPI_REG_GEN_CAP_IOMODE_SINGLE:
		return (1);
	case ESPI_REG_GEN_CAP_IOMODE_DUAL:
		return (2);
	case ESPI_REG_GEN_CAP_IOMODE_QUAD:
		return (4);
	default:
		return (0);
	}
}

static const char *
fch_espi_iomode_str(uint32_t mode)
{
	switch (mode) {
	case ESPI_REG_GEN_CAP_IOMODE_SINGLE:
		return ("single");
	case ESPI_REG_GEN_CAP_IOMODE_DUAL:
		return ("dual");
	case ESPI_REG_GEN_CAP_IOMODE_QUAD:
		return ("quad");
	default:
		return ("unknown");
	}
}

static const char *
fch_espi_freq_str(uint32_t freq)
{
	switch (freq) {
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_16MHZ:
		return ("16 MHz");
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_20MHZ:
		return ("20 MHz");
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_25MHZ:
		return ("25 MHz");
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_33MHZ:
		return ("33 MHz");
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_50MHZ:
		return ("50 MHz");
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_66MHZ:
		return ("66 MHz");
	default:
		return ("unknown");
	}
}

/*
 * The hardware initialisation status (FCH::ITF::ESPI::ESPI_RESERVED_REG0
 * [SAFS_HW_INI_STS]) records how far the controller's own initialisation
 * sequence got for a controller that the system booted through.
 */
static const char *
fch_espi_init_stat_str(uint32_t rst)
{
	switch (FCH_ESPI_RESERVED_REG0_INIT_STAT(rst)) {
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_IDLE:
		return ("idle");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_SETCONF_VW:
		return ("enabling VW channel");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_GETCONF_VW:
		return ("waiting for VW channel");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_ACPI_RSTB:
		return ("waiting for PLTRST# deassertion");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_SETCONF_SAFS:
		return ("enabling flash channel");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_GETCONF_FLASH:
		return ("waiting for flash channel");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_GETCONF_PERIPH:
		return ("waiting for peripheral channel");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_SUCCESS:
		return ("complete");
	case FCH_ESPI_RESERVED_REG0_INIT_STAT_RESETTING:
		return ("in-band reset");
	default:
		return ("unknown");
	}
}

static const char *
fch_espi_role_str(oxide_espi_role_t role)
{
	switch (role) {
	case OXIDE_ESPI_ROLE_IPCC:
		return ("ipcc");
	case OXIDE_ESPI_ROLE_NEXUS:
		return ("nexus");
	default:
		return ("none");
	}
}

static int
fch_espi_freq_hz(uint32_t freq)
{
	switch (freq) {
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_16MHZ:
		return (16000000);
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_20MHZ:
		return (20000000);
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_25MHZ:
		return (25000000);
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_33MHZ:
		return (33000000);
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_50MHZ:
		return (50000000);
	case FCH_ESPI_S0_CONFIG_CLK_FREQ_66MHZ:
		return (66000000);
	default:
		return (0);
	}
}

/*
 * Configuration Register Access
 *
 * The ctl minor node lets software outside the kernel read any of the target's
 * configuration registers and write those in the platform-specific range.
 */
static int
fch_espi_cfg_access(fch_espi_t *en, bool write, fch_espi_cfg_t *cfg)
{
	int ret;

	if (cfg->ec_offset >= ESPI_CFG_SIZE ||
	    !fch_espi_cfg_reg_valid((uint16_t)cfg->ec_offset)) {
		return (EINVAL);
	}
	if (write && cfg->ec_offset < ESPI_CFG_PLATFORM_START)
		return (EPERM);

	mutex_enter(&en->en_lock);

	if (!en->en_target) {
		ret = ENXIO;
		goto out;
	}

	if ((ret = fch_espi_sem_acquire(en)) != 0)
		goto out;

	if (write) {
		ret = fch_espi_cfg_set(en, (uint16_t)cfg->ec_offset,
		    cfg->ec_value);
	} else {
		ret = fch_espi_cfg_get(en, (uint16_t)cfg->ec_offset,
		    &cfg->ec_value);
	}

	fch_espi_sem_release(en);
	fch_espi_recover(en, ret);
out:
	mutex_exit(&en->en_lock);
	return (ret);
}

/*
 * Character Device
 *
 * The ctl minor node may be opened with O_EXCL to keep other openers out while
 * a sequence of operations is made. Individual operations are serialised
 * regardless.
 */
static int
fch_espi_open(dev_t *devp, int flag, int otyp, cred_t *cr)
{
	fch_espi_t *en = ddi_get_soft_state(fch_espi_state, getminor(*devp));
	int ret = 0;

	if (en == NULL || en->en_mode != FCH_ESPI_M_OWNER)
		return (ENXIO);
	if (otyp != OTYP_CHR)
		return (EINVAL);
	if ((flag & (FNDELAY | FNONBLOCK)) != 0)
		return (EINVAL);
	if (crgetzoneid(cr) != GLOBAL_ZONEID || drv_priv(cr) != 0)
		return (EPERM);

	mutex_enter(&en->en_open_lock);
	if (en->en_excl || ((flag & FEXCL) != 0 && en->en_open)) {
		ret = EBUSY;
	} else {
		en->en_open = true;
		en->en_excl = ((flag & FEXCL) != 0);
	}
	mutex_exit(&en->en_open_lock);

	return (ret);
}

/*
 * As a non-cloning character device, we are only told about the last close.
 */
static int
fch_espi_close(dev_t dev, int flag, int otyp, cred_t *cr)
{
	fch_espi_t *en = ddi_get_soft_state(fch_espi_state, getminor(dev));

	if (en == NULL)
		return (ENXIO);
	if (otyp != OTYP_CHR)
		return (EINVAL);

	mutex_enter(&en->en_open_lock);
	en->en_open = false;
	en->en_excl = false;
	mutex_exit(&en->en_open_lock);

	return (0);
}

/*
 * Report the virtual wire groups that fch_espi_ctrl_init() arranged for the
 * controller to capture, with the data byte last received for each. This
 * reads what the controller has already captured and doesn't send anything to
 * the target, so we don't take the eSPI semaphore. The PPR doesn't say
 * whether it is needed here.
 */
static void
fch_espi_vw_read(fch_espi_t *en, fch_espi_vw_t *vw)
{
	uint32_t idx, data;

	mutex_enter(&en->en_lock);
	idx = fch_espi_read(FCH_ESPI_S0_RXVW_INDEX_MMIO(en->en_regs));
	data = fch_espi_read(FCH_ESPI_S0_RXVW_DATA_MMIO(en->en_regs));
	mutex_exit(&en->en_lock);

	bzero(vw, sizeof (*vw));
	vw->ev_count = ARRAY_SIZE(fch_espi_vw_capture);
	for (uint_t i = 0; i < ARRAY_SIZE(fch_espi_vw_capture); i++) {
		vw->ev_index[i] = FCH_ESPI_S0_RXVW_INDEX_GET_GRP(idx, i);
		vw->ev_data[i] = FCH_ESPI_S0_RXVW_DATA_GET_GRP(data, i);
	}
}

static int
fch_espi_ioctl(dev_t dev, int cmd, intptr_t arg, int mode, cred_t *cr,
    int *rvalp)
{
	fch_espi_t *en = ddi_get_soft_state(fch_espi_state, getminor(dev));
	void *datap = (void *)arg;
	const int cflag = mode & FKIOCTL;
	fch_espi_cfg_t cfg;
	bool write;
	int ret;

	if (en == NULL || en->en_mode != FCH_ESPI_M_OWNER)
		return (ENXIO);

	switch (cmd) {
	case FCH_ESPI_IOC_VW_READ: {
		fch_espi_vw_t vw;

		if ((mode & FREAD) == 0)
			return (EBADF);

		fch_espi_vw_read(en, &vw);
		if (ddi_copyout(&vw, datap, sizeof (vw), cflag) != 0)
			return (EFAULT);

		return (0);
	}
	case FCH_ESPI_IOC_CFG_READ:
		if ((mode & FREAD) == 0)
			return (EBADF);
		write = false;
		break;
	case FCH_ESPI_IOC_CFG_WRITE:
		if ((mode & FWRITE) == 0)
			return (EBADF);
		write = true;
		break;
	default:
		return (ENOTTY);
	}

	if (ddi_copyin(datap, &cfg, sizeof (cfg), cflag) != 0)
		return (EFAULT);

	if ((ret = fch_espi_cfg_access(en, write, &cfg)) != 0)
		return (ret);

	if (!write && ddi_copyout(&cfg, datap, sizeof (cfg), cflag) != 0)
		return (EFAULT);

	return (0);
}

static int
fch_espi_getinfo(dev_info_t *dip, ddi_info_cmd_t cmd, void *arg, void **resultp)
{
	const minor_t minor = getminor((dev_t)arg);
	fch_espi_t *en;

	switch (cmd) {
	case DDI_INFO_DEVT2DEVINFO:
		en = ddi_get_soft_state(fch_espi_state, minor);
		if (en == NULL)
			return (DDI_FAILURE);
		*resultp = en->en_dip;
		return (DDI_SUCCESS);
	case DDI_INFO_DEVT2INSTANCE:
		*resultp = (void *)(uintptr_t)minor;
		return (DDI_SUCCESS);
	default:
		return (DDI_FAILURE);
	}
}

/*
 * Device Properties
 *
 * What the driver finds out about the controller, the link and the target is
 * published as properties on its node. The properties are informational and
 * a failure to create one is not treated as an error.
 */

static void
fch_espi_prop_channels(const fch_espi_t *en, char *name, bool pr, bool vw,
    bool oob, bool flash)
{
	char *names[ESPI_NCHAN];
	uint_t n = 0;

	if (pr)
		names[n++] = "peripheral";
	if (vw)
		names[n++] = "vwire";
	if (oob)
		names[n++] = "oob";
	if (flash)
		names[n++] = "flash";

	if (n == 0) {
		(void) ddi_prop_remove(DDI_DEV_T_NONE, en->en_dip, name);
		return;
	}

	(void) ddi_prop_update_string_array(DDI_DEV_T_NONE, en->en_dip, name,
	    names, n);
}

static void
fch_espi_set_props(const fch_espi_t *en)
{
	dev_info_t *dip = en->en_dip;
	const uint32_t cap = en->en_master_cap;
	const uint32_t rst = fch_espi_read(
	    FCH_ESPI_RESERVED_REG0_MMIO(en->en_regs));
	const uint32_t cfg =
	    fch_espi_read(FCH_ESPI_S0_CONFIG_MMIO(en->en_regs));

	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip, "espi-role",
	    (char *)fch_espi_role_str(en->en_role));
	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip, "espi-mode",
	    (en->en_mode == FCH_ESPI_M_OWNER) ? "owner" : "passive");

	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip,
	    "controller-version", (char *)fch_espi_ctrl_ver_str(cap));
	fch_espi_prop_channels(en, "controller-channels",
	    FCH_ESPI_MASTER_CAP_GET_PR(cap) != 0,
	    FCH_ESPI_MASTER_CAP_GET_VW(cap) != 0,
	    FCH_ESPI_MASTER_CAP_GET_OOB(cap) != 0,
	    FCH_ESPI_MASTER_CAP_GET_FLASH(cap) != 0);
	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip, "init-status",
	    (char *)fch_espi_init_stat_str(rst));

	(void) ddi_prop_update_int(DDI_DEV_T_NONE, dip, "io-lines",
	    fch_espi_iomode_lines(FCH_ESPI_S0_CONFIG_GET_IO_MODE_SEL(cfg)));
	(void) ddi_prop_update_int(DDI_DEV_T_NONE, dip, "clock-frequency",
	    fch_espi_freq_hz(FCH_ESPI_S0_CONFIG_GET_CLK_FREQ_SEL(cfg)));
	(void) ddi_prop_update_int(DDI_DEV_T_NONE, dip, "crc-enabled",
	    (int)FCH_ESPI_S0_CONFIG_GET_CRC_CHECK_EN(cfg));
	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip, "alert-mode",
	    (FCH_ESPI_S0_CONFIG_GET_ALERT_MODE_SEL(cfg) ==
	    FCH_ESPI_S0_CONFIG_ALERT_MODE_PIN) ? "pin" : "in-band");
	fch_espi_prop_channels(en, "enabled-channels",
	    FCH_ESPI_S0_CONFIG_GET_PR_EN(cfg) != 0,
	    FCH_ESPI_S0_CONFIG_GET_VW_EN(cfg) != 0,
	    FCH_ESPI_S0_CONFIG_GET_OOB_EN(cfg) != 0,
	    FCH_ESPI_S0_CONFIG_GET_FLASH_EN(cfg) != 0);

	if (en->en_pins != FCH_ESPI_PINS_UNKNOWN) {
		(void) ddi_prop_update_int(DDI_DEV_T_NONE, dip, "pins-muxed",
		    (en->en_pins == FCH_ESPI_PINS_OK) ? 1 : 0);
	}

	if (!en->en_target)
		return;

	(void) ddi_prop_update_string(DDI_DEV_T_NONE, dip, "target-version",
	    (ESPI_REG_IDENT_GET_VERSION(en->en_ident) ==
	    ESPI_REG_IDENT_VERSION_1X) ? "1.x" : "unknown");
	fch_espi_prop_channels(en, "target-channels",
	    ESPI_REG_GEN_CAP_GET_PERIPH(en->en_gen_cap) != 0,
	    ESPI_REG_GEN_CAP_GET_VWIRE(en->en_gen_cap) != 0,
	    ESPI_REG_GEN_CAP_GET_OOB(en->en_gen_cap) != 0,
	    ESPI_REG_GEN_CAP_GET_FLASH(en->en_gen_cap) != 0);
}

/*
 * Report the state of the controller, and in owner mode of its link to the
 * target, as it is after attach.
 */
static void
fch_espi_report(const fch_espi_t *en)
{
	const uint32_t cap = en->en_master_cap;
	const uint32_t rst = fch_espi_read(
	    FCH_ESPI_RESERVED_REG0_MMIO(en->en_regs));
	const uint32_t cfg =
	    fch_espi_read(FCH_ESPI_S0_CONFIG_MMIO(en->en_regs));
	const char *mode =
	    (en->en_mode == FCH_ESPI_M_OWNER) ? "owner" : "passive";

	dev_err(en->en_dip, CE_CONT, "?eSPI controller %u (%s): version %s, "
	    "channels%s%s%s%s, hardware initialisation %s\n", en->en_unit,
	    mode, fch_espi_ctrl_ver_str(cap),
	    (FCH_ESPI_MASTER_CAP_GET_PR(cap) != 0) ? " PR" : "",
	    (FCH_ESPI_MASTER_CAP_GET_VW(cap) != 0) ? " VW" : "",
	    (FCH_ESPI_MASTER_CAP_GET_OOB(cap) != 0) ? " OOB" : "",
	    (FCH_ESPI_MASTER_CAP_GET_FLASH(cap) != 0) ? " FLASH" : "",
	    fch_espi_init_stat_str(rst));
	dev_err(en->en_dip, CE_CONT,
	    "?link: %s I/O, %s, CRC %s, %s alert, enabled channels%s%s%s%s%s\n",
	    fch_espi_iomode_str(FCH_ESPI_S0_CONFIG_GET_IO_MODE_SEL(cfg)),
	    fch_espi_freq_str(FCH_ESPI_S0_CONFIG_GET_CLK_FREQ_SEL(cfg)),
	    (FCH_ESPI_S0_CONFIG_GET_CRC_CHECK_EN(cfg) != 0) ? "on" : "off",
	    (FCH_ESPI_S0_CONFIG_GET_ALERT_MODE_SEL(cfg) ==
	    FCH_ESPI_S0_CONFIG_ALERT_MODE_PIN) ? "pin" : "in-band",
	    (FCH_ESPI_S0_CONFIG_GET_PR_EN(cfg) != 0) ? " PR" : "",
	    (FCH_ESPI_S0_CONFIG_GET_VW_EN(cfg) != 0) ? " VW" : "",
	    (FCH_ESPI_S0_CONFIG_GET_OOB_EN(cfg) != 0) ? " OOB" : "",
	    (FCH_ESPI_S0_CONFIG_GET_FLASH_EN(cfg) != 0) ? " FLASH" : "",
	    ((FCH_ESPI_S0_CONFIG_GET_PR_EN(cfg) |
	    FCH_ESPI_S0_CONFIG_GET_VW_EN(cfg) |
	    FCH_ESPI_S0_CONFIG_GET_OOB_EN(cfg) |
	    FCH_ESPI_S0_CONFIG_GET_FLASH_EN(cfg)) == 0) ? " none" : "");

	if (!en->en_target)
		return;

	dev_err(en->en_dip, CE_CONT,
	    "?target: eSPI %s, general capabilities 0x%x, channels%s%s%s%s\n",
	    (ESPI_REG_IDENT_GET_VERSION(en->en_ident) ==
	    ESPI_REG_IDENT_VERSION_1X) ? "1.x" : "unknown version",
	    en->en_gen_cap,
	    (ESPI_REG_GEN_CAP_GET_PERIPH(en->en_gen_cap) != 0) ? " PR" : "",
	    (ESPI_REG_GEN_CAP_GET_VWIRE(en->en_gen_cap) != 0) ? " VW" : "",
	    (ESPI_REG_GEN_CAP_GET_OOB(en->en_gen_cap) != 0) ? " OOB" : "",
	    (ESPI_REG_GEN_CAP_GET_FLASH(en->en_gen_cap) != 0) ? " FLASH" : "");

	if (en->en_flash.ef_enabled) {
		dev_err(en->en_dip, CE_CONT, "?flash: SAFS, payload %u bytes, "
		    "max read %u bytes, erase sizes 0x%x\n",
		    en->en_flash.ef_payload, en->en_flash.ef_maxread,
		    en->en_flash.ef_erase_sizes);
	}
}

/*
 * Children
 */

static const ndis_child_def_t fch_espi_child_flash = {
	.ncd_nodename = "espi_flash",
	.ncd_unit_addr = ESPI_CHAN_FLASH
};

static const ndis_child_def_t *const fch_espi_children[] = {
	&fch_espi_child_flash
};

static bool
fch_espi_child_usable(void *arg, const ndis_child_def_t *def)
{
	const fch_espi_t *en = arg;

	if (en->en_mode != FCH_ESPI_M_OWNER)
		return (false);

	switch (def->ncd_unit_addr) {
	case ESPI_CHAN_FLASH:
		return (en->en_flash.ef_enabled);
	default:
		return (false);
	}
}

static const ndis_ops_t fch_espi_ndis_ops = {
	.nso_usable = fch_espi_child_usable
};

static fch_espi_t *
fch_espi_from_dip(dev_info_t *dip)
{
	fch_espi_t *en = ddi_get_soft_state(fch_espi_state,
	    ddi_get_instance(dip));

	VERIFY3P(en, !=, NULL);
	VERIFY3P(en->en_dip, ==, dip);
	return (en);
}

static int
fch_espi_bus_ctl(dev_info_t *dip, dev_info_t *rdip, ddi_ctl_enum_t ctlop,
    void *arg, void *result)
{
	fch_espi_t *en = fch_espi_from_dip(dip);

	return (ndis_bus_ctl(en->en_ndis, rdip, ctlop, arg, result));
}

static int
fch_espi_bus_config(dev_info_t *dip, uint_t flags, ddi_bus_config_op_t op,
    void *arg, dev_info_t **childp)
{
	fch_espi_t *en = fch_espi_from_dip(dip);

	return (ndis_bus_config(en->en_ndis, flags, op, arg, childp));
}

static int
fch_espi_bus_unconfig(dev_info_t *dip, uint_t flags, ddi_bus_config_op_t op,
    void *arg)
{
	fch_espi_t *en = fch_espi_from_dip(dip);

	return (ndis_bus_unconfig(en->en_ndis, flags, op, arg));
}

/*
 * fch(4D) creates a node for every controller, including any that the board
 * does not use. Failing the probe for one of those leaves its node in the tree
 * without an instance. If we failed the attach instead then the framework
 * would try it again every time the driver is configured.
 */
static int
fch_espi_probe(dev_info_t *dip)
{
	uint_t unit;

	if (!fch_espi_unit(dip, &unit))
		return (DDI_PROBE_FAILURE);

	switch (fch_espi_role(unit)) {
	case OXIDE_ESPI_ROLE_IPCC:
	case OXIDE_ESPI_ROLE_NEXUS:
		return (DDI_PROBE_SUCCESS);
	default:
		return (((fch_espi_force_passive & (1U << unit)) != 0) ?
		    DDI_PROBE_SUCCESS : DDI_PROBE_FAILURE);
	}
}

static int
fch_espi_attach(dev_info_t *dip, ddi_attach_cmd_t cmd)
{
	ddi_device_acc_attr_t attr = {
		.devacc_attr_version = DDI_DEVICE_ATTR_V1,
		.devacc_attr_endian_flags = DDI_STRUCTURE_LE_ACC,
		.devacc_attr_dataorder = DDI_STRICTORDER_ACC,
		.devacc_attr_access = DDI_DEFAULT_ACC
	};
	const int inst = ddi_get_instance(dip);
	fch_espi_t *en;
	uint_t unit;

	switch (cmd) {
	case DDI_ATTACH:
		break;
	case DDI_RESUME:
		return (DDI_SUCCESS);
	default:
		return (DDI_FAILURE);
	}

	/*
	 * probe(9E) has already rejected a node with a unit address that we
	 * cannot use.
	 */
	VERIFY(fch_espi_unit(dip, &unit));

	if (ddi_soft_state_zalloc(fch_espi_state, inst) != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "failed to allocate soft state");
		return (DDI_FAILURE);
	}
	en = ddi_get_soft_state(fch_espi_state, inst);
	en->en_dip = dip;
	ddi_set_driver_private(dip, en);
	en->en_unit = unit;
	en->en_role = fch_espi_role(unit);
	mutex_init(&en->en_lock, NULL, MUTEX_DRIVER, NULL);
	mutex_init(&en->en_open_lock, NULL, MUTEX_DRIVER, NULL);

	if (x_ddi_reg_block_setup(dip, 0, &attr, &en->en_regs) !=
	    DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "failed to map registers");
		goto err;
	}

	en->en_master_cap =
	    fch_espi_read(FCH_ESPI_MASTER_CAP_MMIO(en->en_regs));
	if (FCH_ESPI_MASTER_CAP_GET_VER(en->en_master_cap) !=
	    FCH_ESPI_MASTER_CAP_VER_1_0) {
		dev_err(dip, CE_WARN, "unsupported eSPI controller version %u",
		    FCH_ESPI_MASTER_CAP_GET_VER(en->en_master_cap));
		goto err;
	}

	switch (en->en_role) {
	case OXIDE_ESPI_ROLE_NEXUS:
		/*
		 * We set the pins ourselves. If that fails the controller
		 * attaches passively, which is safer than driving it and
		 * still leaves the node to show what we found.
		 */
		if (fch_espi_iomux(en, true) != FCH_ESPI_PINS_WRONG) {
			en->en_mode = FCH_ESPI_M_OWNER;
			fch_espi_owner_init(en);
		} else {
			dev_err(dip, CE_WARN, "pins could not be muxed for "
			    "eSPI, attaching in passive mode");
			en->en_mode = FCH_ESPI_M_PASSIVE;
		}
		break;
	case OXIDE_ESPI_ROLE_IPCC:
		en->en_mode = FCH_ESPI_M_PASSIVE;
		(void) fch_espi_iomux(en, false);
		break;
	default:
		if ((fch_espi_force_passive & (1U << unit)) != 0) {
			en->en_mode = FCH_ESPI_M_PASSIVE;
			(void) fch_espi_iomux(en, false);
			break;
		}
		/* probe(9E) does not let us get here. */
		dev_err(dip, CE_WARN, "controller %u has no role", unit);
		goto err;
	}

	if (en->en_mode == FCH_ESPI_M_OWNER &&
	    ddi_create_minor_node(dip, FCH_ESPI_CTL_MINOR_NAME, S_IFCHR, inst,
	    DDI_PSEUDO, 0) != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "failed to create minor node");
		goto err;
	}

	en->en_ndis = ndis_init(dip, "fch_espi", NDIS_UA_HEX,
	    fch_espi_children, ARRAY_SIZE(fch_espi_children),
	    &fch_espi_ndis_ops, en, 0);

	fch_espi_set_props(en);
	fch_espi_report(en);
	ddi_report_dev(dip);
	return (DDI_SUCCESS);

err:
	x_ddi_reg_block_free(&en->en_regs);
	mutex_destroy(&en->en_open_lock);
	mutex_destroy(&en->en_lock);
	ddi_set_driver_private(dip, NULL);
	ddi_soft_state_free(fch_espi_state, inst);
	return (DDI_FAILURE);
}

static int
fch_espi_detach(dev_info_t *dip, ddi_detach_cmd_t cmd)
{
	const int inst = ddi_get_instance(dip);
	fch_espi_t *en;

	switch (cmd) {
	case DDI_DETACH:
		break;
	case DDI_SUSPEND:
		return (DDI_SUCCESS);
	default:
		return (DDI_FAILURE);
	}

	en = ddi_get_soft_state(fch_espi_state, inst);
	if (en == NULL || en->en_dip != dip) {
		dev_err(dip, CE_WARN, "asked to detach instance with no state");
		return (DDI_FAILURE);
	}

	mutex_enter(&en->en_open_lock);
	if (en->en_open) {
		mutex_exit(&en->en_open_lock);
		return (DDI_FAILURE);
	}
	mutex_exit(&en->en_open_lock);

	/*
	 * The link to the target is left as it is. A later attach starts again
	 * with a controller reset.
	 */
	ddi_remove_minor_node(dip, NULL);
	ddi_prop_remove_all(dip);
	ndis_fini(en->en_ndis);
	x_ddi_reg_block_free(&en->en_regs);
	mutex_destroy(&en->en_open_lock);
	mutex_destroy(&en->en_lock);
	ddi_set_driver_private(dip, NULL);
	ddi_soft_state_free(fch_espi_state, inst);
	return (DDI_SUCCESS);
}

static struct bus_ops fch_espi_bus_ops = {
	.busops_rev = BUSO_REV,
	.bus_dma_map = ddi_no_dma_map,
	.bus_dma_allochdl = ddi_no_dma_allochdl,
	.bus_dma_freehdl = ddi_no_dma_freehdl,
	.bus_dma_bindhdl = ddi_no_dma_bindhdl,
	.bus_dma_unbindhdl = ddi_no_dma_unbindhdl,
	.bus_dma_flush = ddi_no_dma_flush,
	.bus_dma_win = ddi_no_dma_win,
	.bus_dma_ctl = ddi_no_dma_mctl,
	.bus_prop_op = ddi_bus_prop_op,
	.bus_ctl = fch_espi_bus_ctl,
	.bus_config = fch_espi_bus_config,
	.bus_unconfig = fch_espi_bus_unconfig
};

static struct cb_ops fch_espi_cb_ops = {
	.cb_open = fch_espi_open,
	.cb_close = fch_espi_close,
	.cb_strategy = nodev,
	.cb_print = nodev,
	.cb_dump = nodev,
	.cb_read = nodev,
	.cb_write = nodev,
	.cb_ioctl = fch_espi_ioctl,
	.cb_devmap = nodev,
	.cb_mmap = nodev,
	.cb_segmap = nodev,
	.cb_chpoll = nochpoll,
	.cb_prop_op = ddi_prop_op,
	.cb_flag = D_MP | D_64BIT,
	.cb_rev = CB_REV,
	.cb_aread = nodev,
	.cb_awrite = nodev
};

static struct dev_ops fch_espi_dev_ops = {
	.devo_rev = DEVO_REV,
	.devo_refcnt = 0,
	.devo_getinfo = fch_espi_getinfo,
	.devo_identify = nulldev,
	.devo_probe = fch_espi_probe,
	.devo_attach = fch_espi_attach,
	.devo_detach = fch_espi_detach,
	.devo_reset = nodev,
	.devo_cb_ops = &fch_espi_cb_ops,
	.devo_bus_ops = &fch_espi_bus_ops,
	.devo_quiesce = ddi_quiesce_not_needed
};

static struct modldrv fch_espi_modldrv = {
	.drv_modops = &mod_driverops,
	.drv_linkinfo = "FCH eSPI Nexus Driver",
	.drv_dev_ops = &fch_espi_dev_ops
};

static struct modlinkage fch_espi_modlinkage = {
	.ml_rev = MODREV_1,
	.ml_linkage = { &fch_espi_modldrv, NULL }
};

int
_init(void)
{
	int ret;

	ret = ddi_soft_state_init(&fch_espi_state, sizeof (fch_espi_t),
	    FCH_MAX_ESPI);
	if (ret != 0)
		return (ret);

	fch_espi_pin_map();

	if ((ret = mod_install(&fch_espi_modlinkage)) != 0)
		ddi_soft_state_fini(&fch_espi_state);

	return (ret);
}

int
_info(struct modinfo *modinfop)
{
	return (mod_info(&fch_espi_modlinkage, modinfop));
}

int
_fini(void)
{
	int ret;

	if ((ret = mod_remove(&fch_espi_modlinkage)) == 0)
		ddi_soft_state_fini(&fch_espi_state);

	return (ret);
}
