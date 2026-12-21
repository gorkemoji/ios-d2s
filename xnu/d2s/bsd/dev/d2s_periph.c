/*
 * Samsung Galaxy Note 10+ (d2s / SM-N975F, Exynos 9825) peripheral bring-up:
 *   - S2MPB02 flashlight / torch controller (hsi2c@10920000 gpp6-0/1 @ 0x59,
 *     torch1-gpio gpp3-1, flash1-gpio gpg0-7) -> kern.d2s_torch
 *   - USB DWC3 (0x10c00000) & pd-fsys0a (0x15862200) read-only probe -> kern.d2s_usb_stat
 *   - microSD dwmmc2 (0x13d00000) & card-detect (gpa1-5) read-only probe -> kern.d2s_sd_stat
 *
 * SPDX-License-Identifier: APSL-2.0
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/reboot.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <netinet/in.h>
#include <sys/kpi_socket.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <libkern/libkern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size,
    unsigned int flags);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern int reboot_kernel(int howto, char *message);
extern void d2s_usbmux_notify(bool up);
extern int d2s_sdmedia_publish(unsigned unit, int major, uint64_t whole_blocks,
    uint64_t part_start, uint64_t part_blocks, unsigned part_type, int writable);

static LCK_GRP_DECLARE(periph_lck_grp, "d2s_periph");
static LCK_MTX_DECLARE(periph_lock, &periph_lck_grp);

static inline uint32_t
pr_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static inline void
pr_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dmb oshst" ::: "memory");
}

/* ---- Safe open-drain GPIO bit-bang I2C (same protocol as a5xelte_touch.c) ---- */

struct d2s_bb_bus {
	vm_offset_t base;
	uint32_t bank;
	uint8_t scl;
	uint8_t sda;
	bool stuck;
};

static void
bb_mode(struct d2s_bb_bus *g, uint8_t pin, uint32_t out_low)
{
	uint32_t shift = (uint32_t)pin * 4u;
	uint32_t con = pr_rd(g->base, g->bank);
	con = (con & ~(0xfu << shift)) | (out_low ? (1u << shift) : 0u);
	pr_wr(g->base, g->bank, con);
	delay(2);
}

static bool
bb_high(struct d2s_bb_bus *g, uint8_t pin)
{
	return (pr_rd(g->base, g->bank + 4u) & (1u << pin)) != 0;
}

static void
bb_scl_rel(struct d2s_bb_bus *g)
{
	bb_mode(g, g->scl, 0);
	for (unsigned i = 0; i < 400 && !bb_high(g, g->scl); i++) {
		delay(1);
	}
	if (!bb_high(g, g->scl)) {
		g->stuck = true;
	}
}

static bool
bb_start(struct d2s_bb_bus *g)
{
	bb_mode(g, g->sda, 0);
	bb_scl_rel(g);
	if (!bb_high(g, g->sda)) {
		g->stuck = true;
	}
	if (g->stuck) {
		return false;
	}
	bb_mode(g, g->sda, 1);
	delay(2);
	bb_mode(g, g->scl, 1);
	return true;
}

static void
bb_stop(struct d2s_bb_bus *g)
{
	bb_mode(g, g->sda, 1);
	bb_scl_rel(g);
	bb_mode(g, g->sda, 0);
	delay(2);
}

static bool
bb_put(struct d2s_bb_bus *g, uint8_t v)
{
	for (int i = 7; i >= 0; i--) {
		bb_mode(g, g->sda, ((v >> i) & 1u) ? 0u : 1u);
		bb_scl_rel(g);
		if (g->stuck) {
			return false;
		}
		bb_mode(g, g->scl, 1);
	}
	bb_mode(g, g->sda, 0);
	bb_scl_rel(g);
	if (g->stuck) {
		return false;
	}
	bool ack = !bb_high(g, g->sda);
	bb_mode(g, g->scl, 1);
	return ack;
}

static uint8_t
bb_get(struct d2s_bb_bus *g, bool ack_more)
{
	uint8_t v = 0;
	bb_mode(g, g->sda, 0);
	for (unsigned i = 0; i < 8; i++) {
		bb_scl_rel(g);
		if (g->stuck) {
			return 0;
		}
		v = (uint8_t)((v << 1) | (bb_high(g, g->sda) ? 1u : 0u));
		bb_mode(g, g->scl, 1);
	}
	bb_mode(g, g->sda, ack_more ? 1u : 0u);
	bb_scl_rel(g);
	if (g->stuck) {
		return 0;
	}
	bb_mode(g, g->scl, 1);
	return v;
}

static bool
bb_i2c_xfer(struct d2s_bb_bus *g, uint8_t addr, const uint8_t *w, unsigned wlen,
    uint8_t *r, unsigned rlen)
{
	g->stuck = false;
	uint32_t dat = pr_rd(g->base, g->bank + 4u);
	dat &= ~((1u << g->scl) | (1u << g->sda));
	pr_wr(g->base, g->bank + 4u, dat);
	bool ok = true;
	if (wlen > 0) {
		ok = bb_start(g) && bb_put(g, (uint8_t)(addr << 1));
		for (unsigned i = 0; ok && i < wlen; i++) {
			ok = bb_put(g, w[i]);
		}
		if (!rlen || !ok) {
			bb_stop(g);
		}
	}
	if (ok && rlen > 0) {
		ok = bb_start(g) && bb_put(g, (uint8_t)((addr << 1) | 1u));
		for (unsigned i = 0; ok && i < rlen; i++) {
			r[i] = bb_get(g, i + 1 < rlen);
			if (g->stuck) {
				ok = false;
			}
		}
		bb_stop(g);
	}
	return ok && !g->stuck;
}

/* ---- S2MPB02 Flashlight / Torch (kern.d2s_torch) ---- */

#define CMU_TOP_PA              0x1A240000ULL
#define CMU_PERIC1_PA           0x10800000ULL
#define PIN_PERIC1_PA           0x10830000ULL
#define PIN_PERIC0_PA           0x10430000ULL
#define BANK_GPP6_OFF           0x040u   /* hsi2c@10920000: gpp6-0 SCL, gpp6-1 SDA */
#define BANK_GPP3_OFF           0x060u   /* torch1-gpio: gpp3-1 */
#define BANK_GPG0_OFF           0x080u   /* flash1-gpio: gpg0-7 */
#define S2MPB02_ADDR            0x59u

static vm_offset_t g_cmu_top, g_cmu_p1, g_pin_p1, g_pin_p0;
static char torch_last_op[128] = "init";

static void
gate_open(vm_offset_t cmu, uint32_t off)
{
	uint32_t v = pr_rd(cmu, off);
	if ((v & (1u << 21)) == 0) {
		pr_wr(cmu, off, (v & ~(1u << 28)) | (1u << 20) | (1u << 21));
	}
}

static void
qch_open(vm_offset_t cmu, uint32_t off)
{
	uint32_t v = pr_rd(cmu, off);
	if ((v & 2u) == 0) {
		pr_wr(cmu, off, v | 2u);
	}
}

static bool
torch_map_init(void)
{
	if (!g_cmu_top) g_cmu_top = ml_io_map(CMU_TOP_PA, 0x3000);
	if (!g_cmu_p1)  g_cmu_p1  = ml_io_map(CMU_PERIC1_PA, 0x4000);
	if (!g_pin_p1)  g_pin_p1  = ml_io_map(PIN_PERIC1_PA, 0x1000);
	if (!g_pin_p0)  g_pin_p0  = ml_io_map(PIN_PERIC0_PA, 0x1000);
	if (!g_cmu_top || !g_cmu_p1 || !g_pin_p1 || !g_pin_p0) {
		return false;
	}
	gate_open(g_cmu_top, 0x20c4u); /* PERIC1_BUS */
	gate_open(g_cmu_top, 0x20c8u); /* PERIC1_IP */
	gate_open(g_cmu_p1,  0x2030u); /* GPIO_PERIC1_PCLK */
	qch_open(g_cmu_p1,   0x3010u); /* GPIO_PERIC1_QCH */
	return true;
}

static void
set_gpio_out(vm_offset_t pin_base, uint32_t bank_off, uint8_t pin, bool high)
{
	uint32_t shift = (uint32_t)pin * 4u;
	uint32_t dat = pr_rd(pin_base, bank_off + 4u);
	if (high) {
		dat |= (1u << pin);
	} else {
		dat &= ~(1u << pin);
	}
	pr_wr(pin_base, bank_off + 4u, dat);
	uint32_t con = pr_rd(pin_base, bank_off);
	con = (con & ~(0xfu << shift)) | (1u << shift); /* 1 = OUTPUT */
	pr_wr(pin_base, bank_off, con);
}

static bool
parse_hex_u8(const char *s, uint8_t *out)
{
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	if (!s[0]) {
		return false;
	}
	uint32_t v = 0;
	for (; *s; s++) {
		char c = *s;
		uint32_t d;
		if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
		else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
		else return false;
		v = (v << 4) | d;
		if (v > 0xffu) return false;
	}
	*out = (uint8_t)v;
	return true;
}

static int
sysctl_d2s_torch SYSCTL_HANDLER_ARGS
{
	int err;
	char buf[768];

	if (req->newptr == USER_ADDR_NULL) {
		lck_mtx_lock(&periph_lock);
		if (!torch_map_init()) {
			lck_mtx_unlock(&periph_lock);
			return ENXIO;
		}
		uint32_t gpp3_con = pr_rd(g_pin_p0, BANK_GPP3_OFF);
		uint32_t gpp3_dat = pr_rd(g_pin_p0, BANK_GPP3_OFF + 4u);
		uint32_t gpg0_con = pr_rd(g_pin_p0, BANK_GPG0_OFF);
		uint32_t gpg0_dat = pr_rd(g_pin_p0, BANK_GPG0_OFF + 4u);

		struct d2s_bb_bus bus = { g_pin_p1, BANK_GPP6_OFF, 0, 1, false };
		uint32_t gpp6_saved = pr_rd(g_pin_p1, BANK_GPP6_OFF);
		uint8_t r0 = 0x00, regs[48] = {0};
		bool ack = bb_i2c_xfer(&bus, S2MPB02_ADDR, &r0, 1, regs, sizeof(regs));
		pr_wr(g_pin_p1, BANK_GPP6_OFF, gpp6_saved);

		int pos = snprintf(buf, sizeof(buf),
		    "last='%s' torch_gpio(gpp3-1 con=%u dat=%u) flash_gpio(gpg0-7 con=%u dat=%u) s2mpb02@59 ack=%d stuck=%d",
		    torch_last_op,
		    (gpp3_con >> 4) & 0xfu, (gpp3_dat >> 1) & 1u,
		    (gpg0_con >> 28) & 0xfu, (gpg0_dat >> 7) & 1u,
		    ack ? 1 : 0, bus.stuck ? 1 : 0);
		if (ack) {
			pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, " regs[00..2f]=");
			for (unsigned i = 0; i < sizeof(regs) && pos + 4 < (int)sizeof(buf); i++) {
				pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s%02x",
				    (i && (i % 16 == 0)) ? " " : "", regs[i]);
			}
		}
		lck_mtx_unlock(&periph_lock);
		return SYSCTL_OUT(req, buf, strlen(buf) + 1);
	}

	char cmd[64];
	size_t n = req->newlen;
	if (n == 0 || n >= sizeof(cmd)) {
		return EINVAL;
	}
	err = SYSCTL_IN(req, cmd, n);
	if (err) {
		return err;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
		cmd[--n] = '\0';
	}

	lck_mtx_lock(&periph_lock);
	if (!torch_map_init()) {
		lck_mtx_unlock(&periph_lock);
		return ENXIO;
	}

	if (strcmp(cmd, "0") == 0 || strcmp(cmd, "off") == 0 || strcmp(cmd, "gpio=0") == 0) {
		set_gpio_out(g_pin_p0, BANK_GPP3_OFF, 1, false);
		snprintf(torch_last_op, sizeof(torch_last_op), "off (gpp3-1=0)");
		err = 0;
	} else if (strcmp(cmd, "1") == 0 || strcmp(cmd, "on") == 0 || strcmp(cmd, "gpio=1") == 0) {
		set_gpio_out(g_pin_p0, BANK_GPP3_OFF, 1, true);
		snprintf(torch_last_op, sizeof(torch_last_op), "on (gpp3-1=1)");
		err = 0;
	} else if (strcmp(cmd, "flash=0") == 0) {
		set_gpio_out(g_pin_p0, BANK_GPG0_OFF, 7, false);
		snprintf(torch_last_op, sizeof(torch_last_op), "flash=0 (gpg0-7=0)");
		err = 0;
	} else if (strcmp(cmd, "flash=1") == 0) {
		set_gpio_out(g_pin_p0, BANK_GPG0_OFF, 7, true);
		snprintf(torch_last_op, sizeof(torch_last_op), "flash=1 (gpg0-7=1)");
		err = 0;
	} else if (strncmp(cmd, "reg=", 4) == 0) {
		char *sp = strchr(cmd, ' ');
		if (!sp || strncmp(sp + 1, "val=", 4) != 0) {
			err = EINVAL;
		} else {
			*sp = '\0';
			uint8_t r = 0, v = 0;
			if (!parse_hex_u8(cmd + 4, &r) || !parse_hex_u8(sp + 5, &v)) {
				err = EINVAL;
			} else {
				struct d2s_bb_bus bus = { g_pin_p1, BANK_GPP6_OFF, 0, 1, false };
				uint32_t gpp6_saved = pr_rd(g_pin_p1, BANK_GPP6_OFF);
				uint8_t wr[2] = { r, v };
				uint8_t rb = 0;
				bool ok = bb_i2c_xfer(&bus, S2MPB02_ADDR, wr, 2, NULL, 0) &&
				          bb_i2c_xfer(&bus, S2MPB02_ADDR, &r, 1, &rb, 1);
				pr_wr(g_pin_p1, BANK_GPP6_OFF, gpp6_saved);
				snprintf(torch_last_op, sizeof(torch_last_op),
				    "reg=%02x val=%02x ok=%d rb=%02x", r, v, ok ? 1 : 0, rb);
				err = ok ? 0 : EIO;
			}
		}
	} else {
		err = EINVAL;
	}
	lck_mtx_unlock(&periph_lock);
	return err;
}

/* ---- USB DWC3 Probe & Polled EP0 Gadget (kern.d2s_usb_stat, kern.d2s_usb_cmd) ---- */

#define PMU_PA                  0x15860000ULL
#define PMU_USBDRD_PHY          0x072cu
#define PMU_DP_PHY              0x0704u
#define PMU_PD_FSYS0A_CFG       0x2200u
#define PMU_PD_FSYS0A_STAT      0x2204u
#define PMU_PD_FSYS0A_STATES    0x2208u
#define DWC3_PA                 0x10C00000ULL
#define USBPHY_PA               0x10B00000ULL

#define DWC_GSBUSCFG0           0xc100u
#define DWC_GSBUSCFG1           0xc104u
#define DWC_GCTL                0xc110u
#define DWC_GSNPSID             0xc120u
#define DWC_GUCTL               0xc12cu
#define DWC_GHWPARAMS0          0xc140u
#define DWC_GSTS                0xc118u
#define DWC_GUSB2PHYCFG         0xc200u
#define DWC_GUSB3PIPECTL        0xc2c0u
#define DWC_GEVNTADRLO          0xc400u
#define DWC_GEVNTADRHI          0xc404u
#define DWC_GEVNTSIZ            0xc408u
#define DWC_GEVNTCOUNT          0xc40cu
#define DWC_GFLADJ              0xc630u
#define DWC_DCFG                0xc700u
#define DWC_DCTL                0xc704u
#define DWC_DEVTEN              0xc708u
#define DWC_DSTS                0xc70cu
#define DWC_DALEPENA            0xc720u
#define DWC_DEPCMDPAR2(n)       (0xc800u + 0x10u * (n))
#define DWC_DEPCMDPAR1(n)       (0xc804u + 0x10u * (n))
#define DWC_DEPCMDPAR0(n)       (0xc808u + 0x10u * (n))
#define DWC_DEPCMD(n)           (0xc80cu + 0x10u * (n))

#define DCTL_RUN_STOP           (1u << 31)
#define DCTL_CSFTRST            (1u << 30)
#define DSTS_DEVCTRLHLT         (1u << 22)

#define DEPCMD_SETEPCONFIG      1u
#define DEPCMD_SETTRANSFRESOURCE 2u
#define DEPCMD_SETSTALL         4u
#define DEPCMD_CLEARSTALL       5u
#define DEPCMD_STARTTRANSFER    6u
#define DEPCMD_ENDTRANSFER      8u
#define DEPCMD_DEPSTARTCFG      9u
#define DEPCMD_CMDACT           (1u << 10)
#define DEPCMD_HIPRI_FORCERM    (1u << 11)
#define DEPCMD_PARAM(x)         ((uint32_t)(x) << 16)
#define DEPCMD_RSC_IDX(x)       (((x) >> 16) & 0x7fu)

#define TRB_HWO                 (1u << 0)
#define TRB_LST                 (1u << 1)
#define TRB_ISP_IMI             (1u << 10)
#define TRB_IOC                 (1u << 11)
#define TRBCTL_NORMAL           (1u << 4)
#define TRBCTL_SETUP            (2u << 4)
#define TRBCTL_STATUS2          (3u << 4)
#define TRBCTL_STATUS3          (4u << 4)
#define TRBCTL_DATA             (5u << 4)

#define PEP_MUX_OUT             2u
#define PEP_MUX_IN              3u

#define UD_EVT_OFF              0x0000u
#define UD_EVT_SIZE             0x1000u
#define UD_TRB_OUT              0x1000u
#define UD_TRB_IN               0x1040u
#define UD_TRB_MUX_OUT          0x1080u
#define UD_TRB_MUX_IN           0x10c0u
#define UD_SETUP                0x1200u
#define UD_DATA                 0x1300u
#define UD_MUX_OUT              0x2000u
#define UD_MUX_IN               0x6000u
#define UD_MUX_BUF              16384u
#define UD_SIZE                 0xC000u

static vm_offset_t g_pmu, g_dwc3, g_usbphy;

static struct {
	vm_offset_t dma;
	uint64_t    dma_pa;
	uint32_t    evt_pos;
	volatile bool run;
	volatile bool want_replug;
	bool        thread_started;
	int         sleep_chan;
	enum { UEP0_SETUP, UEP0_DATA, UEP0_WAIT_STATUS2, UEP0_WAIT_STATUS3, UEP0_STATUS } state;
	bool        data_in;
	uint32_t    events;
	uint32_t    setups;
	uint32_t    last_ev;
	int         start_rc;
	uint32_t    ev_log[6];
	uint32_t    speed;
	uint32_t    addr;
	bool        configured;
	uint8_t     mux_halted; /* bit 0: 0x01 OUT, bit 1: 0x81 IN */
	bool        mux_zlp;
	uint32_t    mux_rx_pending;
	uint64_t    mux_tx_bytes;
	uint64_t    mux_rx_bytes;
	struct {
		bool     active;
		uint32_t rsc;
		uint32_t len;
	} ep[4];
	uint32_t    u2_before;
	uint32_t    u2_after;
	uint32_t    ep_fail_step;
	uint32_t    ep_fail_val;
	char        status[128];
} g_ud = { .status = "stopped" };

/* ---- In-kernel Apple usbmux v2 bridge -> 127.0.0.1:62078 (lockdownd) ---- */

#define D2S_MUX_MAX             65536u
#define D2S_MUX_MAGIC           0xfeedfaceu
#define D2S_MQ                  16u
#define D2S_MC                  16u
#define D2S_MW                  65536u

static inline uint16_t
d2s_mux_get16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t
d2s_mux_get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void
d2s_mux_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline void
d2s_mux_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline int
d2s_mux_frame(const uint8_t *p, size_t n, int version)
{
	if (n < 8) {
		return 0;
	}
	uint32_t len = d2s_mux_get32(p + 4);
	uint32_t header = version >= 2 ? 16u : 8u;
	if (len < header || len > D2S_MUX_MAX) {
		return -1;
	}
	if (n < header) {
		return 0;
	}
	if (version >= 2 && d2s_mux_get32(p + 8) != D2S_MUX_MAGIC) {
		return -1;
	}
	return n < len ? 0 : (int)len;
}

struct d2s_mux_packet {
	size_t  len;
	uint8_t bytes[D2S_MUX_MAX];
};

struct d2s_mux_conn {
	socket_t so;
	uint16_t host, port;
	uint32_t seq, ack, una, window;
	size_t   pending;
	bool     connecting, synack, established, ack_due;
	uint64_t deadline;
	uint8_t *input;
};

static LCK_GRP_DECLARE(d2s_mux_grp, "d2s-usbmux");
static LCK_SPIN_DECLARE(d2s_mux_lock, &d2s_mux_grp);
static struct d2s_mux_packet *g_mq_rx, *g_mq_tx;
static struct d2s_mux_conn *g_mc;
static uint32_t g_rxhead, g_rxtail, g_txhead, g_txtail, g_mux_gen, g_mux_wgen;
static int g_mux_wake;
static uint32_t g_mux_activity;
static bool g_mux_started, g_mux_link;
static unsigned g_mux_ver;
static bool g_lockdown_refused;
static uint64_t g_lockdown_probe_at;
static uint16_t g_mux_txseq, g_mux_rxseq;
static uint64_t g_mux_pkts, g_mux_conns, g_mux_bad;
static uint8_t g_mux_asm[D2S_MUX_MAX], g_mux_out[D2S_MUX_MAX];
static size_t g_mux_assembled;

static bool
d2s_mux_enqueue(const uint8_t *bytes, size_t length)
{
	bool ok = false;
	lck_spin_lock(&d2s_mux_lock);
	if (g_mux_link && g_mux_wgen == g_mux_gen && g_mq_tx &&
	    (g_txhead - g_txtail) < D2S_MQ && length <= D2S_MUX_MAX) {
		struct d2s_mux_packet *p = &g_mq_tx[g_txhead % D2S_MQ];
		p->len = length;
		memcpy(p->bytes, bytes, length);
		g_txhead++;
		ok = true;
	}
	lck_spin_unlock(&d2s_mux_lock);
	if (ok) {
		thread_wakeup(&g_ud.sleep_chan);
	}
	return ok;
}

static size_t
d2s_usbmux_tx(uint8_t *bytes, size_t cap)
{
	size_t n = 0;
	lck_spin_lock(&d2s_mux_lock);
	if (g_mq_tx && g_txtail != g_txhead && g_mq_tx[g_txtail % D2S_MQ].len <= cap) {
		n = g_mq_tx[g_txtail % D2S_MQ].len;
		memcpy(bytes, g_mq_tx[g_txtail % D2S_MQ].bytes, n);
		g_txtail++;
	}
	lck_spin_unlock(&d2s_mux_lock);
	return n;
}

static bool
d2s_usbmux_rx(const uint8_t *bytes, size_t length)
{
	bool ok = false;
	lck_spin_lock(&d2s_mux_lock);
	if (g_mux_link && g_mq_rx && (g_rxhead - g_rxtail) < D2S_MQ && length <= D2S_MUX_MAX) {
		struct d2s_mux_packet *p = &g_mq_rx[g_rxhead % D2S_MQ];
		p->len = length;
		memcpy(p->bytes, bytes, length);
		g_rxhead++;
		ok = true;
	}
	lck_spin_unlock(&d2s_mux_lock);
	if (ok) {
		thread_wakeup(&g_mux_wake);
	}
	return ok;
}

static size_t
d2s_mux_header(uint32_t proto, size_t payload)
{
	size_t h = g_mux_ver >= 2 ? 16u : 8u;
	memset(g_mux_out, 0, h);
	d2s_mux_put32(g_mux_out, proto);
	d2s_mux_put32(g_mux_out + 4, (uint32_t)(h + payload));
	if (g_mux_ver >= 2) {
		d2s_mux_put32(g_mux_out + 8, D2S_MUX_MAGIC);
		d2s_mux_put16(g_mux_out + 12, g_mux_txseq);
		d2s_mux_put16(g_mux_out + 14, g_mux_rxseq);
	}
	return h;
}

static bool
d2s_mux_tcp(struct d2s_mux_conn *c, uint8_t flags, const uint8_t *data, size_t n)
{
	size_t h = d2s_mux_header(6, 20 + n);
	uint8_t *t = g_mux_out + h;
	memset(t, 0, 20);
	d2s_mux_put16(t, c->port);
	d2s_mux_put16(t + 2, c->host);
	d2s_mux_put32(t + 4, c->seq);
	d2s_mux_put32(t + 8, c->ack);
	t[12] = 0x50;
	t[13] = flags;
	d2s_mux_put16(t + 14, (uint16_t)((D2S_MW - c->pending) >> 8));
	if (n) {
		memcpy(t + 20, data, n);
	}
	bool ok = d2s_mux_enqueue(g_mux_out, h + 20 + n);
	if (ok) {
		g_mux_txseq++;
	}
	return ok;
}

static void
d2s_mux_close(struct d2s_mux_conn *c, bool reset)
{
	if (reset) {
		(void)d2s_mux_tcp(c, 4, NULL, 0);
	}
	if (c->so) {
		sock_close(c->so);
	}
	uint8_t *input = c->input;
	memset(c, 0, sizeof(*c));
	c->input = input;
}

static void
d2s_mux_reset(void)
{
	for (unsigned i = 0; i < D2S_MC; i++) {
		d2s_mux_close(&g_mc[i], false);
	}
	g_mux_ver = 0;
	g_mux_txseq = 0;
	g_mux_rxseq = 0xffff;
	g_mux_assembled = 0;
}

static void
d2s_mux_input(const uint8_t *p, size_t length)
{
	uint32_t protocol = d2s_mux_get32(p);
	size_t h = g_mux_ver >= 2 ? 16u : 8u;
	if (g_mux_ver >= 2) {
		g_mux_rxseq = d2s_mux_get16(p + 12);
	}
	if (protocol == 0) {
		if (length != 20 || g_mux_ver || d2s_mux_get32(p + 8) < 1) {
			g_mux_bad++;
			return;
		}
		size_t n = d2s_mux_header(0, 12);
		d2s_mux_put32(g_mux_out + n, 2);
		d2s_mux_put32(g_mux_out + n + 4, 0);
		d2s_mux_put32(g_mux_out + n + 8, 0);
		if (d2s_mux_enqueue(g_mux_out, n + 12)) {
			g_mux_ver = 2;
			g_mux_txseq = 0;
			g_mux_rxseq = 0xffff;
			printf("D2S USBMUX: version 2 negotiated\n");
		}
		return;
	}
	if (protocol == 2) {
		if (g_mux_ver == 2 && length == 17 && p[16] == 7) {
			g_mux_txseq = 0;
			g_mux_rxseq = 0;
		} else {
			g_mux_bad++;
		}
		return;
	}
	if (protocol != 6 || !g_mux_ver || length < h + 20) {
		g_mux_bad++;
		return;
	}
	const uint8_t *t = p + h;
	size_t th = (size_t)(t[12] >> 4) * 4u;
	if (th < 20 || th > length - h) {
		g_mux_bad++;
		return;
	}
	size_t n = length - h - th;
	uint16_t host = d2s_mux_get16(t), port = d2s_mux_get16(t + 2);
	uint32_t seq = d2s_mux_get32(t + 4), ack = d2s_mux_get32(t + 8);
	uint32_t window = (uint32_t)d2s_mux_get16(t + 14) << 8;
	uint8_t flags = t[13];
	struct d2s_mux_conn *c = NULL;
	for (unsigned i = 0; i < D2S_MC; i++) {
		if (g_mc[i].so && g_mc[i].host == host && g_mc[i].port == port) {
			c = &g_mc[i];
			break;
		}
	}
	if (flags & 4) {
		if (c) {
			d2s_mux_close(c, false);
		}
		return;
	}
	if ((flags & 2) && !c) {
		for (unsigned i = 0; i < D2S_MC; i++) {
			if (!g_mc[i].so) {
				c = &g_mc[i];
				break;
			}
		}
		if (!c) {
			struct d2s_mux_conn rejected = { .host = host, .port = port, .ack = seq + 1 };
			(void)d2s_mux_tcp(&rejected, 4, NULL, 0);
			return;
		}
		uint8_t *input = c->input;
		memset(c, 0, sizeof(*c));
		c->input = input;
		c->host = host;
		c->port = port;
		c->ack = seq + 1;
		c->window = window;
		int error = sock_socket(PF_INET, SOCK_STREAM, 0, NULL, NULL, &c->so);
		struct sockaddr_in a = {
			.sin_len = sizeof(a),
			.sin_family = AF_INET,
			.sin_port = htons(port),
			.sin_addr.s_addr = htonl(0x7f000001u)
		};
		if (!error) {
			error = sock_connect(c->so, (struct sockaddr *)&a, MSG_DONTWAIT);
		}
		if (error && error != EINPROGRESS) {
			if (port == 62078) {
				g_lockdown_refused = true;
			}
			d2s_mux_close(c, true);
			return;
		}
		c->connecting = true;
		uint64_t timeout;
		nanoseconds_to_absolutetime(3ULL * NSEC_PER_SEC, &timeout);
		c->deadline = mach_absolute_time() + timeout;
		g_mux_conns++;
		printf("D2S USBMUX: host port %u -> native port %u\n", host, port);
		return;
	}
	if (!c) {
		return;
	}
	if (flags != 0x10) {
		d2s_mux_close(c, true);
		return;
	}
	if ((int32_t)(ack - c->una) >= 0 && (int32_t)(c->seq - ack) >= 0) {
		c->una = ack;
		if (c->synack && ack == 1) {
			c->established = true;
		}
	}
	c->window = window;
	if (seq != c->ack) {
		c->ack_due = true;
		return;
	}
	if (n > D2S_MW - c->pending) {
		d2s_mux_close(c, true);
		return;
	}
	if (n) {
		memcpy(c->input + c->pending, t + th, n);
		c->pending += n;
		c->ack += (uint32_t)n;
		c->ack_due = true;
	}
}

static void
d2s_mux_stream(const uint8_t *p, size_t n)
{
	while (n) {
		size_t take = D2S_MUX_MAX - g_mux_assembled;
		if (take > n) {
			take = n;
		}
		if (!take) {
			g_mux_bad++;
			d2s_mux_reset();
			return;
		}
		memcpy(g_mux_asm + g_mux_assembled, p, take);
		g_mux_assembled += take;
		p += take;
		n -= take;
		for (;;) {
			int packet = d2s_mux_frame(g_mux_asm, g_mux_assembled, (int)g_mux_ver);
			if (packet < 0) {
				g_mux_bad++;
				d2s_mux_reset();
				return;
			}
			if (!packet) {
				break;
			}
			d2s_mux_input(g_mux_asm, (size_t)packet);
			g_mux_pkts++;
			g_mux_assembled -= (size_t)packet;
			memmove(g_mux_asm, g_mux_asm + packet, g_mux_assembled);
		}
	}
}

static void
d2s_mux_poll(struct d2s_mux_conn *c)
{
	if (!c->so) {
		return;
	}
	if (c->connecting) {
		if (!sock_isconnected(c->so)) {
			int error = 0;
			int size = sizeof(error);
			(void)sock_getsockopt(c->so, SOL_SOCKET, SO_ERROR, &error, &size);
			if (error || mach_absolute_time() > c->deadline) {
				if (c->port == 62078) {
					g_lockdown_refused = true;
				}
				d2s_mux_close(c, true);
			}
			return;
		}
		if (d2s_mux_tcp(c, 0x12, NULL, 0)) {
			c->seq = 1;
			c->connecting = false;
			c->synack = true;
		}
		return;
	}
	if (c->pending) {
		struct iovec iov = { .iov_base = c->input, .iov_len = c->pending };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t sent = 0;
		int error = sock_send(c->so, &msg, MSG_DONTWAIT, &sent);
		if (error && error != EWOULDBLOCK) {
			d2s_mux_close(c, true);
			return;
		}
		if (sent) {
			c->pending -= sent;
			memmove(c->input, c->input + sent, c->pending);
			c->ack_due = true;
		}
	}
	if (c->ack_due && d2s_mux_tcp(c, 0x10, NULL, 0)) {
		c->ack_due = false;
	}
	uint32_t flight = c->seq - c->una;
	if (!c->established || flight >= c->window) {
		return;
	}
	bool room;
	lck_spin_lock(&d2s_mux_lock);
	room = (g_txhead - g_txtail) < D2S_MQ;
	lck_spin_unlock(&d2s_mux_lock);
	if (!room) {
		return;
	}
	uint8_t data[4096];
	size_t cap = sizeof(data);
	if (cap > c->window - flight) {
		cap = c->window - flight;
	}
	struct iovec iov = { .iov_base = data, .iov_len = cap };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
	size_t received = 0;
	int error = sock_receive(c->so, &msg, MSG_DONTWAIT, &received);
	if (error == EWOULDBLOCK) {
		return;
	}
	if (error || !received) {
		d2s_mux_close(c, true);
		return;
	}
	g_mux_activity++;
	if (d2s_mux_tcp(c, 0x10, data, received)) {
		c->seq += (uint32_t)received;
	} else {
		d2s_mux_close(c, true);
	}
}

static void
d2s_mux_lockdown_probe(void)
{
	if (!g_lockdown_refused) {
		return;
	}
	uint64_t now = mach_absolute_time(), second;
	if (now < g_lockdown_probe_at) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	g_lockdown_probe_at = now + second;
	socket_t so = NULL;
	struct sockaddr_in a = {
		.sin_len = sizeof(a),
		.sin_family = AF_INET,
		.sin_port = htons(62078),
		.sin_addr.s_addr = htonl(0x7f000001u)
	};
	if (sock_socket(PF_INET, SOCK_STREAM, 0, NULL, NULL, &so)) {
		return;
	}
	int error = sock_connect(so, (struct sockaddr *)&a, 0);
	sock_close(so);
	if (error) {
		return;
	}
	g_lockdown_refused = false;
	printf("D2S USBMUX: lockdownd ready; requesting one-time USB replug\n");
	g_ud.want_replug = true;
	thread_wakeup(&g_ud.sleep_chan);
}

static void
d2s_mux_worker(__unused void *arg, __unused wait_result_t result)
{
	uint32_t seen = 0, activity = 0, quiet = 0;
	struct d2s_mux_packet *packet = kalloc_data(sizeof(*packet), Z_WAITOK | Z_ZERO);
	if (!packet) {
		return;
	}
	for (;;) {
		bool have = false, up;
		uint32_t gen;
		lck_spin_lock(&d2s_mux_lock);
		gen = g_mux_gen;
		up = g_mux_link;
		if (g_mq_rx && g_rxtail != g_rxhead) {
			memcpy(packet, &g_mq_rx[g_rxtail % D2S_MQ], sizeof(*packet));
			g_rxtail++;
			have = true;
		}
		lck_spin_unlock(&d2s_mux_lock);
		if (gen != seen) {
			d2s_mux_reset();
			seen = gen;
			g_mux_wgen = gen;
			d2s_usbmux_notify(up);
		}
		if (up) {
			if (have) {
				d2s_mux_stream(packet->bytes, packet->len);
			}
			for (unsigned i = 0; i < D2S_MC; i++) {
				d2s_mux_poll(&g_mc[i]);
			}
			d2s_mux_lockdown_probe();
		}
		if (have || activity != g_mux_activity) {
			activity = g_mux_activity;
			quiet = 0;
		} else if (quiet < 1000) {
			quiet++;
		}
		if (up && quiet < 50) {
			delay_for_interval(1, NSEC_PER_MSEC);
		} else {
			assert_wait_timeout((event_t)&g_mux_wake, THREAD_UNINT, up ? 20 : 100, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

static void
d2s_usbmux_link(bool up)
{
	if (!g_mux_started && up) {
		g_mq_rx = kalloc_data(sizeof(struct d2s_mux_packet) * D2S_MQ, Z_WAITOK | Z_ZERO);
		g_mq_tx = kalloc_data(sizeof(struct d2s_mux_packet) * D2S_MQ, Z_WAITOK | Z_ZERO);
		g_mc = kalloc_data(sizeof(struct d2s_mux_conn) * D2S_MC, Z_WAITOK | Z_ZERO);
		if (!g_mq_rx || !g_mq_tx || !g_mc) {
			printf("D2S USBMUX: allocation failed\n");
			return;
		}
		for (unsigned i = 0; i < D2S_MC; i++) {
			g_mc[i].input = kalloc_data(D2S_MW, Z_WAITOK | Z_ZERO);
			if (!g_mc[i].input) {
				printf("D2S USBMUX: conn buffer alloc failed\n");
				return;
			}
		}
		thread_t th;
		if (kernel_thread_start(d2s_mux_worker, NULL, &th) != KERN_SUCCESS) {
			return;
		}
		thread_deallocate(th);
		g_mux_started = true;
	}
	lck_spin_lock(&d2s_mux_lock);
	g_mux_link = up;
	g_mux_gen++;
	g_rxtail = g_rxhead;
	g_txtail = g_txhead;
	lck_spin_unlock(&d2s_mux_lock);
	thread_wakeup(&g_mux_wake);
	if (ml_get_interrupts_enabled()) {
		printf("D2S USBMUX: cable %s (pkts %llu, conns %llu, bad %llu)\n",
		    up ? "configured" : "disconnected", g_mux_pkts, g_mux_conns, g_mux_bad);
	}
}

static void
ud_sync(uint32_t off __unused, uint32_t len __unused)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
ud_sleep_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&g_ud.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	pr_wr(g_dwc3, DWC_DEPCMDPAR0(ep), p0);
	pr_wr(g_dwc3, DWC_DEPCMDPAR1(ep), p1);
	pr_wr(g_dwc3, DWC_DEPCMDPAR2(ep), p2);
	pr_wr(g_dwc3, DWC_DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 10000; i++) {
		uint32_t v = pr_rd(g_dwc3, DWC_DEPCMD(ep));
		if ((v & DEPCMD_CMDACT) == 0) {
			g_ud.ep_fail_val = v;
			return ((v >> 12) & 0xfu) ? -1 : 0;
		}
		delay(1);
	}
	g_ud.ep_fail_val = pr_rd(g_dwc3, DWC_DEPCMD(ep));
	return -2;
}

static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(g_ud.dma + trb);
	uint64_t bpa = g_ud.dma_pa + buf;
	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	ud_sync(trb, 16);
	if (len) {
		ud_sync(buf, len);
	}
	uint64_t tpa = g_ud.dma_pa + trb;
	int rc = ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
	g_ud.start_rc = rc;
	if (ep < 4) {
		if (rc == 0) {
			g_ud.ep[ep].active = true;
			g_ud.ep[ep].rsc = DEPCMD_RSC_IDX(g_ud.ep_fail_val);
			g_ud.ep[ep].len = len;
		} else {
			g_ud.ep[ep].active = false;
		}
	}
}

static void
ud_end_xfer(unsigned ep)
{
	if (ep >= 4 || !g_ud.ep[ep].active) {
		return;
	}
	(void)ud_epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | DEPCMD_PARAM(g_ud.ep[ep].rsc),
	    0, 0, 0);
	delay(100);
	g_ud.ep[ep].active = false;
}

static void
ud_start_ep0(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
	g_ud.state = UEP0_SETUP;
	ud_start_ep0(0, UD_SETUP, 8, TRBCTL_SETUP);
}

/* Apple Inc. iPhone (0x05AC:0x12A8) USB multiplexor descriptors */
static const uint8_t d2s_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
	0xac, 0x05, 0xa8, 0x12, 0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t d2s_qual_desc[10] = {
	10, 6, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 1, 0,
};

static uint32_t
ud_cfg_desc(uint8_t type, bool high_speed, uint8_t *out)
{
	uint16_t mps = high_speed ? 512u : 64u;
	const uint8_t d[32] = {
		9, type, 32, 0, 1, 1, 0, 0xc0, 250,
		9, 4, 0, 0, 2, 0xff, 0xfe, 0x02, 4,
		7, 5, 0x01, 0x02, (uint8_t)(mps & 0xff), (uint8_t)(mps >> 8), 0,
		7, 5, 0x81, 0x02, (uint8_t)(mps & 0xff), (uint8_t)(mps >> 8), 0,
	};
	memcpy(out, d, sizeof(d));
	return sizeof(d);
}

static const char *const d2s_usb_strings[] = {
	NULL,
	"Apple Inc.",
	"iPhone",
	"003d2f7d5def671470092646d0ee748c7052285d",
	"Apple USB Multiplexor",
};

static uint32_t
ud_string(unsigned idx, uint8_t *out)
{
	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
		return 4;
	}
	if (idx >= sizeof(d2s_usb_strings) / sizeof(d2s_usb_strings[0])) {
		return 0;
	}
	const char *s = d2s_usb_strings[idx];
	uint32_t n = 2;
	for (; *s && n < 126; s++) {
		out[n++] = (uint8_t)*s;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

static void
ud_bulk_down(void)
{
	if (g_dwc3) {
		ud_end_xfer(PEP_MUX_OUT);
		ud_end_xfer(PEP_MUX_IN);
		pr_wr(g_dwc3, DWC_DALEPENA,
		    pr_rd(g_dwc3, DWC_DALEPENA) & ~((1u << PEP_MUX_OUT) | (1u << PEP_MUX_IN)));
	}
	g_ud.ep[PEP_MUX_OUT].active = false;
	g_ud.ep[PEP_MUX_IN].active = false;
	g_ud.mux_zlp = false;
	g_ud.mux_rx_pending = 0;
	d2s_usbmux_link(false);
}

static void
ud_bulk_up(void)
{
	uint32_t mps = (g_ud.speed == 0) ? 512u : 64u;
	if (ud_epcmd(PEP_MUX_OUT, DEPCMD_SETEPCONFIG,
	    (2u << 1) | (mps << 3), (1u << 8) | (1u << 9) | (PEP_MUX_OUT << 25), 0) ||
	    ud_epcmd(PEP_MUX_IN, DEPCMD_SETEPCONFIG,
	    (2u << 1) | (mps << 3) | (1u << 17), (1u << 8) | (1u << 9) | (PEP_MUX_IN << 25), 0)) {
		printf("D2S USBMUX: bulk ep config failed (v=%#x)\n", g_ud.ep_fail_val);
		return;
	}
	pr_wr(g_dwc3, DWC_DALEPENA,
	    pr_rd(g_dwc3, DWC_DALEPENA) | (1u << PEP_MUX_OUT) | (1u << PEP_MUX_IN));
	g_ud.mux_zlp = false;
	g_ud.mux_rx_pending = 0;
	d2s_usbmux_link(true);
	ud_start_trb(PEP_MUX_OUT, UD_TRB_MUX_OUT, UD_MUX_OUT, UD_MUX_BUF, TRBCTL_NORMAL);
}

static void
ud_pump_mux(void)
{
	if (!g_ud.run || !g_ud.configured || !g_dwc3 || !g_ud.dma) {
		return;
	}
	uint32_t mps = (g_ud.speed == 0) ? 512u : 64u;
	if (g_ud.mux_rx_pending > 0) {
		if (d2s_usbmux_rx((const uint8_t *)(g_ud.dma + UD_MUX_OUT), g_ud.mux_rx_pending)) {
			g_ud.mux_rx_bytes += g_ud.mux_rx_pending;
			g_ud.mux_rx_pending = 0;
			if (!g_ud.ep[PEP_MUX_OUT].active && !(g_ud.mux_halted & 1u)) {
				ud_start_trb(PEP_MUX_OUT, UD_TRB_MUX_OUT, UD_MUX_OUT, UD_MUX_BUF, TRBCTL_NORMAL);
			}
		}
	} else if (!g_ud.ep[PEP_MUX_OUT].active && !(g_ud.mux_halted & 1u)) {
		ud_start_trb(PEP_MUX_OUT, UD_TRB_MUX_OUT, UD_MUX_OUT, UD_MUX_BUF, TRBCTL_NORMAL);
	}
	if (g_ud.ep[PEP_MUX_IN].active || (g_ud.mux_halted & 2u)) {
		return;
	}
	if (g_ud.mux_zlp) {
		g_ud.mux_zlp = false;
		ud_start_trb(PEP_MUX_IN, UD_TRB_MUX_IN, UD_MUX_IN, 0, TRBCTL_NORMAL);
		return;
	}
	size_t n = d2s_usbmux_tx((uint8_t *)(g_ud.dma + UD_MUX_IN), UD_MUX_BUF);
	if (n > 0) {
		g_ud.mux_tx_bytes += n;
		g_ud.mux_zlp = (n % mps) == 0;
		ud_start_trb(PEP_MUX_IN, UD_TRB_MUX_IN, UD_MUX_IN, (uint32_t)n, TRBCTL_NORMAL);
	}
}

static void
ud_setup(void)
{
	g_ud.setups++;
	const uint8_t *st = (const uint8_t *)(g_ud.dma + UD_SETUP);
	uint8_t *data = (uint8_t *)(g_ud.dma + UD_DATA);
	uint8_t type = st[0], req = st[1];
	uint8_t recipient = type & 0x1fu;
	uint16_t value = (uint16_t)(st[2] | (st[3] << 8));
	uint16_t index = (uint16_t)(st[4] | (st[5] << 8));
	uint16_t length = (uint16_t)(st[6] | (st[7] << 8));
	uint32_t n = 0;
	bool ok = true;

	g_ud.data_in = (type & 0x80u) != 0;
	if ((type & 0x60u) != 0) {
		ok = false;
	} else if (req == 6) {
		uint8_t dtype = (uint8_t)(value >> 8);
		bool hs = (g_ud.speed == 0);
		switch (dtype) {
		case 1: memcpy(data, d2s_dev_desc, sizeof(d2s_dev_desc)); n = sizeof(d2s_dev_desc); break;
		case 2: n = ud_cfg_desc(2, hs, data); break;
		case 3: n = ud_string(value & 0xffu, data); ok = n != 0; break;
		case 6: memcpy(data, d2s_qual_desc, sizeof(d2s_qual_desc)); n = sizeof(d2s_qual_desc); break;
		case 7: n = ud_cfg_desc(7, !hs, data); break;
		default: ok = false; break;
		}
	} else if (req == 5) {
		if (!g_ud.data_in && recipient == 0 && length == 0 && index == 0 && value <= 127) {
			uint32_t dcfg = pr_rd(g_dwc3, DWC_DCFG) & ~(0x7fu << 3);
			g_ud.addr = value & 0x7fu;
			pr_wr(g_dwc3, DWC_DCFG, dcfg | (g_ud.addr << 3));
		} else {
			ok = false;
		}
	} else if (req == 9) {
		if (!g_ud.data_in && recipient == 0 && length == 0 && value <= 1 && g_ud.addr != 0) {
			g_ud.mux_halted = 0;
			if (value == 1) {
				g_ud.configured = true;
				ud_bulk_up();
			} else {
				g_ud.configured = false;
				ud_bulk_down();
			}
		} else {
			ok = false;
		}
	} else if (req == 8) {
		if (g_ud.data_in && recipient == 0 && length >= 1) {
			data[0] = g_ud.configured ? 1 : 0;
			n = 1;
		} else {
			ok = false;
		}
	} else if (req == 10) {
		if (g_ud.data_in && recipient == 1 && g_ud.configured && index == 0 && length >= 1) {
			data[0] = 0;
			n = 1;
		} else {
			ok = false;
		}
	} else if (req == 11) {
		if (!g_ud.data_in && recipient == 1 && g_ud.configured && index == 0 && value == 0 && length == 0) {
			ok = true;
		} else {
			ok = false;
		}
	} else if (req == 0) {
		if (!g_ud.data_in || length < 2 || value != 0) {
			ok = false;
		} else if (recipient == 0) {
			data[0] = 1; data[1] = 0; n = 2; /* self-powered */
		} else if (recipient == 1) {
			data[0] = 0; data[1] = 0; n = 2;
		} else if (recipient == 2) {
			uint8_t halted = 0;
			if (index == 0x01) halted = (g_ud.mux_halted & 1u) ? 1 : 0;
			else if (index == 0x81) halted = (g_ud.mux_halted & 2u) ? 1 : 0;
			else if ((index & 0x7fu) != 0) ok = false;
			data[0] = halted; data[1] = 0; n = 2;
		} else {
			ok = false;
		}
	} else if (req == 1 || req == 3) {
		if (g_ud.data_in || length != 0) {
			ok = false;
		} else if (recipient == 0 && value == 1) {
			ok = true;
		} else if (recipient == 2 && value == 0) {
			if ((index & 0x7fu) == 0) {
				ok = true;
			} else if (g_ud.configured && (index == 0x01 || index == 0x81)) {
				unsigned pep = (index == 0x01) ? PEP_MUX_OUT : PEP_MUX_IN;
				uint8_t bit = (index == 0x01) ? 1u : 2u;
				if (req == 1) {
					(void)ud_epcmd(pep, DEPCMD_CLEARSTALL, 0, 0, 0);
					g_ud.mux_halted &= (uint8_t)~bit;
					if (pep == PEP_MUX_OUT && !g_ud.ep[PEP_MUX_OUT].active && g_ud.mux_rx_pending == 0) {
						ud_start_trb(PEP_MUX_OUT, UD_TRB_MUX_OUT, UD_MUX_OUT, UD_MUX_BUF, TRBCTL_NORMAL);
					}
				} else {
					(void)ud_epcmd(pep, DEPCMD_SETSTALL, 0, 0, 0);
					g_ud.mux_halted |= bit;
				}
			} else {
				ok = false;
			}
		} else {
			ok = false;
		}
	} else {
		ok = false;
	}
	if (!ok) {
		(void)ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
		ud_start_setup();
		return;
	}
	if (length == 0) {
		g_ud.state = UEP0_WAIT_STATUS2;
		return;
	}
	g_ud.state = UEP0_DATA;
	if (g_ud.data_in) {
		if (n > length) n = length;
		ud_start_ep0(1, UD_DATA, n, TRBCTL_DATA);
	} else {
		ud_start_ep0(0, UD_DATA, 64, TRBCTL_DATA);
	}
}

static void
ud_event(uint32_t ev)
{
	g_ud.last_ev = ev;
	if (ev & 1u) {
		uint32_t type = (ev >> 8) & 0xfu;
		if (type == 0) {
			/* DISCONNECT */
			ud_bulk_down();
			g_ud.configured = false;
		} else if (type == 1) {
			/* RESET */
			ud_bulk_down();
			(void)ud_epcmd(PEP_MUX_OUT, DEPCMD_CLEARSTALL, 0, 0, 0);
			(void)ud_epcmd(PEP_MUX_IN, DEPCMD_CLEARSTALL, 0, 0, 0);
			g_ud.addr = 0;
			g_ud.configured = false;
			g_ud.mux_halted = 0;
			pr_wr(g_dwc3, DWC_DCFG, pr_rd(g_dwc3, DWC_DCFG) & ~(0x7fu << 3));
		} else if (type == 2) {
			/* CONNECT_DONE */
			g_ud.speed = pr_rd(g_dwc3, DWC_DSTS) & 7u;
			(void)ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (0u << 25), 0);
			(void)ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (1u << 25), 0);
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1fu;
	unsigned type = (ev >> 6) & 0xfu;
	unsigned status = (ev >> 12) & 0xfu;
	if (ep == PEP_MUX_OUT || ep == PEP_MUX_IN) {
		if (type == 1) {
			uint32_t trb_off = (ep == PEP_MUX_OUT) ? UD_TRB_MUX_OUT : UD_TRB_MUX_IN;
			volatile uint32_t *t = (volatile uint32_t *)(g_ud.dma + trb_off);
			ud_sync(trb_off, 16);
			uint32_t left = t[2] & 0x00ffffffu;
			uint32_t done = g_ud.ep[ep].len > left ? g_ud.ep[ep].len - left : 0;
			g_ud.ep[ep].active = false;
			if (ep == PEP_MUX_OUT) {
				if (done > 0) {
					ud_sync(UD_MUX_OUT, done);
					g_ud.mux_rx_pending = done;
				}
			}
			ud_pump_mux();
		}
		return;
	}
	if (ep > 1) return;
	if (type == 1) {
		switch (g_ud.state) {
		case UEP0_SETUP:
			ud_sync(UD_SETUP, 8);
			ud_setup();
			break;
		case UEP0_DATA:
			g_ud.state = UEP0_WAIT_STATUS3;
			break;
		case UEP0_STATUS:
			ud_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2) {
		if (g_ud.state == UEP0_WAIT_STATUS2 || g_ud.state == UEP0_WAIT_STATUS3) {
			uint32_t ctl = g_ud.state == UEP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
			g_ud.state = UEP0_STATUS;
			ud_start_ep0(ep, UD_DATA, 0, ctl);
		}
	}
}

static int usb_gadget_start(bool init_phy);

static void
ud_poll_thread(void *arg __unused, wait_result_t wr __unused)
{
	unsigned quiet = 0;
	for (;;) {
		if (g_ud.want_replug) {
			g_ud.want_replug = false;
			lck_mtx_lock(&periph_lock);
			g_ud.run = false;
			ud_bulk_down();
			if (g_dwc3) {
				pr_wr(g_dwc3, DWC_DCTL, pr_rd(g_dwc3, DWC_DCTL) & ~DCTL_RUN_STOP);
			}
			lck_mtx_unlock(&periph_lock);
			ud_sleep_ms(250);
			lck_mtx_lock(&periph_lock);
			(void)usb_gadget_start(false);
			lck_mtx_unlock(&periph_lock);
			quiet = 0;
			continue;
		}
		if (!g_ud.run || !g_dwc3 || !g_ud.dma) {
			ud_sleep_ms(50);
			continue;
		}
		uint32_t count = pr_rd(g_dwc3, DWC_GEVNTCOUNT) & 0xffffu;
		if (count) {
			quiet = 0;
			ud_sync(UD_EVT_OFF, UD_EVT_SIZE);
			for (uint32_t done = 0; done < count; done += 4) {
				uint32_t ev = *(volatile uint32_t *)(g_ud.dma + UD_EVT_OFF + g_ud.evt_pos);
				g_ud.evt_pos = (g_ud.evt_pos + 4) % UD_EVT_SIZE;
				g_ud.ev_log[g_ud.events % 6u] = ev;
				g_ud.events++;
				ud_event(ev);
				pr_wr(g_dwc3, DWC_GEVNTCOUNT, 4u);
			}
		} else if (quiet < 250) {
			quiet++;
		}
		if (g_ud.configured) {
			ud_pump_mux();
			if (g_ud.ep[PEP_MUX_IN].active || g_ud.mux_rx_pending > 0) {
				quiet = 0;
			}
		}
		ud_sleep_ms(quiet < 50 ? 2 : 20);
	}
}

static int acpm_pmic_read(uint8_t reg);
static int acpm_pmic_write(uint8_t reg, uint8_t val);

static void
usb_phy_power_on(void)
{
	if (!g_usbphy) g_usbphy = ml_io_map(USBPHY_PA, 0x1000);
	static const uint8_t ldos[3] = { 0x4fu, 0x50u, 0x51u };
	for (unsigned i = 0; i < 3; i++) {
		int cur = acpm_pmic_read(ldos[i]);
		if (cur >= 0 && (cur & 0xc0) != 0xc0) {
			(void)acpm_pmic_write(ldos[i], (uint8_t)(cur | 0xc0));
		}
	}
	delay(500);

	pr_wr(g_pmu, PMU_USBDRD_PHY, pr_rd(g_pmu, PMU_USBDRD_PHY) | 1u);
	delay(100);

	if (g_usbphy) {
		/* Q-channel forced (LINK_CTRL 0x04), matching Exynos USBCON bring-up */
		pr_wr(g_usbphy, 0x04u, (pr_rd(g_usbphy, 0x04u) | 0x1e00u) & ~0x0100u);
		delay(500);
		pr_wr(g_usbphy, 0x04u, pr_rd(g_usbphy, 0x04u) | 0x0100u);
		delay(500);

		/* Assert PHY20/PHY30 soft resets in CLKRST (0x20), UTMI out of suspend/pulldown */
		pr_wr(g_usbphy, 0x20u, pr_rd(g_usbphy, 0x20u) | 0x300cu);
		pr_wr(g_usbphy, 0x50u, pr_rd(g_usbphy, 0x50u) & ~0x0fu);
		/* HSP (0x54): preserve BIT(28) RETENABLEN, enable COMMONONN | EN_UTMISUSPEND */
		pr_wr(g_usbphy, 0x54u, pr_rd(g_usbphy, 0x54u) | 0x0300u);
		delay(100);

		/* Bus filter bypass + force VBUSVALID/BVALID + external VBUS valid */
		pr_wr(g_usbphy, 0x04u, pr_rd(g_usbphy, 0x04u) | 0x00f0u);
		pr_wr(g_usbphy, 0x50u, pr_rd(g_usbphy, 0x50u) | 0x0030u);
		pr_wr(g_usbphy, 0x54u, pr_rd(g_usbphy, 0x54u) | 0x3000u);
		/* HSP_TEST (0x5c): clear BIT(24) HSP_TEST_SIDDQ to power on HS PHY; preserve sboot HSP_TUNE (0x58) */
		pr_wr(g_usbphy, 0x5cu, pr_rd(g_usbphy, 0x5cu) & ~(1u << 24));
		delay(10);

		/* Release PHY20/PHY30/PORT resets in CLKRST (0x20); preserve sboot phy[0x30] */
		pr_wr(g_usbphy, 0x20u, (pr_rd(g_usbphy, 0x20u) & ~0x200au) | 0x1004u);
		delay(75);

		/* Force PIPE3 idle (HS-only), PMA low-power (preserve bit 8), OCD port selects */
		pr_wr(g_usbphy, 0x04u, (pr_rd(g_usbphy, 0x04u) & ~(1u << 17)) | (1u << 16) | (1u << 18));
		pr_wr(g_usbphy, 0x48u, pr_rd(g_usbphy, 0x48u) | 0x0010u);
		pr_wr(g_usbphy, 0x08u, pr_rd(g_usbphy, 0x08u) | 0x000cu);
		delay(1000);
	}
}

static int
usb_gadget_start(bool init_phy)
{
	if (!g_pmu) g_pmu = ml_io_map(PMU_PA, 0x4000);
	if (!g_pmu) return ENXIO;
	if ((pr_rd(g_pmu, PMU_PD_FSYS0A_STAT) & 1u) == 0) {
		snprintf(g_ud.status, sizeof(g_ud.status), "pd_fsys0a_off");
		return ENXIO;
	}
	if (!g_dwc3) g_dwc3 = ml_io_map(DWC3_PA, 0x10000);
	if (!g_dwc3) return ENXIO;

	g_ud.u2_before = pr_rd(g_pmu, PMU_USBDRD_PHY);
	if (init_phy) {
		usb_phy_power_on();
	}
	g_ud.u2_after = pr_rd(g_pmu, PMU_USBDRD_PHY);

	if (!g_ud.dma) {
		vm_offset_t raw_va = 0;
		if (kmem_alloc_contig(kernel_map, &raw_va, UD_SIZE, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			snprintf(g_ud.status, sizeof(g_ud.status), "no_dma");
			return ENOMEM;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)raw_va);
		if (!pn) return ENOMEM;
		g_ud.dma_pa = ptoa_64(pn);
		for (uint32_t o = 0; o < UD_SIZE; o += 64) {
			__asm__ volatile ("dc civac, %0" :: "r"(raw_va + o) : "memory");
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		g_ud.dma = ml_io_map_unmappable((vm_offset_t)g_ud.dma_pa, UD_SIZE, VM_WIMG_WCOMB);
		if (!g_ud.dma) {
			snprintf(g_ud.status, sizeof(g_ud.status), "no_wcomb");
			return ENOMEM;
		}
	}

	g_ud.run = false;
	ud_bulk_down();
	pr_wr(g_dwc3, DWC_DCTL, DCTL_CSFTRST);
	int i;
	for (i = 0; i < 500 && (pr_rd(g_dwc3, DWC_DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	if (pr_rd(g_dwc3, DWC_DCTL) & DCTL_CSFTRST) {
		snprintf(g_ud.status, sizeof(g_ud.status), "csftrst_stuck");
		return ETIMEDOUT;
	}
	g_ud.evt_pos = 0;
	g_ud.events = 0;
	g_ud.setups = 0;
	g_ud.addr = 0;
	g_ud.configured = false;
	g_ud.mux_halted = 0;
	memset(g_ud.ep, 0, sizeof(g_ud.ep));
	memset(g_ud.ev_log, 0, sizeof(g_ud.ev_log));

	/* 8-bit UTMI (PHYIF=0 | USBTRDTIM=9), SUSPHY for unused SS PIPE3; preserve sboot GFLADJ (0x0a87f020) */
	pr_wr(g_dwc3, DWC_GUSB2PHYCFG,
	    (pr_rd(g_dwc3, DWC_GUSB2PHYCFG) & ~((1u << 30) | (1u << 8) | (1u << 6) | (1u << 4) | (1u << 3) | (0xfu << 10))) |
	    (9u << 10));
	pr_wr(g_dwc3, DWC_GUSB3PIPECTL, pr_rd(g_dwc3, DWC_GUSB3PIPECTL) | (1u << 17));
	pr_wr(g_dwc3, DWC_GCTL,
	    (pr_rd(g_dwc3, DWC_GCTL) & ~((3u << 12) | (3u << 4))) |
	    (2u << 12) | (1u << 10));
	pr_wr(g_dwc3, DWC_GSBUSCFG0,
	    (pr_rd(g_dwc3, DWC_GSBUSCFG0) & 0x0000ffffu) |
	    (1u << 0) | (1u << 3) | (2u << 16) | (2u << 20) | (2u << 24) | (2u << 28));
	pr_wr(g_dwc3, DWC_GSBUSCFG1, pr_rd(g_dwc3, DWC_GSBUSCFG1) | (3u << 8));
	pr_wr(g_dwc3, DWC_GUCTL, pr_rd(g_dwc3, DWC_GUCTL) | (1u << 14));
	delay(100);

	pr_wr(g_dwc3, DWC_GEVNTADRLO, (uint32_t)(g_ud.dma_pa + UD_EVT_OFF));
	pr_wr(g_dwc3, DWC_GEVNTADRHI, (uint32_t)((g_ud.dma_pa + UD_EVT_OFF) >> 32));
	pr_wr(g_dwc3, DWC_GEVNTSIZ, UD_EVT_SIZE);
	pr_wr(g_dwc3, DWC_GEVNTCOUNT, 0u);

	pr_wr(g_dwc3, DWC_DCFG, pr_rd(g_dwc3, DWC_DCFG) & ~(7u | (0x7fu << 3) | (1u << 22)));
	pr_wr(g_dwc3, DWC_DEVTEN, 0xfu);
	g_ud.ep_fail_step = 0;
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(PEP_MUX_OUT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(PEP_MUX_IN, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) || (++g_ud.ep_fail_step, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0)) {
		snprintf(g_ud.status, sizeof(g_ud.status), "ep0_fail(s=%u v=%#x)",
		    g_ud.ep_fail_step, g_ud.ep_fail_val);
		return EIO;
	}
	pr_wr(g_dwc3, DWC_DALEPENA, 0x3u);
	ud_start_setup();
	pr_wr(g_dwc3, DWC_DCTL, (pr_rd(g_dwc3, DWC_DCTL) & ~((1u << 4) | (0xfu << 9))) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (pr_rd(g_dwc3, DWC_DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	g_ud.run = true;
	if (!g_ud.thread_started) {
		thread_t th;
		if (kernel_thread_start(ud_poll_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
			g_ud.thread_started = true;
		}
	}
	snprintf(g_ud.status, sizeof(g_ud.status), "running(rst=%dms dsts=%#x dma=%#llx)",
	    i, pr_rd(g_dwc3, DWC_DSTS), g_ud.dma_pa);
	return 0;
}

static int
sysctl_d2s_usb_stat SYSCTL_HANDLER_ARGS
{
	char buf[1536];
	lck_mtx_lock(&periph_lock);
	if (!g_pmu) g_pmu = ml_io_map(PMU_PA, 0x4000);
	if (!g_pmu) {
		lck_mtx_unlock(&periph_lock);
		return ENXIO;
	}
	uint32_t pd_cfg = pr_rd(g_pmu, PMU_PD_FSYS0A_CFG);
	uint32_t pd_stat = pr_rd(g_pmu, PMU_PD_FSYS0A_STAT);
	uint32_t pd_states = pr_rd(g_pmu, PMU_PD_FSYS0A_STATES);
	uint32_t phy_u2 = pr_rd(g_pmu, PMU_USBDRD_PHY);
	uint32_t phy_dp = pr_rd(g_pmu, PMU_DP_PHY);
	int l10 = acpm_pmic_read(0x4fu);
	int l11 = acpm_pmic_read(0x50u);
	int l12 = acpm_pmic_read(0x51u);

	if ((pd_stat & 1u) != 0) {
		if (!g_dwc3) g_dwc3 = ml_io_map(DWC3_PA, 0x10000);
		if (!g_usbphy) g_usbphy = ml_io_map(USBPHY_PA, 0x1000);
		if (g_dwc3 && g_usbphy) {
			int pos = snprintf(buf, sizeof(buf),
			    "pd_fsys0a(cfg=%#x stat=%#x) pmu_phy(u2=%#x dp=%#x) ldo10..12=(%#x,%#x,%#x) phy=",
			    pd_cfg, pd_stat, phy_u2, phy_dp, l10, l11, l12);
			for (uint32_t o = 0; o < 0x80u && pos + 16 < (int)sizeof(buf); o += 4) {
				pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s%x", o ? "," : "", pr_rd(g_usbphy, o));
			}
			uint32_t trb2 = 0, trb3 = 0, st0 = 0, st1 = 0;
			if (g_ud.dma) {
				__asm__ volatile ("dsb sy" ::: "memory");
				volatile uint32_t *tp = (volatile uint32_t *)(g_ud.dma + UD_TRB_OUT);
				volatile uint32_t *sp = (volatile uint32_t *)(g_ud.dma + UD_SETUP);
				trb2 = tp[2];
				trb3 = tp[3];
				st0 = sp[0];
				st1 = sp[1];
			}
			snprintf(buf + pos, sizeof(buf) - (size_t)pos,
			    " dwc3(id=%#x gctl=%#x gsts=%#x u2cfg=%#x u3ctl=%#x dcfg=%#x dctl=%#x dsts=%#x) "
			    "gadget(%s ev=%u su=%u sr=%d last=%#x spd=%u addr=%u cfg=%d u2=%#x->%#x) "
			    "mux(ver=%u pkts=%llu conns=%llu bad=%llu tx=%llu rx=%llu pend=%u ref=%d) "
			    "evlog=(%x,%x,%x,%x,%x,%x) trb=(%x,%x) st=(%x,%x)",
			    pr_rd(g_dwc3, DWC_GSNPSID), pr_rd(g_dwc3, DWC_GCTL), pr_rd(g_dwc3, DWC_GSTS),
			    pr_rd(g_dwc3, DWC_GUSB2PHYCFG), pr_rd(g_dwc3, DWC_GUSB3PIPECTL),
			    pr_rd(g_dwc3, DWC_DCFG), pr_rd(g_dwc3, DWC_DCTL), pr_rd(g_dwc3, DWC_DSTS),
			    g_ud.status, g_ud.events, g_ud.setups, g_ud.start_rc, g_ud.last_ev, g_ud.speed, g_ud.addr,
			    g_ud.configured ? 1 : 0, g_ud.u2_before, g_ud.u2_after,
			    g_mux_ver, g_mux_pkts, g_mux_conns, g_mux_bad,
			    g_ud.mux_tx_bytes, g_ud.mux_rx_bytes, g_ud.mux_rx_pending, g_lockdown_refused ? 1 : 0,
			    g_ud.ev_log[0], g_ud.ev_log[1], g_ud.ev_log[2],
			    g_ud.ev_log[3], g_ud.ev_log[4], g_ud.ev_log[5],
			    trb2, trb3, st0, st1);
		} else {
			snprintf(buf, sizeof(buf),
			    "pd_fsys0a(cfg=%#x stat=%#x) dwc3/phy map_failed", pd_cfg, pd_stat);
		}
	} else {
		snprintf(buf, sizeof(buf),
		    "pd_fsys0a=OFF(cfg=%#x stat=%#x states=%#x) pmu_phy(u2=%#x dp=%#x) dwc3=unprobed",
		    pd_cfg, pd_stat, pd_states, phy_u2, phy_dp);
	}
	lck_mtx_unlock(&periph_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static bool
parse_hex_pair(const char *s, uint32_t *a, uint32_t *b)
{
	const char *p = s;
	uint32_t *out[2] = { a, b };
	for (int k = 0; k < 2; k++) {
		while (*p == ' ') p++;
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
		uint32_t v = 0;
		int digits = 0;
		while (*p && *p != ' ') {
			char c = *p++;
			uint32_t d;
			if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
			else if (c >= 'a' && c <= 'f') d = (uint32_t)(10 + c - 'a');
			else if (c >= 'A' && c <= 'F') d = (uint32_t)(10 + c - 'A');
			else return false;
			v = (v << 4) | d;
			if (++digits > 8) return false;
		}
		if (digits == 0) return false;
		*out[k] = v;
	}
	while (*p == ' ') p++;
	return *p == '\0';
}

static bool
parse_hex_triple(const char *s, uint32_t *a, uint32_t *b, uint32_t *c)
{
	const char *p = s;
	uint32_t *out[3] = { a, b, c };
	for (int k = 0; k < 3; k++) {
		while (*p == ' ') p++;
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
		uint32_t v = 0;
		int digits = 0;
		while (*p && *p != ' ') {
			char ch = *p++;
			uint32_t d;
			if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
			else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(10 + ch - 'a');
			else if (ch >= 'A' && ch <= 'F') d = (uint32_t)(10 + ch - 'A');
			else return false;
			v = (v << 4) | d;
			if (++digits > 8) return false;
		}
		if (digits == 0) return false;
		*out[k] = v;
	}
	while (*p == ' ') p++;
	return *p == '\0';
}

static vm_offset_t
d2s_map_usb_page(uint32_t pa)
{
	static struct { uint32_t pa; vm_offset_t va; } cache[8];
	static unsigned ncache;
	for (unsigned i = 0; i < ncache; i++) {
		if (cache[i].pa == pa) return cache[i].va;
	}
	vm_offset_t va = ml_io_map((vm_offset_t)pa, 0x1000);
	if (va && ncache < (sizeof(cache) / sizeof(cache[0]))) {
		cache[ncache].pa = pa;
		cache[ncache].va = va;
		ncache++;
	}
	return va;
}

static int
sysctl_d2s_usb_cmd SYSCTL_HANDLER_ARGS
{
	if (req->newptr == USER_ADDR_NULL) {
		lck_mtx_lock(&periph_lock);
		char copy[128];
		strlcpy(copy, g_ud.status, sizeof(copy));
		lck_mtx_unlock(&periph_lock);
		return SYSCTL_OUT(req, copy, strlen(copy) + 1);
	}
	char cmd[64];
	size_t n = req->newlen;
	if (n == 0 || n >= sizeof(cmd)) return EINVAL;
	int err = SYSCTL_IN(req, cmd, n);
	if (err) return err;
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) cmd[--n] = '\0';
	lck_mtx_lock(&periph_lock);
	if (strcmp(cmd, "start") == 0) {
		err = usb_gadget_start(true);
	} else if (strcmp(cmd, "start_raw") == 0) {
		err = usb_gadget_start(false);
	} else if (strncmp(cmd, "rd ", 3) == 0) {
		uint32_t pa = 0, off = 0;
		if (!parse_hex_pair(cmd + 3, &pa, &off) || (pa & 0xfffu) != 0 ||
		    pa < 0x10a00000u || pa > 0x10cf0000u || (off & 3u) != 0 || off >= 0x1000u) {
			err = EINVAL;
		} else {
			if (!g_pmu) g_pmu = ml_io_map(PMU_PA, 0x4000);
			if (pa >= 0x10ae0000u && (!g_pmu || (pr_rd(g_pmu, PMU_PD_FSYS0A_STAT) & 1u) == 0)) {
				err = ENXIO;
			} else {
				vm_offset_t va = d2s_map_usb_page(pa);
				if (!va) {
					err = ENXIO;
				} else {
					snprintf(g_ud.status, sizeof(g_ud.status), "rd[%#x+%#x]=%#x", pa, off, pr_rd(va, off));
					err = 0;
				}
			}
		}
	} else if (strncmp(cmd, "wr ", 3) == 0) {
		uint32_t pa = 0, off = 0, val = 0;
		if (!parse_hex_triple(cmd + 3, &pa, &off, &val) || (pa & 0xfffu) != 0 ||
		    pa < 0x10ae0000u || pa > 0x10cf0000u || (off & 3u) != 0 || off >= 0x1000u) {
			err = EINVAL;
		} else {
			if (!g_pmu) g_pmu = ml_io_map(PMU_PA, 0x4000);
			if (!g_pmu || (pr_rd(g_pmu, PMU_PD_FSYS0A_STAT) & 1u) == 0) {
				err = ENXIO;
			} else {
				vm_offset_t va = d2s_map_usb_page(pa);
				if (!va) {
					err = ENXIO;
				} else {
					pr_wr(va, off, val);
					snprintf(g_ud.status, sizeof(g_ud.status), "wr[%#x+%#x]=%#x", pa, off, pr_rd(va, off));
					err = 0;
				}
			}
		}
	} else if (strncmp(cmd, "phy ", 4) == 0 || strncmp(cmd, "dwc ", 4) == 0) {
		uint32_t off = 0, val = 0;
		bool is_phy = (cmd[0] == 'p');
		if (!parse_hex_pair(cmd + 4, &off, &val) || (off & 3u) != 0 ||
		    (is_phy && off >= 0x100u) ||
		    (!is_phy && (off < 0xc000u || off >= 0xd000u))) {
			err = EINVAL;
		} else {
			if (!g_pmu) g_pmu = ml_io_map(PMU_PA, 0x4000);
			if (!g_pmu || (pr_rd(g_pmu, PMU_PD_FSYS0A_STAT) & 1u) == 0) {
				err = ENXIO;
			} else if (is_phy) {
				if (!g_usbphy) g_usbphy = ml_io_map(USBPHY_PA, 0x1000);
				if (!g_usbphy) {
					err = ENXIO;
				} else {
					pr_wr(g_usbphy, off, val);
					snprintf(g_ud.status, sizeof(g_ud.status), "phy[%#x]=%#x", off, pr_rd(g_usbphy, off));
					err = 0;
				}
			} else {
				if (!g_dwc3) g_dwc3 = ml_io_map(DWC3_PA, 0x10000);
				if (!g_dwc3) {
					err = ENXIO;
				} else {
					pr_wr(g_dwc3, off, val);
					snprintf(g_ud.status, sizeof(g_ud.status), "dwc[%#x]=%#x", off, pr_rd(g_dwc3, off));
					err = 0;
				}
			}
		}
	} else if (strcmp(cmd, "stop") == 0) {
		g_ud.run = false;
		ud_bulk_down();
		if (g_dwc3) pr_wr(g_dwc3, DWC_DCTL, pr_rd(g_dwc3, DWC_DCTL) & ~DCTL_RUN_STOP);
		snprintf(g_ud.status, sizeof(g_ud.status), "stopped");
		err = 0;
	} else if (strcmp(cmd, "replug") == 0) {
		g_ud.want_replug = true;
		thread_wakeup(&g_ud.sleep_chan);
		snprintf(g_ud.status, sizeof(g_ud.status), "replugging");
		err = 0;
	} else {
		err = EINVAL;
	}
	lck_mtx_unlock(&periph_lock);
	return err;
}

static bool sd_ready, sd_hc, sd_dev_made;
static int sd_do_init(void);
static void sd_register_devnode(void);

static void
d2s_usb_autostart_thread(void *arg __unused, wait_result_t wr __unused)
{
	int chan = 0;
	uint64_t deadline;
	clock_interval_to_deadline(2000, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
	lck_mtx_lock(&periph_lock);
	if (!g_ud.run) {
		int rc = usb_gadget_start(true);
		printf("D2S USB: autostart rc=%d (%s)\n", rc, g_ud.status);
	}
	lck_mtx_unlock(&periph_lock);

	/* Wait for devfs and IOResources before registering /dev/disk9* and IOMedia. */
	for (unsigned attempt = 0; attempt < 6; attempt++) {
		clock_interval_to_deadline(attempt == 0 ? 8000 : 5000, NSEC_PER_MSEC, &deadline);
		(void)assert_wait_deadline(&chan, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&periph_lock);
		if (!sd_ready) {
			int sdrc = sd_do_init();
			printf("D2S SD: autostart attempt %u rc=%d dev=%d\n", attempt, sdrc, sd_dev_made ? 1 : 0);
		} else if (!sd_dev_made) {
			sd_register_devnode();
			printf("D2S SD: register retry %u dev=%d\n", attempt, sd_dev_made ? 1 : 0);
		}
		bool done = sd_dev_made;
		lck_mtx_unlock(&periph_lock);
		if (done) {
			break;
		}
	}
}

static void
d2s_usb_autostart(void)
{
	thread_t th;
	if (kernel_thread_start(d2s_usb_autostart_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, d2s_usb_autostart);

/* ---- S2MPS19 ACPM IPC Client (channel 2, same protocol as shim/d2s/s2mps19.c) ---- */

#define ACPM_MBOX_PA            0x15900000ULL
#define ACPM_INTGR0             0x08u
#define ACPM_INTCR1             0x20u
#define ACPM_SRAM_PA            0x02039000ULL
#define ACPM_INITDATA_OFF       0x7000u
#define ACPM_FW_IPC_CH          0x08u
#define ACPM_FW_AP_MAX          0x18u
#define ACPM_CH_SIZE            72u
#define ACPM_CH_ID              0u
#define ACPM_CH_RX_REAR         16u
#define ACPM_CH_RX_FRONT        20u
#define ACPM_CH_RX_BASE         24u
#define ACPM_CH_TX_REAR         40u
#define ACPM_CH_TX_FRONT        44u
#define ACPM_CH_TX_BASE         48u
#define ACPM_CH_Q_LEN           52u
#define ACPM_CH_Q_ELEM          56u

#define S2MPS19_REG_ID          0x00u
#define S2MPS19_L2CTRL          0x47u
#define S2MPS19_L15CTRL         0x54u

static vm_offset_t g_acpm_mbox, g_acpm_sram;
static uint32_t g_acpm_ch_off, g_acpm_seq;

static bool
acpm_init(void)
{
	if (!g_acpm_mbox) g_acpm_mbox = ml_io_map(ACPM_MBOX_PA, 0x1000);
	if (!g_acpm_sram) g_acpm_sram = ml_io_map(ACPM_SRAM_PA, 0x20000);
	if (!g_acpm_mbox || !g_acpm_sram) return false;
	if (g_acpm_ch_off) return true;
	uint32_t base = pr_rd(g_acpm_sram, ACPM_INITDATA_OFF + ACPM_FW_IPC_CH);
	uint32_t n = pr_rd(g_acpm_sram, ACPM_INITDATA_OFF + ACPM_FW_AP_MAX);
	if (!base || base >= 0x20000u || !n || n > 32u) return false;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t off = base + i * ACPM_CH_SIZE;
		if (pr_rd(g_acpm_sram, off + ACPM_CH_ID) == 2u) {
			g_acpm_ch_off = off;
			return true;
		}
	}
	return false;
}

static int64_t
acpm_ipc(uint32_t cmd0, uint32_t cmd1)
{
	if (!acpm_init()) return -1;
	uint32_t len = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_Q_LEN);
	uint32_t size = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_Q_ELEM);
	if (!len || len > 64u || size < 8u || size > 64u) return -1;
	uint32_t tx_f = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_RX_FRONT);
	uint32_t tx_r = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_RX_REAR);
	uint32_t tx_b = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_RX_BASE);
	uint32_t rx_f = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_TX_FRONT);
	uint32_t rx_r = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_TX_REAR);
	uint32_t rx_b = pr_rd(g_acpm_sram, g_acpm_ch_off + ACPM_CH_TX_BASE);

	uint32_t front = pr_rd(g_acpm_sram, tx_f);
	uint32_t next = (front + 1u) % len;
	for (unsigned w = 0; w < 2000 && pr_rd(g_acpm_sram, tx_r) == next; w++) delay(10);
	if (pr_rd(g_acpm_sram, tx_r) == next) return -2;

	if (++g_acpm_seq >= 64u) g_acpm_seq = 1u;
	cmd0 |= g_acpm_seq << 16;
	uint32_t slot = tx_b + size * front;
	pr_wr(g_acpm_sram, slot, cmd0);
	pr_wr(g_acpm_sram, slot + 4u, cmd1);
	for (uint32_t o = 8; o < size; o += 4) pr_wr(g_acpm_sram, slot + o, 0);
	__asm__ volatile ("dsb sy" ::: "memory");
	pr_wr(g_acpm_sram, tx_f, next);
	__asm__ volatile ("dsb sy" ::: "memory");
	pr_wr(g_acpm_mbox, ACPM_INTGR0, (1u << 2) << 16);

	for (unsigned w = 0; w < 5000; w++) {
		uint32_t f = pr_rd(g_acpm_sram, rx_f), r = pr_rd(g_acpm_sram, rx_r);
		for (uint32_t i = r; i != f; i = (i + 1u) % len) {
			uint32_t e = rx_b + size * i;
			if (((pr_rd(g_acpm_sram, e) >> 16) & 0x3fu) != g_acpm_seq) continue;
			uint32_t reply = pr_rd(g_acpm_sram, e + 4u);
			if (i != r) {
				for (uint32_t o = 0; o < size; o += 4)
					pr_wr(g_acpm_sram, e + o, pr_rd(g_acpm_sram, rx_b + size * r + o));
			}
			r = (r + 1u) % len;
			pr_wr(g_acpm_sram, rx_r, r);
			if (r == pr_rd(g_acpm_sram, rx_f)) pr_wr(g_acpm_mbox, ACPM_INTCR1, 1u << 2);
			return reply;
		}
		delay(10);
	}
	return -3;
}

static int
acpm_pmic_read(uint8_t reg)
{
	int64_t r = acpm_ipc((uint32_t)reg | (1u << 8), 0);
	if (r < 0) return (int)r;
	if ((r >> 24) & 0xff) return -16 - (int)((r >> 24) & 0xff);
	return (int)((r >> 8) & 0xff);
}

static int
acpm_pmic_write(uint8_t reg, uint8_t val)
{
	int64_t r = acpm_ipc((uint32_t)reg | (1u << 8), 1u | ((uint32_t)val << 8));
	if (r < 0) return (int)r;
	return ((r >> 24) & 0xff) ? -16 - (int)((r >> 24) & 0xff) : 0;
}

/* ---- SD Card dwmmc2 Probe & Init (kern.d2s_sd_stat, kern.d2s_sd_cmd) ---- */

#define PIN_ALIVE_PA            0x15850000ULL
#define BANK_GPA1_OFF           0x020u   /* cd = gpa1-5 */
#define PIN_FSYS0_PA            0x13C40000ULL
#define BANK_GPF1_OFF           0x000u   /* sd2 pins gpf1-0..5 */
#define DWMMC2_PA               0x13D00000ULL

#define SD_CTRL                 0x000u
#define SD_PWREN                0x004u
#define SD_CLKDIV               0x008u
#define SD_CLKSRC               0x00cu
#define SD_CLKENA               0x010u
#define SD_TMOUT                0x014u
#define SD_CTYPE                0x018u
#define SD_BLKSIZ               0x01cu
#define SD_BYTCNT               0x020u
#define SD_INTMASK              0x024u
#define SD_CMDARG               0x028u
#define SD_CMD                  0x02cu
#define SD_RESP0                0x030u
#define SD_RESP1                0x034u
#define SD_RESP2                0x038u
#define SD_RESP3                0x03cu
#define SD_RINTSTS              0x044u
#define SD_STATUS               0x048u
#define SD_CDETECT              0x050u
#define SD_VERID                0x06cu
#define SD_HCON                 0x070u
#define SD_CLKSEL               0x0a8u
#define SD_FIFO                 0x200u

#define SD_CMD_START            (1u << 31)
#define SD_CMD_HOLD             (1u << 29)
#define SD_CMD_UPD_CLK          (1u << 21)
#define SD_CMD_INIT             (1u << 15)
#define SD_CMD_WAIT_PRV         (1u << 13)
#define SD_CMD_DATA             (1u << 9)
#define SD_CMD_RESP_CRC         (1u << 8)
#define SD_CMD_RESP_LONG        (1u << 7)
#define SD_CMD_RESP             (1u << 6)
#define SD_INT_DATA_OVER        (1u << 3)
#define SD_INT_CMD_DONE         (1u << 2)
#define SD_INT_RXDR             (1u << 5)
#define SD_INT_ERR              ((1u << 12) | (1u << 11) | (1u << 10) | (1u << 9) | \
                                 (1u << 8) | (1u << 7) | (1u << 6) | (1u << 1))

static vm_offset_t g_pin_alive, g_pin_fsys0, g_dwmmc2;
static char sd_last[512] = "uninitialized (write 'init' to kern.d2s_sd_cmd)";
static uint64_t sd_nsectors, sd_p1_start, sd_p1_len;
static unsigned sd_p1_type;
static int sd_major = -1;
static uint32_t sd_data_off = 0x200u, sd_fifo_unit = 8u;
static LCK_GRP_DECLARE(sd_io_grp, "d2s_sd");
static LCK_MTX_DECLARE(sd_io_lock, &sd_io_grp);

static bool
sd_read_sector(uint32_t lba, uint8_t *dst)
{
	uint32_t words = 512u / sd_fifo_unit;
	uint64_t sec64[64] = {0};
	uint32_t widx = 0;

	pr_wr(g_dwmmc2, SD_CTRL, pr_rd(g_dwmmc2, SD_CTRL) | 0x2u);
	for (unsigned i = 0; i < 100000 && (pr_rd(g_dwmmc2, SD_CTRL) & 0x2u); i++) {
		delay(1);
	}
	pr_wr(g_dwmmc2, SD_BLKSIZ, 512);
	pr_wr(g_dwmmc2, SD_BYTCNT, 512);
	pr_wr(g_dwmmc2, SD_RINTSTS, 0xffffffffu);
	pr_wr(g_dwmmc2, SD_CMDARG, sd_hc ? lba : (lba * 512u));
	uint32_t hold = ((pr_rd(g_dwmmc2, SD_CLKSEL) >> 16) & 7u) ? SD_CMD_HOLD : 0u;
	pr_wr(g_dwmmc2, SD_CMD, SD_CMD_START | hold | SD_CMD_WAIT_PRV | SD_CMD_DATA | SD_CMD_RESP_CRC | SD_CMD_RESP | 17u);

	uint32_t r17 = 0;
	for (unsigned i = 0; i < 1000000; i++) {
		uint32_t p = pr_rd(g_dwmmc2, SD_RINTSTS);
		r17 = p;
		if (p & SD_INT_ERR) return false;
		if (p & (SD_INT_RXDR | SD_INT_DATA_OVER)) {
			while (widx < words) {
				uint32_t st = pr_rd(g_dwmmc2, SD_STATUS);
				if (((st >> 17) & 0x1fffu) == 0) break;
				if (sd_fifo_unit == 8u) sec64[widx++] = *(volatile uint64_t *)(g_dwmmc2 + sd_data_off);
				else ((volatile uint32_t *)sec64)[widx++] = pr_rd(g_dwmmc2, sd_data_off);
			}
			pr_wr(g_dwmmc2, SD_RINTSTS, p & (SD_INT_RXDR | SD_INT_DATA_OVER));
			if ((p & SD_INT_DATA_OVER) && widx >= words) {
				memcpy(dst, sec64, 512);
				return true;
			}
		}
		delay(1);
	}
	(void)r17;
	return false;
}

static int
d2s_sd_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!sd_ready) return ENXIO;
	if (flags & FWRITE) return EROFS;
	return 0;
}

static int
d2s_sd_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
d2s_sd_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (!sd_ready) return ENXIO;
	int part = minor(dev);
	uint64_t base_lba = 0, part_sectors = sd_nsectors;
	if (part == 1) {
		if (!sd_p1_len) return ENXIO;
		base_lba = sd_p1_start;
		part_sectors = sd_p1_len;
	} else if (part != 0) {
		return ENXIO;
	}
	off_t off = uio_offset(uio);
	if (off < 0) return EINVAL;
	uint64_t total_bytes = part_sectors * 512ULL;
	if ((uint64_t)off >= total_bytes) return 0;

	uint8_t sec[512];
	int error = 0;
	lck_mtx_lock(&sd_io_lock);
	while (uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < total_bytes) {
		uint64_t cur = (uint64_t)uio_offset(uio);
		uint32_t lba = (uint32_t)(base_lba + (cur / 512ULL));
		uint32_t in_sec = (uint32_t)(cur % 512ULL);
		size_t chunk = 512u - in_sec;
		if ((user_ssize_t)chunk > uio_resid(uio)) {
			chunk = (size_t)uio_resid(uio);
		}
		if (!sd_read_sector(lba, sec)) {
			error = EIO;
			break;
		}
		error = uiomove((caddr_t)(sec + in_sec), (int)chunk, uio);
		if (error) break;
	}
	lck_mtx_unlock(&sd_io_lock);
	return error;
}

static int
d2s_sd_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)
{
	if (!sd_ready) return ENXIO;
	int part = minor(dev);
	uint64_t blocks = (part == 1) ? sd_p1_len : (part == 0 ? sd_nsectors : 0);
	if (blocks == 0) return ENXIO;
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = 512u;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = blocks;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0u;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = 128ULL;
		return 0;
	default:
		return ENOTTY;
	}
}

static const struct cdevsw d2s_sd_cdevsw = {
	.d_open = d2s_sd_open,
	.d_close = d2s_sd_close,
	.d_read = d2s_sd_read,
	.d_write = eno_rdwrt,
	.d_ioctl = d2s_sd_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = D_DISK,
};

static void
sd_register_devnode(void)
{
	if (sd_dev_made) return;
	sd_major = cdevsw_add(-1, &d2s_sd_cdevsw);
	if (sd_major >= 0 && devfs_make_node(makedev(sd_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0644,
	    "d2ssd0") != NULL) {
		(void)devfs_make_node(makedev(sd_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0644, "disk9");
		(void)devfs_make_node(makedev(sd_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0644, "rdisk9");
		if (sd_p1_len > 0) {
			(void)devfs_make_node(makedev(sd_major, 1), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0644, "disk9s1");
			(void)devfs_make_node(makedev(sd_major, 1), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0644, "rdisk9s1");
			(void)d2s_sdmedia_publish(9u, sd_major, sd_nsectors, sd_p1_start, sd_p1_len, sd_p1_type, 0);
		}
		sd_dev_made = true;
		strlcat(sd_last, " [dev=1]", sizeof(sd_last));
		printf("D2S SD: /dev/d2ssd0 + disk9 (%llu MiB), p1(type=%#x start=%llu len=%llu)\n",
		    (sd_nsectors * 512ULL) >> 20, sd_p1_type, sd_p1_start, sd_p1_len);
	}
}

static bool
sd_upd_clk(void)
{
	uint32_t hold = ((pr_rd(g_dwmmc2, SD_CLKSEL) >> 16) & 7u) ? SD_CMD_HOLD : 0u;
	pr_wr(g_dwmmc2, SD_RINTSTS, 0xffffffffu);
	pr_wr(g_dwmmc2, SD_CMD, SD_CMD_START | hold | SD_CMD_UPD_CLK | SD_CMD_WAIT_PRV);
	for (unsigned i = 0; i < 200000; i++) {
		if ((pr_rd(g_dwmmc2, SD_CMD) & SD_CMD_START) == 0) {
			return true;
		}
		delay(1);
	}
	return false;
}

static bool
sd_send_cmd(uint32_t cmd, uint32_t arg, uint32_t *rint_out)
{
	uint32_t hold = ((pr_rd(g_dwmmc2, SD_CLKSEL) >> 16) & 7u) ? SD_CMD_HOLD : 0u;
	pr_wr(g_dwmmc2, SD_RINTSTS, 0xffffffffu);
	pr_wr(g_dwmmc2, SD_CMDARG, arg);
	pr_wr(g_dwmmc2, SD_CMD, SD_CMD_START | hold | SD_CMD_WAIT_PRV | cmd);
	for (unsigned i = 0; i < 500000; i++) {
		uint32_t r = pr_rd(g_dwmmc2, SD_RINTSTS);
		if (r & SD_INT_CMD_DONE) {
			if (rint_out) *rint_out = r;
			return (r & SD_INT_ERR) == 0;
		}
		if (r & SD_INT_ERR) {
			if (rint_out) *rint_out = r;
			return false;
		}
		delay(1);
	}
	if (rint_out) *rint_out = pr_rd(g_dwmmc2, SD_RINTSTS);
	return false;
}

static int
sd_do_init(void)
{
	if (!g_dwmmc2) g_dwmmc2 = ml_io_map(DWMMC2_PA, 0x2000);
	if (!g_pin_fsys0) g_pin_fsys0 = ml_io_map(PIN_FSYS0_PA, 0x1000);
	if (!g_dwmmc2 || !g_pin_fsys0) {
		return ENXIO;
	}
	uint32_t ver = pr_rd(g_dwmmc2, SD_VERID);
	uint32_t hcon = pr_rd(g_dwmmc2, SD_HCON);
	if (ver == 0 || ver == 0xffffffffu) {
		snprintf(sd_last, sizeof(sd_last), "bad ver=%#x", ver);
		return ENXIO;
	}

	/* 1. Power on S2MPS19 LDO15M (vmmc 2.8V) and LDO2M (vqmmc 2.8V) over ACPM */
	int pmic_id = acpm_pmic_read(S2MPS19_REG_ID);
	int l15_old = acpm_pmic_read(S2MPS19_L15CTRL);
	int l2_old  = acpm_pmic_read(S2MPS19_L2CTRL);
	int l15_new = l15_old, l2_new = l2_old;
	if (pmic_id >= 0 && l15_old >= 0 && l2_old >= 0) {
		uint8_t v15 = (l15_old & 0x3f) ? (uint8_t)(l15_old | 0xc0) : 0xe8u;
		uint8_t v2  = (l2_old  & 0x3f) ? (uint8_t)(l2_old  | 0xc0) : 0xe8u;
		(void)acpm_pmic_write(S2MPS19_L15CTRL, v15);
		delay(1000);
		(void)acpm_pmic_write(S2MPS19_L2CTRL, v2);
		delay(15000);
		l15_new = acpm_pmic_read(S2MPS19_L15CTRL);
		l2_new  = acpm_pmic_read(S2MPS19_L2CTRL);
	}

	/* 2. Configure pinctrl@13C40000 gpf1-0..5 (sd2-clk, sd2-cmd, sd2-data0..3) */
	uint32_t gpf1_old = pr_rd(g_pin_fsys0, BANK_GPF1_OFF);
	pr_wr(g_pin_fsys0, BANK_GPF1_OFF + 0x08u, (pr_rd(g_pin_fsys0, BANK_GPF1_OFF + 0x08u) & ~0xffffffu) | 0x00333330u);
	pr_wr(g_pin_fsys0, BANK_GPF1_OFF + 0x0cu, (pr_rd(g_pin_fsys0, BANK_GPF1_OFF + 0x0cu) & ~0xffffffu) | 0x00333334u);
	pr_wr(g_pin_fsys0, BANK_GPF1_OFF + 0x00u, (gpf1_old & ~0xffffffu) | 0x00222222u);
	uint32_t gpf1_new = pr_rd(g_pin_fsys0, BANK_GPF1_OFF);

	char pfx[160];
	snprintf(pfx, sizeof(pfx), "pmic=%#x L15(%#x->%#x) L2(%#x->%#x) gpf1(%#x->%#x)",
	    pmic_id, l15_old, l15_new, l2_old, l2_new, gpf1_old, gpf1_new);

	/* 3. Reset controller & FIFO */
	pr_wr(g_dwmmc2, SD_CTRL, 0x7u);
	for (unsigned i = 0; i < 100000 && (pr_rd(g_dwmmc2, SD_CTRL) & 0x7u); i++) {
		delay(1);
	}
	pr_wr(g_dwmmc2, SD_INTMASK, 0);
	pr_wr(g_dwmmc2, SD_RINTSTS, 0xffffffffu);
	pr_wr(g_dwmmc2, SD_PWREN, 1);
	pr_wr(g_dwmmc2, SD_CTYPE, 0);
	pr_wr(g_dwmmc2, SD_TMOUT, 0xffffffffu);
	delay(5000);

	pr_wr(g_dwmmc2, SD_CLKENA, 0);
	if (!sd_upd_clk()) {
		snprintf(sd_last, sizeof(sd_last), "%s clk_off timeout status=%#x", pfx, pr_rd(g_dwmmc2, SD_STATUS));
		return ETIMEDOUT;
	}
	pr_wr(g_dwmmc2, SD_CLKSRC, 0);
	pr_wr(g_dwmmc2, SD_CLKDIV, 0x40u); /* divide by 128 for init */
	pr_wr(g_dwmmc2, SD_CLKENA, 1u);
	if (!sd_upd_clk()) {
		snprintf(sd_last, sizeof(sd_last), "%s clk_on timeout status=%#x", pfx, pr_rd(g_dwmmc2, SD_STATUS));
		return ETIMEDOUT;
	}
	delay(5000);

	uint32_t rint = 0;
	if (!sd_send_cmd(SD_CMD_INIT | 0u, 0, &rint)) {
		snprintf(sd_last, sizeof(sd_last), "%s CMD0 failed rint=%#x", pfx, rint);
		return EIO;
	}
	delay(2000);

	bool cmd8_ok = sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_CRC | 8u, 0x1aa, &rint);
	uint32_t r8 = pr_rd(g_dwmmc2, SD_RESP0);
	uint32_t rint8 = rint;
	if (!cmd8_ok) {
		snprintf(sd_last, sizeof(sd_last), "%s CMD0 ok; CMD8 failed rint=%#x resp0=%#x", pfx, rint8, r8);
		return ETIMEDOUT;
	}

	uint32_t ocr = 0, r55 = 0, r41 = 0;
	bool ready = false;
	for (unsigned tries = 0; tries < 40; tries++) {
		if (!sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_CRC | 55u, 0, &r55)) {
			snprintf(sd_last, sizeof(sd_last), "%s CMD8 ok(%#x); CMD55 fail try=%u rint=%#x", pfx, r8, tries, r55);
			return EIO;
		}
		if (sd_send_cmd(SD_CMD_RESP | 41u, 0x40ff8000u, &r41)) {
			ocr = pr_rd(g_dwmmc2, SD_RESP0);
			if (ocr & (1u << 31)) {
				ready = true;
				break;
			}
		}
		delay(20000);
	}
	if (!ready) {
		snprintf(sd_last, sizeof(sd_last), "%s CMD8 ok; ACMD41 not ready ocr=%#x rint=%#x", pfx, ocr, r41);
		return ETIMEDOUT;
	}

	if (!sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_LONG | SD_CMD_RESP_CRC | 2u, 0, &rint)) {
		snprintf(sd_last, sizeof(sd_last), "%s ACMD41 ocr=%#x; CMD2 fail rint=%#x", pfx, ocr, rint);
		return EIO;
	}
	uint32_t cid0 = pr_rd(g_dwmmc2, SD_RESP0);

	if (!sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_CRC | 3u, 0, &rint)) {
		snprintf(sd_last, sizeof(sd_last), "%s CMD2 ok(%#x); CMD3 fail rint=%#x", pfx, cid0, rint);
		return EIO;
	}
	uint32_t rca = (pr_rd(g_dwmmc2, SD_RESP0) >> 16) & 0xffffu;

	if (!sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_LONG | SD_CMD_RESP_CRC | 9u, rca << 16, &rint)) {
		snprintf(sd_last, sizeof(sd_last), "%s RCA=%#x; CMD9 fail rint=%#x", pfx, rca, rint);
		return EIO;
	}
	uint32_t csd1 = pr_rd(g_dwmmc2, SD_RESP1), csd2 = pr_rd(g_dwmmc2, SD_RESP2);

	if (!sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_CRC | 7u, rca << 16, &rint)) {
		snprintf(sd_last, sizeof(sd_last), "%s RCA=%#x; CMD7 fail rint=%#x", pfx, rca, rint);
		return EIO;
	}
	(void)sd_send_cmd(SD_CMD_RESP | SD_CMD_RESP_CRC | 16u, 512, &rint);

	/* Switch to ~12.5 MHz (CLKDIV=2) */
	pr_wr(g_dwmmc2, SD_CLKENA, 0);
	(void)sd_upd_clk();
	pr_wr(g_dwmmc2, SD_CLKDIV, 2u);
	pr_wr(g_dwmmc2, SD_CLKENA, 1u);
	(void)sd_upd_clk();

	uint32_t width = (hcon >> 7) & 7u;
	sd_data_off = (ver & 0xffffu) < 0x240au ? 0x100u : 0x200u;
	sd_fifo_unit = (width <= 2u) ? (2u << width) : 4u;
	sd_hc = (ocr & (1u << 30)) != 0;
	if ((csd2 >> 30) == 1u) {
		uint64_t c_size = ((uint64_t)(csd2 & 0x3fu) << 16) | ((csd1 >> 16) & 0xffffu);
		sd_nsectors = (c_size + 1ULL) * 1024ULL;
	} else {
		sd_nsectors = 0;
	}

	uint8_t sec0[512] = {0};
	bool r0_ok = sd_read_sector(0, sec0);
	if (r0_ok && sd_nsectors > 0) {
		if (sec0[510] == 0x55 && sec0[511] == 0xaa) {
			const uint8_t *e = sec0 + 0x1be;
			unsigned ptype = e[4];
			uint32_t lba_start = (uint32_t)e[8] | ((uint32_t)e[9] << 8) |
			    ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
			uint32_t lba_len = (uint32_t)e[12] | ((uint32_t)e[13] << 8) |
			    ((uint32_t)e[14] << 16) | ((uint32_t)e[15] << 24);
			if (ptype != 0 && lba_len > 0 && (uint64_t)lba_start + lba_len <= sd_nsectors) {
				sd_p1_type = ptype;
				sd_p1_start = lba_start;
				sd_p1_len = lba_len;
			}
		}
		sd_ready = true;
		sd_register_devnode();
	}
	snprintf(sd_last, sizeof(sd_last),
	    "%s OK(%d) ocr=%#x rca=%#x cap=%lluMiB(%llusec) sec0[0..3]=%02x%02x%02x%02x sig=%02x%02x dev=%d",
	    pfx, r0_ok ? 1 : 0, ocr, rca, (sd_nsectors * 512ULL) >> 20, sd_nsectors,
	    sec0[0], sec0[1], sec0[2], sec0[3], sec0[510], sec0[511], sd_dev_made ? 1 : 0);
	return r0_ok ? 0 : EIO;
}

static int
sysctl_d2s_sd_stat SYSCTL_HANDLER_ARGS
{
	char buf[768];
	lck_mtx_lock(&periph_lock);
	if (!g_pin_alive) g_pin_alive = ml_io_map(PIN_ALIVE_PA, 0x1000);
	if (!g_dwmmc2)    g_dwmmc2    = ml_io_map(DWMMC2_PA, 0x2000);
	if (!g_pin_alive || !g_dwmmc2) {
		lck_mtx_unlock(&periph_lock);
		return ENXIO;
	}
	uint32_t gpa1_con = pr_rd(g_pin_alive, BANK_GPA1_OFF);
	uint32_t gpa1_dat = pr_rd(g_pin_alive, BANK_GPA1_OFF + 4u);
	uint32_t gpa1_pud = pr_rd(g_pin_alive, BANK_GPA1_OFF + 8u);
	uint32_t cd_pin = (gpa1_dat >> 5) & 1u;

	uint32_t ver = pr_rd(g_dwmmc2, SD_VERID);
	uint32_t hcon = pr_rd(g_dwmmc2, SD_HCON);
	uint32_t ctrl = pr_rd(g_dwmmc2, SD_CTRL);
	uint32_t pwren = pr_rd(g_dwmmc2, SD_PWREN);
	uint32_t clkena = pr_rd(g_dwmmc2, SD_CLKENA);
	uint32_t status = pr_rd(g_dwmmc2, SD_STATUS);
	uint32_t cdetect = pr_rd(g_dwmmc2, SD_CDETECT);

	snprintf(buf, sizeof(buf),
	    "gpa1(con=%#x dat=%#x pud=%#x cd_gpa1_5=%u) "
	    "dwmmc2(ver=%#x hcon=%#x ctrl=%#x pwren=%#x clkena=%#x status=%#x cdetect=%#x) %s",
	    gpa1_con, gpa1_dat, gpa1_pud, cd_pin,
	    ver, hcon, ctrl, pwren, clkena, status, cdetect, sd_last);
	lck_mtx_unlock(&periph_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_d2s_sd_cmd SYSCTL_HANDLER_ARGS
{
	if (req->newptr == USER_ADDR_NULL) {
		lck_mtx_lock(&periph_lock);
		char copy[512];
		strlcpy(copy, sd_last, sizeof(copy));
		lck_mtx_unlock(&periph_lock);
		return SYSCTL_OUT(req, copy, strlen(copy) + 1);
	}
	char cmd[32];
	size_t n = req->newlen;
	if (n == 0 || n >= sizeof(cmd)) {
		return EINVAL;
	}
	int err = SYSCTL_IN(req, cmd, n);
	if (err) {
		return err;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
		cmd[--n] = '\0';
	}
	lck_mtx_lock(&periph_lock);
	if (strcmp(cmd, "init") == 0) {
		err = sd_do_init();
	} else {
		err = EINVAL;
	}
	lck_mtx_unlock(&periph_lock);
	return err;
}

static int g_power_howto = -1;
static bool g_power_pending = false;
static int g_power_sleep_chan;

static void
d2s_power_action_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint64_t deadline;
	clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&g_power_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
	int howto = g_power_howto;
	printf("D2S POWER: executing reboot_kernel(howto=%#x)\n", howto);
	(void)reboot_kernel(howto, NULL);
}

static int
sysctl_d2s_power_action SYSCTL_HANDLER_ARGS
{
	if (req->newptr == USER_ADDR_NULL) {
		const char *st = g_power_pending ? "pending" : "ready";
		return SYSCTL_OUT(req, st, strlen(st) + 1);
	}
	char cmd[32];
	size_t n = req->newlen;
	if (n == 0 || n >= sizeof(cmd)) {
		return EINVAL;
	}
	int err = SYSCTL_IN(req, cmd, n);
	if (err) {
		return err;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
		cmd[--n] = '\0';
	}
	int howto;
	if (strcmp(cmd, "poweroff") == 0) {
		howto = RB_HALT;
	} else if (strcmp(cmd, "reboot") == 0) {
		howto = RB_AUTOBOOT;
	} else {
		return EINVAL;
	}
	lck_mtx_lock(&periph_lock);
	if (g_power_pending) {
		lck_mtx_unlock(&periph_lock);
		return EBUSY;
	}
	g_power_howto = howto;
	g_power_pending = true;
	lck_mtx_unlock(&periph_lock);

	thread_t th;
	kern_return_t kr = kernel_thread_start(d2s_power_action_thread, NULL, &th);
	if (kr != KERN_SUCCESS) {
		lck_mtx_lock(&periph_lock);
		g_power_pending = false;
		lck_mtx_unlock(&periph_lock);
		return EIO;
	}
	thread_deallocate(th);
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, d2s_torch,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_torch, "A", "S2MPB02 flashlight / torch control");

SYSCTL_PROC(_kern, OID_AUTO, d2s_power_action,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_power_action, "A", "Exynos 9825 poweroff/reboot trigger");

SYSCTL_PROC(_kern, OID_AUTO, d2s_usb_stat,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_usb_stat, "A", "Exynos 9825 DWC3 USB state probe");

SYSCTL_PROC(_kern, OID_AUTO, d2s_usb_cmd,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_usb_cmd, "A", "Exynos 9825 DWC3 USB gadget control");

SYSCTL_PROC(_kern, OID_AUTO, d2s_sd_stat,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_sd_stat, "A", "Exynos 9825 dwmmc2 microSD state probe");

SYSCTL_PROC(_kern, OID_AUTO, d2s_sd_cmd,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_d2s_sd_cmd, "A", "Exynos 9825 dwmmc2 microSD init command");

#endif /* D2S */
