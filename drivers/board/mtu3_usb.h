/*
 * MediaTek MT6899 MTU3 (SSUSB, 0x11201000) polled USB 2.0 High-Speed CDC-ACM serial gadget.
 *
 * Boot-arg:
 *   usb_log=1    start CDC-ACM serial gadget ("/dev/cu.usbmodemKLEE1" on macOS) and stream
 *                the entire loader_log live + accept simple interactive commands:
 *                  help | log | stat | mali | mali on | peek <hex> | poke <hex> <val> | reboot
 *   usb_hold=N   pause N seconds if USB hardware probe fails (0x11203ea0 == 0 or 0xffffffff).
 *
 * Pure polled PIO (no IRQs, no QMU DMA descriptors) so it works early in boot, alongside
 * live iOS 27.2 userland, and never collides with GIC configuration.
 */
#ifndef _DARWIN_MTU3_USB_H
#define _DARWIN_MTU3_USB_H

#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/signalvar.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

/* Hardware addresses from klee /proc/iomem */
#define MTU3_MAC_PHYS           0x11201000ULL
#define MTU3_MAC_SIZE           0x2e00u
#define MTU3_IPPC_PHYS          0x11203e00ULL
#define MTU3_IPPC_SIZE          0x100u
#define MTU3_U2PHY_PHYS         0x11c90300ULL /* SSUSB_SIFSLV_V2_U2PHY_COM (0x11c90000 + 0x300) */
#define MTU3_U2PHY_SIZE         0x100u

/* U2PHY_COM registers (phy-mtk-tphy.c V2) */
#define U3P_USBPHYACR0          0x000u
#define U3P_USBPHYACR5          0x014u
#define U3P_USBPHYACR6          0x018u
#define U3P_U2PHYACR4           0x020u
#define U3P_U2PHYDTM0           0x068u
#define U3P_U2PHYDTM1           0x06cu
#define PA0_RG_USB20_INTR_EN    (1u << 5)
#define PA5_RG_U2_HS_100U_U3_EN (1u << 11)
#define PA6_RG_U2_BC11_SW_EN    (1u << 23)
#define PA6_RG_U2_OTG_VBUSCMP   (1u << 20)
#define P2C_U2_GPIO_CTR_MSK     ((1u << 9) | (1u << 8))
#define P2C_FORCE_UART_EN       (1u << 26)
#define P2C_FORCE_DATAIN        (1u << 23)
#define P2C_FORCE_DM_PULLDOWN   (1u << 21)
#define P2C_FORCE_DP_PULLDOWN   (1u << 20)
#define P2C_FORCE_XCVRSEL       (1u << 19)
#define P2C_FORCE_SUSPENDM      (1u << 18)
#define P2C_FORCE_TERMSEL       (1u << 17)
#define P2C_RG_DATAIN_MSK       (0xfu << 10)
#define P2C_RG_DMPULLDOWN       (1u << 7)
#define P2C_RG_DPPULLDOWN       (1u << 6)
#define P2C_RG_XCVRSEL_MSK      (0x3u << 4)
#define P2C_RG_TERMSEL          (1u << 2)
#define P2C_DTM0_CLR_MSK        (P2C_FORCE_UART_EN | P2C_FORCE_SUSPENDM | P2C_FORCE_DATAIN | \
				 P2C_FORCE_DM_PULLDOWN | P2C_FORCE_DP_PULLDOWN | P2C_FORCE_XCVRSEL | \
				 P2C_FORCE_TERMSEL | P2C_RG_DATAIN_MSK | P2C_RG_DMPULLDOWN | \
				 P2C_RG_DPPULLDOWN | P2C_RG_XCVRSEL_MSK | P2C_RG_TERMSEL)
#define P2C_RG_UART_EN          (1u << 16)
#define P2C_FORCE_IDDIG         (1u << 9)
#define P2C_RG_VBUSVALID        (1u << 5)
#define P2C_RG_SESSEND          (1u << 4)
#define P2C_RG_AVALID           (1u << 2)
#define P2C_RG_IDDIG            (1u << 1)

/* SSUSB_DEV registers (relative to MAC) */
#define U3D_LV1ISR              0x0000u
#define U3D_LV1IECR             0x000cu
#define U3D_EPISR               0x0080u
#define U3D_EPIECR              0x008cu

#define U3D_EP0CSR              0x0100u
#define U3D_RXCOUNT0            0x0108u
#define U3D_TX1CSR0             0x0110u
#define U3D_TX1CSR1             0x0114u
#define U3D_TX1CSR2             0x0118u
#define U3D_RX1CSR0             0x0210u
#define U3D_RX1CSR1             0x0214u
#define U3D_RX1CSR2             0x0218u
#define U3D_RX1CSR3             0x021cu
#define U3D_FIFO0               0x0300u
#define U3D_CAP_EP0FFSZ         0x0c04u
#define U3D_CAP_EPNTXFFSZ       0x0c08u
#define U3D_CAP_EPNRXFFSZ       0x0c0cu
#define U3D_CAP_EPINFO          0x0c10u
#define U3D_MISC_CTRL           0x0c84u

#define U3D_TXCSR0(n)           (U3D_TX1CSR0 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_TXCSR1(n)           (U3D_TX1CSR1 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_TXCSR2(n)           (U3D_TX1CSR2 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_RXCSR0(n)           (U3D_RX1CSR0 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_RXCSR1(n)           (U3D_RX1CSR1 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_RXCSR2(n)           (U3D_RX1CSR2 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_RXCSR3(n)           (U3D_RX1CSR3 + ((uint32_t)((n) - 1) * 0x10u))
#define U3D_FIFO(n)             (U3D_FIFO0   + ((uint32_t)(n) * 0x10u))

/* EP0CSR bits */
#define EP0_SENDSTALL           (1u << 25)
#define EP0_FIFOFULL            (1u << 23)
#define EP0_SENTSTALL           (1u << 22)
#define EP0_DPHTX               (1u << 20)
#define EP0_DATAEND             (1u << 19)
#define EP0_TXPKTRDY            (1u << 18)
#define EP0_SETUPPKTRDY         (1u << 17)
#define EP0_RXPKTRDY            (1u << 16)
#define EP0_W1C_BITS            (~(EP0_RXPKTRDY | EP0_SETUPPKTRDY | EP0_SENTSTALL))

/* TXnCSR bits */
#define TX_FIFOFULL             (1u << 25)
#define TX_FIFOEMPTY            (1u << 24)
#define TX_SENTSTALL            (1u << 22)
#define TX_SENDSTALL            (1u << 21)
#define TX_FLUSHFIFO            (1u << 20)
#define TX_TXPKTRDY             (1u << 16)
#define TX_W1C_BITS             (~TX_SENTSTALL)

/* RXnCSR bits */
#define RX_SENTSTALL            (1u << 22)
#define RX_SENDSTALL            (1u << 21)
#define RX_FLUSHFIFO            (1u << 20)
#define RX_RXPKTRDY             (1u << 16)
#define RX_W1C_BITS             (~(RX_SENTSTALL | RX_RXPKTRDY))

/* MISC_CTRL bits */
#define VBUS_ON                 (1u << 1)
#define VBUS_FRC_EN             (1u << 0)

/* EPCTL CSR */
#define U3D_DEVICE_CONF         0x0800u
#define U3D_EP_RST              0x0804u
#define U3D_DEV_LINK_INTR_EN    0x0850u
#define U3D_DEV_LINK_INTR       0x0854u
#define DEV_ADDR_MSK            (0x7fu << 24)
#define DEV_ADDR(x)             (((x) & 0x7fu) << 24)
#define SW_USB2_3_SEL_EN        (1u << 17)
#define SW_USB2_3_SEL           (1u << 16)
#define SSUSB_DEV_SPEED(x)      ((x) & 0x7u)
#define MTU3_SPEED_FULL         1u
#define MTU3_SPEED_HIGH         3u

/* USB3 CSR */
#define U3D_USB3_CONFIG         0x141cu
#define USB3_EN                 (1u << 0)

/* USB2 CSR */
#define U3D_POWER_MANAGEMENT    0x2404u
#define U3D_COMMON_USB_INTR_EN  0x2418u
#define U3D_COMMON_USB_INTR     0x241cu
#define U3D_LINK_RESET_INFO     0x2424u
#define WTCHRP_MSK              (0xfu << 16)
#define EP0_ST_SETUP            0u
#define EP0_ST_TX               1u
#define EP0_ST_TX_END           2u
#define EP0_ST_RX               3u
#define EP0ISR                  (1u << 0)
#define SETUPENDISR             (1u << 16)
#define SOFT_CONN               (1u << 6)
#define HS_ENABLE               (1u << 5)
#define RESET_INTR              (1u << 2)
#define DISCONN_INTR            (1u << 5)
#define SUSPEND_INTR            (1u << 0)

/* IPPC registers (relative to IPPC) */
#define IPPC_PW_CTRL0           0x0000u
#define IPPC_PW_CTRL1           0x0004u
#define IPPC_PW_CTRL2           0x0008u
#define IPPC_PW_STS1            0x0010u
#define IPPC_PW_STS2            0x0014u
#define IPPC_OTG_STS            0x0018u
#define IPPC_U3_CTRL_0P         0x0030u
#define IPPC_U2_CTRL_0P         0x0050u
#define IPPC_DEV_RST_CTRL       0x0098u
#define IPPC_HW_ID              0x00a0u
#define IPPC_HW_SUB_ID          0x00a4u

#define SSUSB_IP_DEV_PDN        (1u << 0)
#define SSUSB_SYSPLL_STABLE     (1u << 0)
#define SSUSB_U2_MAC_SYS_RST_B  (1u << 0)
#define SSUSB_U3_PORT_PDN       (1u << 1)
#define SSUSB_U3_PORT_DIS       (1u << 0)
#define SSUSB_U2_PORT_OTG_SEL   (1u << 7)
#define SSUSB_U2_PORT_HOST      (1u << 2)
#define SSUSB_U2_PORT_PDN       (1u << 1)
#define SSUSB_U2_PORT_DIS       (1u << 0)
#define SSUSB_DEV_SW_RST        (1u << 0)

/* loader_log exports from osfmk/arm64/loader_log.c */
extern char     loader_log[];
extern uint32_t loader_log_len;
extern uint32_t loader_log_ring_at;
extern bool     loader_log_wrapped;
#define MTU3_LOADER_HEAD        (256u * 1024u)
#define MTU3_LOADER_RING        (1024u * 1024u)
extern void psci_system_reset(void);
static char g_mali_log[4096];
static uint32_t g_mali_log_len;
static bool mali_usb_exec(const char *line);

struct mtu3_state {
	vm_offset_t mac;
	vm_offset_t ippc;
	bool        separate_fifo;
	bool        configured;
	bool        dtr;
	bool        host_synced;
	bool        ep0_in_active;
	bool        ep0_out_active;
	uint8_t     ep0_state;
	uint8_t     ep0_out_req;
	uint16_t    ep0_in_len;
	uint16_t    ep0_in_pos;
	uint16_t    ep0_out_len;
	uint16_t    ep0_out_pos;
	uint16_t    bulk_maxp;
	uint8_t     ep0_buf[128];
	uint8_t     line_coding[7];
	uint32_t    head_pos;
	uint32_t    ring_pos;
	bool        ring_seen_wrap;
	uint32_t    reset_cnt;
	uint32_t    setup_cnt;
	uint32_t    tx_bytes;
	uint32_t    rx_bytes;
	uint32_t    rx_rdy_hits;
	uint32_t    last_rx_csr0;
	uint32_t    last_rx_csr3;
	uint32_t    last_rx_cnt;
	char        cmd_buf[128];
	uint32_t    cmd_len;
	char        out_ring[16384];
	uint32_t    out_head;
	uint32_t    out_tail;
};

static struct mtu3_state g_mtu3;

static inline uint32_t
mtu3_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
mtu3_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static inline void
mtu3_fifo_wr(vm_offset_t base, uint32_t ep, const uint8_t *src, uint32_t len)
{
	volatile uint8_t *f8 = (volatile uint8_t *)(base + U3D_FIFO(ep));
	volatile uint16_t *f16 = (volatile uint16_t *)(base + U3D_FIFO(ep));
	volatile uint32_t *f32 = (volatile uint32_t *)(base + U3D_FIFO(ep));
	uint32_t i = 0;

	while (i + 4 <= len) {
		uint32_t w;

		memcpy(&w, src + i, 4);
		*f32 = w;
		i += 4;
	}
	if (i + 2 <= len) {
		uint16_t h;

		memcpy(&h, src + i, 2);
		*f16 = h;
		i += 2;
	}
	if (i < len) {
		*f8 = src[i];
	}
}

static inline void
mtu3_fifo_rd(vm_offset_t base, uint32_t ep, uint8_t *dst, uint32_t len)
{
	volatile uint32_t *f32 = (volatile uint32_t *)(base + U3D_FIFO(ep));
	uint32_t i = 0;

	while (i + 4 <= len) {
		uint32_t w = *f32;

		memcpy(dst + i, &w, 4);
		i += 4;
	}
	if (i < len) {
		uint32_t w = *f32;

		memcpy(dst + i, &w, len - i);
	}
}

/* USB 2.0 CDC-ACM descriptors */
static const uint8_t mtu3_dev_desc[18] = {
	18, 0x01,               /* bLength, DEVICE */
	0x00, 0x02,             /* bcdUSB = 2.00 */
	0x02, 0x00, 0x00,       /* bDeviceClass = CDC, subclass 0, proto 0 */
	64,                     /* bMaxPacketSize0 */
	0x6b, 0x1d,             /* idVendor  = 0x1D6B */
	0x04, 0x01,             /* idProduct = 0x0104 */
	0x00, 0x01,             /* bcdDevice = 1.00 */
	1, 2, 3,                /* iManufacturer, iProduct, iSerial */
	1                       /* bNumConfigurations */
};

static const uint8_t mtu3_dev_qual[10] = {
	10, 0x06, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 1, 0
};

static uint8_t mtu3_cfg_desc[67] = {
	/* Configuration Descriptor (9) */
	9, 0x02, 67, 0x00, 2, 1, 0, 0xc0, 50,
	/* Interface 0: CDC Comm (9) */
	9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	/* Header Functional (5) */
	5, 0x24, 0x00, 0x10, 0x01,
	/* Call Management Functional (5) */
	5, 0x24, 0x01, 0x00, 1,
	/* ACM Functional (4) */
	4, 0x24, 0x02, 0x02,
	/* Union Functional (5) */
	5, 0x24, 0x06, 0, 1,
	/* Endpoint 2 IN: Interrupt Notify (7) */
	7, 0x05, 0x82, 0x03, 16, 0x00, 10,
	/* Interface 1: CDC Data (9) */
	9, 0x04, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	/* Endpoint 1 OUT: Bulk (7) */
	7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
	/* Endpoint 1 IN: Bulk (7) */
	7, 0x05, 0x81, 0x02, 0x00, 0x02, 0
};

static uint32_t
mtu3_make_str_desc(uint8_t *out, const char *s)
{
	uint32_t n = 0;

	while (s[n] != '\0' && n < 40) {
		out[2 + n * 2] = (uint8_t)s[n];
		out[3 + n * 2] = 0;
		n++;
	}
	out[0] = (uint8_t)(2 + n * 2);
	out[1] = 0x03;
	return 2 + n * 2;
}

static void
mtu3_out_put(const char *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		uint32_t next = (g_mtu3.out_head + 1u) % (uint32_t)sizeof(g_mtu3.out_ring);

		if (next == g_mtu3.out_tail) {
			break;
		}
		g_mtu3.out_ring[g_mtu3.out_head] = s[i];
		g_mtu3.out_head = next;
	}
}

static void
mtu3_out_str(const char *s)
{
	mtu3_out_put(s, (uint32_t)strlen(s));
}

static void __printflike(1, 2)
mtu3_out_printf(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if ((uint32_t)n >= sizeof(buf)) {
			n = (int)sizeof(buf) - 1;
		}
		mtu3_out_put(buf, (uint32_t)n);
	}
}

static void
mtu3_cfg_eps(struct mtu3_state *u)
{
	uint32_t spd = SSUSB_DEV_SPEED(mtu3_rd(u->mac, U3D_DEVICE_CONF));
	uint16_t maxp = (spd == MTU3_SPEED_FULL) ? 64u : 512u;
	uint32_t segsz = (maxp == 64u) ? 6u : 9u; /* ilog2(maxp) */
	uint32_t rx_addr = u->separate_fifo ? 0u : (maxp >> 4);
	uint32_t int_addr = (u->separate_fifo ? maxp : (maxp * 2u)) >> 4;

	u->bulk_maxp = maxp;
	mtu3_cfg_desc[57] = (uint8_t)(maxp & 0xff);
	mtu3_cfg_desc[58] = (uint8_t)(maxp >> 8);
	mtu3_cfg_desc[64] = (uint8_t)(maxp & 0xff);
	mtu3_cfg_desc[65] = (uint8_t)(maxp >> 8);

	/* Reset EP1 IN/OUT & EP2 IN */
	mtu3_wr(u->mac, U3D_EP_RST, (1u << 17) | (1u << 1) | (1u << 18));
	mtu3_wr(u->mac, U3D_EP_RST, 0);

	/* EP1 IN: Bulk TX (PIO, no DMAREQEN) */
	mtu3_wr(u->mac, U3D_TXCSR0(1), maxp);
	mtu3_wr(u->mac, U3D_TXCSR1(1), (0u << 4)); /* TYPE_BULK */
	mtu3_wr(u->mac, U3D_TXCSR2(1), (segsz << 16) | 0u);

	/* EP1 OUT: Bulk RX (PIO, no DMAREQEN) */
	mtu3_wr(u->mac, U3D_RXCSR0(1), maxp);
	mtu3_wr(u->mac, U3D_RXCSR1(1), (0u << 4)); /* TYPE_BULK */
	mtu3_wr(u->mac, U3D_RXCSR2(1), (segsz << 16) | rx_addr);

	/* EP2 IN: Interrupt Notify (16 B) */
	mtu3_wr(u->mac, U3D_TXCSR0(2), 16u);
	mtu3_wr(u->mac, U3D_TXCSR1(2), (1u << 4)); /* TYPE_INT */
	mtu3_wr(u->mac, U3D_TXCSR2(2), (10u << 24) | (6u << 16) | int_addr);
}

static void
mtu3_ep0_send_next(struct mtu3_state *u)
{
	uint32_t rem = (uint32_t)(u->ep0_in_len - u->ep0_in_pos);
	uint32_t chunk = (rem > 64u) ? 64u : rem;
	uint32_t csr;

	if (chunk > 0) {
		mtu3_fifo_wr(u->mac, 0, u->ep0_buf + u->ep0_in_pos, chunk);
		u->ep0_in_pos = (uint16_t)(u->ep0_in_pos + chunk);
	}
	/* Match mtu3_gadget_ep0.c: do NOT combine EP0_TXPKTRDY | EP0_DATAEND; send DATAEND in TX_END! */
	if (chunk < 64u || u->ep0_in_pos >= u->ep0_in_len) {
		u->ep0_state = EP0_ST_TX_END;
	} else {
		u->ep0_state = EP0_ST_TX;
	}
	csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_TXPKTRDY;
	mtu3_wr(u->mac, U3D_EP0CSR, csr);
}

static void
mtu3_ep0_stall(struct mtu3_state *u, bool with_setup_clr)
{
	uint32_t csr = mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS;

	csr |= EP0_SENDSTALL | (with_setup_clr ? EP0_SETUPPKTRDY : 0u);
	mtu3_wr(u->mac, U3D_EP0CSR, csr);
	u->ep0_state = EP0_ST_SETUP;
	u->ep0_in_active = false;
	u->ep0_out_active = false;
}

static void
mtu3_handle_setup(struct mtu3_state *u, const uint8_t s[8])
{
	uint8_t bm = s[0], req = s[1];
	uint16_t wval = (uint16_t)(s[2] | (s[3] << 8));
	uint16_t wlen = (uint16_t)(s[6] | (s[7] << 8));
	uint32_t csr;

	u->setup_cnt++;
	u->ep0_state = EP0_ST_SETUP;
	u->ep0_in_active = false;
	u->ep0_out_active = false;

	if ((bm & 0x60u) == 0x00u) {
		/* Standard request */
		switch (req) {
		case 0x05: { /* SET_ADDRESS */
			uint32_t conf = mtu3_rd(u->mac, U3D_DEVICE_CONF) & ~DEV_ADDR_MSK;

			mtu3_wr(u->mac, U3D_DEVICE_CONF, conf | DEV_ADDR(wval));
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			return;
		}
		case 0x06: { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(wval >> 8);
			uint8_t didx = (uint8_t)(wval & 0xff);
			uint32_t len = 0;

			if (dtype == 0x01) {
				memcpy(u->ep0_buf, mtu3_dev_desc, sizeof(mtu3_dev_desc));
				len = sizeof(mtu3_dev_desc);
			} else if (dtype == 0x02) {
				uint32_t spd = SSUSB_DEV_SPEED(mtu3_rd(u->mac, U3D_DEVICE_CONF));
				uint16_t maxp = (spd == MTU3_SPEED_FULL) ? 64u : 512u;

				mtu3_cfg_desc[57] = (uint8_t)(maxp & 0xff);
				mtu3_cfg_desc[58] = (uint8_t)(maxp >> 8);
				mtu3_cfg_desc[64] = (uint8_t)(maxp & 0xff);
				mtu3_cfg_desc[65] = (uint8_t)(maxp >> 8);
				memcpy(u->ep0_buf, mtu3_cfg_desc, sizeof(mtu3_cfg_desc));
				len = sizeof(mtu3_cfg_desc);
			} else if (dtype == 0x06) {
				memcpy(u->ep0_buf, mtu3_dev_qual, sizeof(mtu3_dev_qual));
				len = sizeof(mtu3_dev_qual);
			} else if (dtype == 0x03) {
				if (didx == 0) {
					u->ep0_buf[0] = 4; u->ep0_buf[1] = 3;
					u->ep0_buf[2] = 0x09; u->ep0_buf[3] = 0x04;
					len = 4;
				} else if (didx == 1) {
					len = mtu3_make_str_desc(u->ep0_buf, "HakiOS");
				} else if (didx == 2) {
					len = mtu3_make_str_desc(u->ep0_buf, "klee-xnu-usb");
				} else if (didx == 3) {
					len = mtu3_make_str_desc(u->ep0_buf, "KLEE1");
				} else {
					mtu3_ep0_stall(u, true);
					return;
				}
			} else {
				mtu3_ep0_stall(u, true);
				return;
			}
			if (len > wlen) {
				len = wlen;
			}
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DPHTX;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			u->ep0_in_len = (uint16_t)len;
			u->ep0_in_pos = 0;
			u->ep0_in_active = true;
			mtu3_ep0_send_next(u);
			return;
		}
		case 0x08: /* GET_CONFIGURATION */
			u->ep0_buf[0] = u->configured ? 1u : 0u;
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DPHTX;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			u->ep0_in_len = (wlen > 0) ? 1u : 0u;
			u->ep0_in_pos = 0;
			u->ep0_in_active = true;
			mtu3_ep0_send_next(u);
			return;
		case 0x09: /* SET_CONFIGURATION */
			u->configured = ((wval & 0xffu) != 0);
			if (u->configured) {
				mtu3_cfg_eps(u);
			}
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			return;
		case 0x00: /* GET_STATUS */
			u->ep0_buf[0] = ((bm & 0x1fu) == 0) ? 1u : 0u; /* self-powered */
			u->ep0_buf[1] = 0;
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DPHTX;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			u->ep0_in_len = (wlen >= 2) ? 2u : wlen;
			u->ep0_in_pos = 0;
			u->ep0_in_active = true;
			mtu3_ep0_send_next(u);
			return;
		case 0x01: /* CLEAR_FEATURE */
		case 0x03: /* SET_FEATURE */
		case 0x0b: /* SET_INTERFACE */
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			return;
		default:
			mtu3_ep0_stall(u, true);
			return;
		}
	}

	if ((bm & 0x60u) == 0x20u) {
		/* CDC ACM class requests */
		switch (req) {
		case 0x20: /* SET_LINE_CODING (7 bytes OUT) */
			if (wlen > 0 && wlen <= sizeof(u->ep0_buf)) {
				csr = (mtu3_rd(u->mac, U3D_EP0CSR) & (EP0_W1C_BITS & ~EP0_DPHTX)) | EP0_SETUPPKTRDY;
				mtu3_wr(u->mac, U3D_EP0CSR, csr);
				u->ep0_out_active = true;
				u->ep0_out_req = req;
				u->ep0_out_len = wlen;
				u->ep0_out_pos = 0;
			} else {
				csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
				mtu3_wr(u->mac, U3D_EP0CSR, csr);
			}
			return;
		case 0x21: /* GET_LINE_CODING */
			memcpy(u->ep0_buf, u->line_coding, 7);
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DPHTX;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			u->ep0_in_len = (wlen < 7) ? wlen : 7u;
			u->ep0_in_pos = 0;
			u->ep0_in_active = true;
			mtu3_ep0_send_next(u);
			return;
		case 0x22: { /* SET_CONTROL_LINE_STATE */
			bool new_dtr = (wval & 1u) != 0;

			if (new_dtr && !u->dtr) {
				u->host_synced = false; /* stream banner + full log on connect */
			}
			u->dtr = new_dtr;
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			return;
		}
		case 0x23: /* SEND_BREAK */
			csr = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_SETUPPKTRDY | EP0_DATAEND;
			mtu3_wr(u->mac, U3D_EP0CSR, csr);
			return;
		default:
			mtu3_ep0_stall(u, true);
			return;
		}
	}

	mtu3_ep0_stall(u, true);
}

static void
mtu3_dump_loader_log(struct mtu3_state *u, bool from_start)
{
	uint32_t llen = loader_log_len;
	uint32_t head_end = (llen < MTU3_LOADER_HEAD) ? llen : MTU3_LOADER_HEAD;

	if (from_start) {
		u->head_pos = 0;
		u->ring_pos = 0;
		u->ring_seen_wrap = false;
	}
	/* Stream head */
	while (u->head_pos < head_end) {
		uint32_t avail = head_end - u->head_pos;
		uint32_t free_sp = ((u->out_tail + (uint32_t)sizeof(u->out_ring) - u->out_head - 1u) %
		    (uint32_t)sizeof(u->out_ring));

		if (free_sp < 64u) {
			break;
		}
		if (avail > free_sp) {
			avail = free_sp;
		}
		if (avail > 512u) {
			avail = 512u;
		}
		mtu3_out_put(loader_log + u->head_pos, avail);
		u->head_pos += avail;
	}
	/* Stream ring (only once head is caught up) */
	if (u->head_pos >= head_end && llen >= MTU3_LOADER_HEAD) {
		uint32_t rat = loader_log_ring_at % MTU3_LOADER_RING;
		bool wrapped = loader_log_wrapped;

		if (wrapped && !u->ring_seen_wrap) {
			u->ring_seen_wrap = true;
			u->ring_pos = rat;
		}
		while (u->ring_pos != rat) {
			uint32_t free_sp = ((u->out_tail + (uint32_t)sizeof(u->out_ring) - u->out_head - 1u) %
			    (uint32_t)sizeof(u->out_ring));
			uint32_t chunk;

			if (free_sp < 64u) {
				break;
			}
			chunk = (rat > u->ring_pos) ? (rat - u->ring_pos) : (MTU3_LOADER_RING - u->ring_pos);
			if (chunk > free_sp) {
				chunk = free_sp;
			}
			if (chunk > 512u) {
				chunk = 512u;
			}
			mtu3_out_put(loader_log + MTU3_LOADER_HEAD + u->ring_pos, chunk);
			u->ring_pos = (u->ring_pos + chunk) % MTU3_LOADER_RING;
		}
	}
}

static bool
mtu3_parse_hex(const char *s, uint64_t *out)
{
	uint64_t v = 0;
	bool any = false;

	while (*s == ' ' || *s == '\t') {
		s++;
	}
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	while (*s != '\0' && *s != ' ' && *s != '\t') {
		char c = *s++;
		uint64_t d;

		if (c >= '0' && c <= '9') {
			d = (uint64_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (uint64_t)(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			d = (uint64_t)(c - 'A' + 10);
		} else {
			return false;
		}
		v = (v << 4) | d;
		any = true;
	}
	if (!any) {
		return false;
	}
	*out = v;
	return true;
}

static void
mtu3_cmd_mali(bool power_on)
{
	vm_offset_t pwr_va = ml_io_map((vm_offset_t)0x1c001f04ULL, 0x10);
	vm_offset_t gpr_va = ml_io_map((vm_offset_t)0x13c4fd1cULL, 0x64);
	vm_offset_t mctl   = ml_io_map((vm_offset_t)0x13c62000ULL, 0x80);
	vm_offset_t mmem   = ml_io_map((vm_offset_t)0x13c4fd80ULL, 0x280);
	vm_offset_t gpu_va = ml_io_map((vm_offset_t)0x13000000ULL, 0x1000);
	uint32_t pwr = pwr_va ? *(volatile uint32_t *)pwr_va : 0;
	uint32_t magic = gpr_va ? *(volatile uint32_t *)(gpr_va + 13u * 4u) : 0;

	if (power_on && magic != 0 && mctl != 0 && mmem != 0) {
		volatile uint32_t *tx = (volatile uint32_t *)(mmem + 4u * 4u);
		volatile uint32_t *rx = (volatile uint32_t *)(mmem + 58u * 4u);
		uint32_t wait_ms, rbit = 0;

		tx[0] = magic; tx[1] = 6u; tx[2] = 0; tx[3] = 0;
		tx[4] = 1u;    tx[5] = 0;  tx[6] = 0; tx[7] = 0;
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)(mctl + 0x04) = (1u << 1);
		__asm__ volatile("dsb sy" ::: "memory");
		for (wait_ms = 0; wait_ms < 500; wait_ms++) {
			rbit = *(volatile uint32_t *)(mctl + 0x78);
			if (rbit & (1u << 1)) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		mtu3_out_printf("IPI(cmd=6,1) wait=%ums recv=%#x rx=%#x,%#x,%#x\r\n",
		    wait_ms, rbit, rx[0], rx[1], rx[4]);
		if (rbit & (1u << 1)) {
			*(volatile uint32_t *)(mctl + 0x74) = (1u << 1);
		}
		pwr = pwr_va ? *(volatile uint32_t *)pwr_va : 0;
	}
	mtu3_out_printf("mfg0=%#x magic=%#x\r\n", pwr, magic);
	if ((pwr >> 30) == 3u && gpu_va != 0) {
		mtu3_out_printf("GPU_ID=%#x L2=%#x CSF=%#x SH=%#x L2P=%#x MCU=%#x\r\n",
		    *(volatile uint32_t *)(gpu_va + 0x000),
		    *(volatile uint32_t *)(gpu_va + 0x004),
		    *(volatile uint32_t *)(gpu_va + 0x01c),
		    *(volatile uint32_t *)(gpu_va + 0x100),
		    *(volatile uint32_t *)(gpu_va + 0x120),
		    *(volatile uint32_t *)(gpu_va + 0x704));
	}
}

static uint8_t  g_mali_ul_buf[65536];
static char     g_mali_ul_last_slot;
static uint32_t g_mali_ul_last_size;
static uint32_t g_mali_ul_last_fnv;
char            g_mali_hot_slot;

static bool
mtu3_parse_dec(const char *s, uint64_t *out)
{
	uint64_t v = 0;
	bool any = false;

	while (*s == ' ' || *s == '\t') {
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		v = v * 10ULL + (uint64_t)(*s - '0');
		any = true;
		s++;
	}
	if (!any) {
		return false;
	}
	*out = v;
	return true;
}

static void
mtu3_flush_tx_sync(struct mtu3_state *u)
{
	for (uint32_t w = 0; w < 2000 && u->out_head != u->out_tail; w++) {
		uint32_t txcsr = mtu3_rd(u->mac, U3D_TXCSR0(1));

		if (!(txcsr & TX_TXPKTRDY)) {
			uint8_t pkt[512];
			uint32_t n = 0;
			uint32_t maxp = (u->bulk_maxp > 0 && u->bulk_maxp <= 512u) ? u->bulk_maxp : 512u;

			while (u->out_head != u->out_tail && n < maxp) {
				pkt[n++] = (uint8_t)u->out_ring[u->out_tail];
				u->out_tail = (u->out_tail + 1u) % (uint32_t)sizeof(u->out_ring);
			}
			if (n > 0) {
				mtu3_fifo_wr(u->mac, 1, pkt, n);
				mtu3_wr(u->mac, U3D_TXCSR0(1), (txcsr & TX_W1C_BITS) | TX_TXPKTRDY);
				u->tx_bytes += n;
			}
		} else {
			delay_for_interval(50, NSEC_PER_USEC);
		}
	}
}

static int
mtu3_ensure_dir(const char *fullpath, const char *parent, const char *name, vfs_context_t ctx)
{
	vnode_t vp = NULLVP, dvp = NULLVP;
	struct componentname cn;
	struct vnode_attr va;
	int err;

	if (vnode_lookup(fullpath, 0, &vp, ctx) == 0) {
		vnode_put(vp);
		return 0;
	}
	err = vnode_lookup(parent, 0, &dvp, ctx);
	if (err != 0) {
		return err;
	}
	memset(&cn, 0, sizeof(cn));
	cn.cn_nameiop = CREATE;
	cn.cn_flags = ISLASTCN;
	cn.cn_context = ctx;
	cn.cn_pnbuf = CAST_DOWN(char *, name);
	cn.cn_pnlen = (int)strlen(name) + 1;
	cn.cn_nameptr = CAST_DOWN(char *, name);
	cn.cn_namelen = (int)strlen(name);
	cn.cn_hash = 0;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_type, VDIR);
	VATTR_SET(&va, va_mode, 0755);
	err = VNOP_MKDIR(dvp, &vp, &cn, &va, ctx);
	if (err == 0 && vp != NULLVP) {
		vnode_put(vp);
	}
	vnode_put(dvp);
	return (err == EEXIST) ? 0 : err;
}

static char
mtu3_read_active_slot_disk(vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	char ch = '0';
	int left = 0;

	if (vnode_open("/private/var/mali/active", FREAD, 0, 0, &vp, ctx) != 0) {
		return '0';
	}
	(void)vn_rdwr(UIO_READ, vp, &ch, 1, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
	(void)vnode_close(vp, FREAD, ctx);
	return (ch == 'a' || ch == 'b') ? ch : '0';
}

static int
mtu3_write_small_file(const char *path, const void *buf, size_t len, int mode, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int err, left = 0;

	err = vnode_open(path, FWRITE | O_CREAT | O_TRUNC, mode, 0, &vp, ctx);
	if (err != 0) {
		return err;
	}
	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)buf, (int)len, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
	(void)vnode_close(vp, FWRITE, ctx);
	return (err == 0 && left == 0) ? 0 : (err ? err : EIO);
}

static int
mtu3_restart_backboardd_cb(proc_t p, void *arg)
{
	uint32_t *cnt = (uint32_t *)arg;
	char pname[32];

	proc_name(proc_pid(p), pname, sizeof(pname));
	if (strcmp(pname, "backboardd") == 0) {
		psignal(p, SIGKILL);
		(*cnt)++;
	}
	return PROC_RETURNED;
}

static void
mtu3_cmd_mali_upload(struct mtu3_state *u, const char *arg)
{
	vfs_context_t ctx = vfs_context_kernel();
	uint64_t want = 0, got = 0, file_off = 0;
	uint32_t buf_pos = 0, fnv = 2166136261u, idle_us = 0;
	char cur, slot;
	char path[64];
	vnode_t vp = NULLVP;
	int err;

	if (!mtu3_parse_dec(arg, &want) || want == 0 || want > (32ULL * 1024ULL * 1024ULL)) {
		mtu3_out_str("UPLOAD_ERR usage: mali_upload <1..33554432>\r\n");
		return;
	}
	err = mtu3_ensure_dir("/private/var/mali", "/private/var", "mali", ctx);
	if (err != 0) {
		mtu3_out_printf("UPLOAD_ERR mkdir /private/var/mali failed (%d)\r\n", err);
		return;
	}
	cur = mtu3_read_active_slot_disk(ctx);
	slot = (cur == 'a') ? 'b' : 'a';
	snprintf(path, sizeof(path), "/private/var/mali/%c.bin", slot);
	err = vnode_open(path, FWRITE | O_CREAT | O_TRUNC, 0755, 0, &vp, ctx);
	if (err != 0) {
		mtu3_out_printf("UPLOAD_ERR open %s failed (%d)\r\n", path, err);
		return;
	}
	mtu3_out_printf("READY %c %llu\r\n", slot, (unsigned long long)want);
	mtu3_flush_tx_sync(u);

	while (got < want) {
		uint32_t rxcsr = mtu3_rd(u->mac, U3D_RXCSR0(1));

		if ((rxcsr & RX_RXPKTRDY) || !(rxcsr & (1u << 17))) {
			uint32_t rxcsr3 = mtu3_rd(u->mac, U3D_RXCSR3(1));
			uint32_t cnt = rxcsr3 & 0xfffu;

			if (cnt == 0) {
				cnt = (rxcsr3 >> 16) & 0xfffu;
			}
			if (cnt > 0 && cnt <= 512u) {
				uint8_t pkt[512];
				uint32_t take = cnt;

				if ((uint64_t)take > want - got) {
					take = (uint32_t)(want - got);
				}
				mtu3_fifo_rd(u->mac, 1, pkt, cnt);
				u->rx_bytes += cnt;
				for (uint32_t i = 0; i < take; i++) {
					fnv ^= pkt[i];
					fnv *= 16777619u;
				}
				if (buf_pos + take > sizeof(g_mali_ul_buf)) {
					int left = 0;

					err = vn_rdwr(UIO_WRITE, vp, (caddr_t)g_mali_ul_buf, (int)buf_pos,
					    (off_t)file_off, UIO_SYSSPACE, 0, vfs_context_ucred(ctx),
					    &left, vfs_context_proc(ctx));
					if (err != 0 || left != 0) {
						(void)vnode_close(vp, FWRITE, ctx);
						mtu3_wr(u->mac, U3D_RXCSR0(1), (rxcsr & RX_W1C_BITS) | RX_RXPKTRDY);
						mtu3_out_printf("UPLOAD_ERR write failed (%d left=%d)\r\n", err, left);
						return;
					}
					file_off += buf_pos;
					buf_pos = 0;
				}
				memcpy(g_mali_ul_buf + buf_pos, pkt, take);
				buf_pos += take;
				got += take;
				idle_us = 0;
			}
			mtu3_wr(u->mac, U3D_RXCSR0(1), (rxcsr & RX_W1C_BITS) | RX_RXPKTRDY);
		} else {
			delay_for_interval(10, NSEC_PER_USEC);
			idle_us += 10u;
			if (idle_us > 15000000u) {
				(void)vnode_close(vp, FWRITE, ctx);
				mtu3_out_printf("UPLOAD_ERR timeout %llu/%llu\r\n",
				    (unsigned long long)got, (unsigned long long)want);
				return;
			}
		}
	}
	if (buf_pos > 0) {
		int left = 0;

		err = vn_rdwr(UIO_WRITE, vp, (caddr_t)g_mali_ul_buf, (int)buf_pos,
		    (off_t)file_off, UIO_SYSSPACE, 0, vfs_context_ucred(ctx),
		    &left, vfs_context_proc(ctx));
		if (err != 0 || left != 0) {
			(void)vnode_close(vp, FWRITE, ctx);
			mtu3_out_printf("UPLOAD_ERR final write failed (%d left=%d)\r\n", err, left);
			return;
		}
	}
	(void)vnode_close(vp, FWRITE, ctx);
	g_mali_ul_last_slot = slot;
	g_mali_ul_last_size = (uint32_t)got;
	g_mali_ul_last_fnv = fnv;
	mtu3_out_printf("UPLOAD_OK %c %llu %08x\r\n", slot, (unsigned long long)got, fnv);
}

static void
mtu3_cmd_mali_reload(struct mtu3_state *u)
{
	vfs_context_t ctx = vfs_context_kernel();
	char slot = g_mali_ul_last_slot;
	uint32_t killed = 0;
	int err;

	(void)u;
	if (slot != 'a' && slot != 'b') {
		mtu3_out_str("RELOAD_ERR nothing uploaded yet\r\n");
		return;
	}
	err = mtu3_write_small_file("/private/var/mali/active", &slot, 1, 0644, ctx);
	if (err != 0) {
		mtu3_out_printf("RELOAD_ERR write active failed (%d)\r\n", err);
		return;
	}
	g_mali_hot_slot = slot;
	proc_iterate(PROC_ALLPROCLIST, mtu3_restart_backboardd_cb, &killed, NULL, NULL);
	mtu3_out_printf("RELOAD_OK slot=%c killed=%u\r\n", slot, killed);
}

static void
mtu3_cmd_mali_clear(struct mtu3_state *u)
{
	vfs_context_t ctx = vfs_context_kernel();
	char zero = '0';
	uint32_t killed = 0;

	(void)u;
	(void)mtu3_ensure_dir("/private/var/mali", "/private/var", "mali", ctx);
	(void)mtu3_write_small_file("/private/var/mali/active", &zero, 1, 0644, ctx);
	g_mali_hot_slot = '0';
	proc_iterate(PROC_ALLPROCLIST, mtu3_restart_backboardd_cb, &killed, NULL, NULL);
	mtu3_out_printf("CLEAR_OK slot=0 killed=%u\r\n", killed);
}

static void
mtu3_exec_cmd(struct mtu3_state *u, char *line)
{
	while (*line == ' ' || *line == '\t') {
		line++;
	}
	if (line[0] == '\0') {
		mtu3_out_str("klee> ");
		return;
	}
	if (strcmp(line, "help") == 0) {
		mtu3_out_str("cmds: help | log | stat | mali | mali on | peek <hex> | poke <hex> <val> | reboot\r\n");
		mtu3_out_str("mali: md | mglb | mcsg | mcs | mcmd | mdesc | mcode | mpwr | mdb | msu | mrerun | mtri | mtri_dump | mtri_desc\r\n");
		mtu3_out_str("hot : mali_upload <bytes> | mali_reload | mali_clear | mali_slot\r\n");
	} else if (strcmp(line, "log") == 0) {
		mtu3_dump_loader_log(u, true);
	} else if (strcmp(line, "stat") == 0) {
		mtu3_out_printf("spd=%u cfg=%u dtr=%u rst=%u setup=%u tx=%u rx=%u hits=%u csr0=%#x csr3=%#x cnt=%u loglen=%u\r\n",
		    SSUSB_DEV_SPEED(mtu3_rd(u->mac, U3D_DEVICE_CONF)),
		    (unsigned)u->configured, (unsigned)u->dtr,
		    u->reset_cnt, u->setup_cnt, u->tx_bytes, u->rx_bytes,
		    u->rx_rdy_hits, u->last_rx_csr0, u->last_rx_csr3, u->last_rx_cnt,
		    loader_log_len);
	} else if (strcmp(line, "mali") == 0) {
		mtu3_cmd_mali(false);
	} else if (strcmp(line, "mali on") == 0) {
		mtu3_cmd_mali(true);
	} else if (strncmp(line, "peek ", 5) == 0) {
		uint64_t pa = 0;

		if (mtu3_parse_hex(line + 5, &pa) && (pa & 3u) == 0) {
			vm_offset_t va = ml_io_map((vm_offset_t)pa, 0x10);

			if (va != 0) {
				mtu3_out_printf("[%#llx] = %#x\r\n",
				    (unsigned long long)pa, *(volatile uint32_t *)va);
			} else {
				mtu3_out_str("map failed\r\n");
			}
		} else {
			mtu3_out_str("usage: peek <4B-aligned hex PA>\r\n");
		}
	} else if (strncmp(line, "poke ", 5) == 0) {
		char *sp = strchr(line + 5, ' ');
		uint64_t pa = 0, val = 0;

		if (sp != NULL && mtu3_parse_hex(line + 5, &pa) && mtu3_parse_hex(sp + 1, &val) && (pa & 3u) == 0) {
			vm_offset_t va = ml_io_map((vm_offset_t)pa, 0x10);

			if (va != 0) {
				*(volatile uint32_t *)va = (uint32_t)val;
				__asm__ volatile("dsb sy" ::: "memory");
				mtu3_out_printf("[%#llx] <= %#x (rb=%#x)\r\n",
				    (unsigned long long)pa, (uint32_t)val, *(volatile uint32_t *)va);
			} else {
				mtu3_out_str("map failed\r\n");
			}
		} else {
			mtu3_out_str("usage: poke <4B-aligned hex PA> <hex val>\r\n");
		}
	} else if (strcmp(line, "reboot") == 0) {
		mtu3_out_str("rebooting...\r\n");
		delay_for_interval(100, NSEC_PER_MSEC);
		psci_system_reset();
	} else if (strncmp(line, "mali_upload ", 12) == 0) {
		mtu3_cmd_mali_upload(u, line + 12);
	} else if (strcmp(line, "mali_reload") == 0) {
		mtu3_cmd_mali_reload(u);
	} else if (strcmp(line, "mali_clear") == 0) {
		mtu3_cmd_mali_clear(u);
	} else if (strcmp(line, "mali_slot") == 0) {
		char cur = g_mali_hot_slot ? g_mali_hot_slot : mtu3_read_active_slot_disk(vfs_context_kernel());
		mtu3_out_printf("active=%c last=%c size=%u fnv=%08x\r\n",
		    cur, g_mali_ul_last_slot ? g_mali_ul_last_slot : '-',
		    g_mali_ul_last_size, g_mali_ul_last_fnv);
	} else if (mali_usb_exec(line)) {
		/* handled by mali_mt6899.h */
	} else {
		mtu3_out_printf("unknown: %s (try help)\r\n", line);
	}
	mtu3_out_str("klee> ");
}

static void
mtu3_poll_once(struct mtu3_state *u)
{
	uint32_t com = mtu3_rd(u->mac, U3D_COMMON_USB_INTR);
	uint32_t episr = mtu3_rd(u->mac, U3D_EPISR);
	uint32_t csr0;

	if (episr != 0) {
		mtu3_wr(u->mac, U3D_EPISR, episr); /* W1C */
		if (episr & SETUPENDISR) {
			u->ep0_state = EP0_ST_SETUP;
			u->ep0_in_active = false;
			u->ep0_out_active = false;
		}
	}
	if (com != 0) {
		mtu3_wr(u->mac, U3D_COMMON_USB_INTR, com); /* W1C */
		if (com & RESET_INTR) {
			u->reset_cnt++;
			u->configured = false;
			u->dtr = false;
			u->host_synced = false;
			u->ep0_state = EP0_ST_SETUP;
			u->ep0_in_active = false;
			u->ep0_out_active = false;
			mtu3_wr(u->mac, U3D_DEVICE_CONF,
			    (mtu3_rd(u->mac, U3D_DEVICE_CONF) & ~DEV_ADDR_MSK));
			mtu3_wr(u->mac, U3D_EP0CSR, 64u);
		}
	}

	csr0 = mtu3_rd(u->mac, U3D_EP0CSR);
	if (csr0 & EP0_SENTSTALL) {
		mtu3_wr(u->mac, U3D_EP0CSR, (csr0 & EP0_W1C_BITS) | EP0_SENTSTALL);
		u->ep0_state = EP0_ST_SETUP;
		u->ep0_in_active = false;
		u->ep0_out_active = false;
	}
	if (csr0 & EP0_SETUPPKTRDY) {
		uint32_t cnt = mtu3_rd(u->mac, U3D_RXCOUNT0);

		if (cnt == 8u) {
			uint8_t s[8];

			mtu3_fifo_rd(u->mac, 0, s, 8);
			mtu3_handle_setup(u, s);
		} else {
			mtu3_ep0_stall(u, true);
		}
	} else if (u->ep0_state == EP0_ST_TX_END && !(csr0 & EP0_TXPKTRDY)) {
		mtu3_wr(u->mac, U3D_EP0CSR, (csr0 & EP0_W1C_BITS) | EP0_DATAEND);
		u->ep0_state = EP0_ST_SETUP;
		u->ep0_in_active = false;
	} else if (u->ep0_state == EP0_ST_TX && u->ep0_in_active && !(csr0 & EP0_TXPKTRDY)) {
		mtu3_ep0_send_next(u);
	} else if (u->ep0_out_active && (csr0 & EP0_RXPKTRDY)) {
		uint32_t cnt = mtu3_rd(u->mac, U3D_RXCOUNT0);
		uint32_t c;

		if (cnt > (uint32_t)(u->ep0_out_len - u->ep0_out_pos)) {
			cnt = (uint32_t)(u->ep0_out_len - u->ep0_out_pos);
		}
		if (cnt > 0) {
			mtu3_fifo_rd(u->mac, 0, u->ep0_buf + u->ep0_out_pos, cnt);
			u->ep0_out_pos = (uint16_t)(u->ep0_out_pos + cnt);
		}
		c = (mtu3_rd(u->mac, U3D_EP0CSR) & EP0_W1C_BITS) | EP0_RXPKTRDY;
		if (u->ep0_out_pos >= u->ep0_out_len) {
			c |= EP0_DATAEND;
			if (u->ep0_out_req == 0x20 && u->ep0_out_len >= 7) {
				memcpy(u->line_coding, u->ep0_buf, 7);
			}
			u->ep0_out_active = false;
		}
		mtu3_wr(u->mac, U3D_EP0CSR, c);
	}

	if (!u->configured) {
		return;
	}

	/* EP1 OUT: commands from host */
	uint32_t rxcsr = mtu3_rd(u->mac, U3D_RXCSR0(1));
	if (rxcsr != u->last_rx_csr0) {
		u->last_rx_csr0 = rxcsr;
	}
	if ((rxcsr & RX_RXPKTRDY) || !(rxcsr & (1u << 17))) {
		uint32_t rxcsr3 = mtu3_rd(u->mac, U3D_RXCSR3(1));
		uint32_t cnt = rxcsr3 & 0xfffu;

		if (cnt == 0) {
			cnt = (rxcsr3 >> 16) & 0xfffu;
		}
		u->rx_rdy_hits++;
		u->last_rx_csr3 = rxcsr3;
		u->last_rx_cnt = cnt;
		if (cnt > 0 && cnt <= u->bulk_maxp) {
			uint8_t buf[512];

			mtu3_fifo_rd(u->mac, 1, buf, cnt);
			u->rx_bytes += cnt;
			for (uint32_t i = 0; i < cnt; i++) {
				char ch = (char)buf[i];

				if (ch == '\r' || ch == '\n') {
					mtu3_out_str("\r\n");
					u->cmd_buf[u->cmd_len] = '\0';
					u->cmd_len = 0;
					mtu3_exec_cmd(u, u->cmd_buf);
				} else if (ch == 0x7f || ch == '\b') {
					if (u->cmd_len > 0) {
						u->cmd_len--;
						mtu3_out_str("\b \b");
					}
				} else if (u->cmd_len + 1u < sizeof(u->cmd_buf) && ch >= 0x20 && ch < 0x7f) {
					u->cmd_buf[u->cmd_len++] = ch;
					mtu3_out_put(&ch, 1);
				}
			}
		}
		mtu3_wr(u->mac, U3D_RXCSR0(1), (rxcsr & RX_W1C_BITS) | RX_RXPKTRDY);
	}

	/* On fresh DTR connect, send banner and start near tail (use 'log' cmd for full history) */
	if (u->dtr && !u->host_synced) {
		uint32_t llen = loader_log_len;

		u->host_synced = true;
		if (llen > MTU3_LOADER_HEAD) {
			u->head_pos = MTU3_LOADER_HEAD;
			u->ring_seen_wrap = loader_log_wrapped;
			u->ring_pos = loader_log_ring_at % MTU3_LOADER_RING;
			if (u->ring_pos > 16384u) {
				u->ring_pos -= 16384u;
			} else if (loader_log_wrapped) {
				u->ring_pos = (u->ring_pos + MTU3_LOADER_RING - 16384u) % MTU3_LOADER_RING;
			} else {
				u->ring_pos = 0;
			}
		} else {
			u->head_pos = (llen > 16384u) ? (llen - 16384u) : 0u;
			u->ring_pos = 0;
			u->ring_seen_wrap = false;
		}
		mtu3_out_str("\r\n=== klee HakiOS USB console live ===\r\n");
		mtu3_out_printf("usb: ep1_out csr0=%#x csr1=%#x csr2=%#x csr3=%#x hits=%u last0=%#x last3=%#x cnt=%u rx=%u tx=%u rst=%u setup=%u\r\n",
		    mtu3_rd(u->mac, U3D_RXCSR0(1)), mtu3_rd(u->mac, U3D_RXCSR1(1)),
		    mtu3_rd(u->mac, U3D_RXCSR2(1)), mtu3_rd(u->mac, U3D_RXCSR3(1)),
		    u->rx_rdy_hits, u->last_rx_csr0, u->last_rx_csr3, u->last_rx_cnt,
		    u->rx_bytes, u->tx_bytes, u->reset_cnt, u->setup_cnt);
		if (g_mali_log_len > 0) {
			mtu3_out_str("--- MALI LOG ---\r\n");
			mtu3_out_put(g_mali_log, g_mali_log_len);
			mtu3_out_str("--- END MALI ---\r\n");
		}
		mtu3_out_str("klee> ");
	} else if (u->dtr) {
		mtu3_dump_loader_log(u, false);
	}

	/* EP1 IN: drain TX ring to host */
	if (u->out_head != u->out_tail) {
		uint32_t txcsr = mtu3_rd(u->mac, U3D_TXCSR0(1));

		if (!(txcsr & TX_TXPKTRDY)) {
			uint8_t pkt[512];
			uint32_t n = 0;
			uint32_t maxp = (u->bulk_maxp > 0 && u->bulk_maxp <= 512u) ? u->bulk_maxp : 512u;

			while (u->out_head != u->out_tail && n < maxp) {
				pkt[n++] = (uint8_t)u->out_ring[u->out_tail];
				u->out_tail = (u->out_tail + 1u) % (uint32_t)sizeof(u->out_ring);
			}
			if (n > 0) {
				mtu3_fifo_wr(u->mac, 1, pkt, n);
				mtu3_wr(u->mac, U3D_TXCSR0(1), (txcsr & TX_W1C_BITS) | TX_TXPKTRDY);
				u->tx_bytes += n;
			}
		}
	}
}

static void
mtu3_usb_thread(void *arg, wait_result_t wr)
{
	struct mtu3_state *u = &g_mtu3;

	(void)arg;
	(void)wr;
	thread_set_thread_name(current_thread(), "mtu3-usb-log");
	for (;;) {
		mtu3_poll_once(u);
		if (u->configured && u->out_head != u->out_tail) {
			delay_for_interval(200, NSEC_PER_USEC);
		} else {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
}

static void
darwin_mtu3_usb_init(void)
{
	uint32_t ask = 0, hold_s = 0;
	uint32_t hwid, pwc0, pwc1, pwc2, sts1, sts2, epinfo, txf, rxf;
	struct mtu3_state *u = &g_mtu3;
	vm_offset_t u2phy;
	thread_t th = THREAD_NULL;
	uint32_t i;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("usb_log", &ask, sizeof(ask)) || ask == 0) {
		return;
	}
	(void)PE_parse_boot_argn("usb_hold", &hold_s, sizeof(hold_s));

	u->mac = ml_io_map((vm_offset_t)MTU3_MAC_PHYS, MTU3_MAC_SIZE);
	u->ippc = ml_io_map((vm_offset_t)MTU3_IPPC_PHYS, MTU3_IPPC_SIZE);
	u2phy = ml_io_map((vm_offset_t)MTU3_U2PHY_PHYS, MTU3_U2PHY_SIZE);
	if (u->mac == 0 || u->ippc == 0) {
		darwin_say("usb: mt6899: failed to map MTU3\n");
		return;
	}
	hwid = mtu3_rd(u->ippc, IPPC_HW_ID);
	pwc0 = mtu3_rd(u->ippc, IPPC_PW_CTRL0);
	pwc1 = mtu3_rd(u->ippc, IPPC_PW_CTRL1);
	pwc2 = mtu3_rd(u->ippc, IPPC_PW_CTRL2);
	sts1 = mtu3_rd(u->ippc, IPPC_PW_STS1);
	sts2 = mtu3_rd(u->ippc, IPPC_PW_STS2);
	darwin_say("usb: mt6899: pre HW_ID=%#x PWC=%#x,%#x,%#x STS=%#x,%#x U2C=%#x U3C=%#x\n",
	    hwid, pwc0, pwc1, pwc2, sts1, sts2,
	    mtu3_rd(u->ippc, IPPC_U2_CTRL_0P), mtu3_rd(u->ippc, IPPC_U3_CTRL_0P));
	if (hwid == 0 || hwid == 0xffffffffu) {
		darwin_say("usb: mt6899: MTU3 not clocked/powered!\n");
		if (hold_s > 0 && hold_s <= 30) {
			delay_for_interval(hold_s * 1000u, NSEC_PER_MSEC);
		}
		return;
	}

	/* Step 1: Init & power on USB2 T-PHY FIRST (matches mtu3_plat.c: ssusb_rscs_init) */
	if (u2phy != 0) {
		uint32_t dtm0_pre = mtu3_rd(u2phy, U3P_U2PHYDTM0);
		uint32_t dtm1_pre = mtu3_rd(u2phy, U3P_U2PHYDTM1);
		uint32_t acr6_pre = mtu3_rd(u2phy, U3P_USBPHYACR6);

		mtu3_wr(u2phy, U3P_U2PHYDTM0, dtm0_pre & ~P2C_DTM0_CLR_MSK);
		mtu3_wr(u2phy, U3P_U2PHYDTM1, dtm1_pre & ~P2C_RG_UART_EN);
		mtu3_wr(u2phy, U3P_USBPHYACR0, mtu3_rd(u2phy, U3P_USBPHYACR0) | PA0_RG_USB20_INTR_EN);
		mtu3_wr(u2phy, U3P_USBPHYACR5, mtu3_rd(u2phy, U3P_USBPHYACR5) & ~PA5_RG_U2_HS_100U_U3_EN);
		mtu3_wr(u2phy, U3P_U2PHYACR4, mtu3_rd(u2phy, U3P_U2PHYACR4) & ~P2C_U2_GPIO_CTR_MSK);
		mtu3_wr(u2phy, U3P_USBPHYACR6, (acr6_pre & ~PA6_RG_U2_BC11_SW_EN) | PA6_RG_U2_OTG_VBUSCMP);
		mtu3_wr(u2phy, U3P_U2PHYDTM1,
		    (mtu3_rd(u2phy, U3P_U2PHYDTM1) & ~P2C_RG_SESSEND) |
		    P2C_RG_VBUSVALID | P2C_RG_AVALID | P2C_FORCE_IDDIG | P2C_RG_IDDIG);
		darwin_say("usb: mt6899: u2phy dtm0=%#x->%#x dtm1=%#x->%#x acr6=%#x->%#x\n",
		    dtm0_pre, mtu3_rd(u2phy, U3P_U2PHYDTM0),
		    dtm1_pre, mtu3_rd(u2phy, U3P_U2PHYDTM1),
		    acr6_pre, mtu3_rd(u2phy, U3P_USBPHYACR6));
	}

	/* Step 2: IPPC full software reset (releases SSUSB_IP_SW_RST if LK left it set!) */
	mtu3_wr(u->ippc, IPPC_PW_CTRL0, pwc0 | 1u);
	delay_for_interval(100, NSEC_PER_USEC);
	mtu3_wr(u->ippc, IPPC_PW_CTRL0, pwc0 & ~1u);
	delay_for_interval(100, NSEC_PER_USEC);

	/* Step 3: Enable device domain, keep host off, disable U3, enable U2 */
	mtu3_wr(u->ippc, IPPC_PW_CTRL1, mtu3_rd(u->ippc, IPPC_PW_CTRL1) | 1u); /* HOST_PDN */
	mtu3_wr(u->ippc, IPPC_PW_CTRL2, mtu3_rd(u->ippc, IPPC_PW_CTRL2) & ~SSUSB_IP_DEV_PDN);
	mtu3_wr(u->ippc, IPPC_U3_CTRL_0P,
	    mtu3_rd(u->ippc, IPPC_U3_CTRL_0P) | SSUSB_U3_PORT_PDN | SSUSB_U3_PORT_DIS);
	mtu3_wr(u->ippc, IPPC_U2_CTRL_0P,
	    mtu3_rd(u->ippc, IPPC_U2_CTRL_0P) &
	    ~(SSUSB_U2_PORT_PDN | SSUSB_U2_PORT_DIS | SSUSB_U2_PORT_HOST |
	      SSUSB_U2_PORT_OTG_SEL | (1u << 9))); /* clear VBUSVALID host bit too */

	/* Step 4: Soft-reset device MAC */
	mtu3_wr(u->ippc, IPPC_DEV_RST_CTRL, SSUSB_DEV_SW_RST);
	delay_for_interval(100, NSEC_PER_USEC);
	mtu3_wr(u->ippc, IPPC_DEV_RST_CTRL, 0);

	/* Step 5: Wait for SYSPLL + REF + SYS125 + U2_MAC_SYS clocks */
	for (i = 0; i < 50; i++) {
		sts1 = mtu3_rd(u->ippc, IPPC_PW_STS1);
		sts2 = mtu3_rd(u->ippc, IPPC_PW_STS2);
		if ((sts1 & ((1u << 10) | (1u << 8) | SSUSB_SYSPLL_STABLE)) ==
		    ((1u << 10) | (1u << 8) | SSUSB_SYSPLL_STABLE) &&
		    (sts2 & SSUSB_U2_MAC_SYS_RST_B)) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}

	epinfo = mtu3_rd(u->mac, U3D_CAP_EPINFO);
	txf = mtu3_rd(u->mac, U3D_CAP_EPNTXFFSZ);
	rxf = mtu3_rd(u->mac, U3D_CAP_EPNRXFFSZ);
	u->separate_fifo = (txf != 0 && rxf != 0);
	darwin_say("usb: mt6899: post(%ums) STS=%#x,%#x PWC=%#x,%#x,%#x EPINFO=%#x TXF=%#x RXF=%#x\n",
	    i, sts1, sts2,
	    mtu3_rd(u->ippc, IPPC_PW_CTRL0),
	    mtu3_rd(u->ippc, IPPC_PW_CTRL1),
	    mtu3_rd(u->ippc, IPPC_PW_CTRL2),
	    epinfo, txf, rxf);

	/* Default 115200 8N1 */
	u->line_coding[0] = 0x00; u->line_coding[1] = 0xc2;
	u->line_coding[2] = 0x01; u->line_coding[3] = 0x00;
	u->line_coding[4] = 0; u->line_coding[5] = 0; u->line_coding[6] = 8;

	/* Disable IRQs, clear chirp delay, force USB2 device mode + VBUS valid */
	mtu3_wr(u->mac, U3D_POWER_MANAGEMENT, 0);
	mtu3_wr(u->mac, U3D_LV1IECR, 0xffffffffu);
	mtu3_wr(u->mac, U3D_EPIECR, 0xffffffffu);
	mtu3_wr(u->mac, U3D_COMMON_USB_INTR_EN, 0);
	mtu3_wr(u->mac, U3D_DEV_LINK_INTR_EN, 0);
	mtu3_wr(u->mac, U3D_USB3_CONFIG, 0);
	mtu3_wr(u->mac, U3D_LINK_RESET_INFO, mtu3_rd(u->mac, U3D_LINK_RESET_INFO) & ~WTCHRP_MSK);
	mtu3_wr(u->mac, U3D_DEVICE_CONF, 0);
	mtu3_wr(u->mac, U3D_MISC_CTRL, VBUS_ON | VBUS_FRC_EN);
	mtu3_wr(u->mac, U3D_EP0CSR, 64u);
	mtu3_wr(u->mac, U3D_EPISR, 0xffffffffu);
	mtu3_wr(u->mac, U3D_COMMON_USB_INTR, 0xffffffffu);
	mtu3_wr(u->mac, U3D_COMMON_USB_INTR_EN, RESET_INTR | DISCONN_INTR | SUSPEND_INTR);
	mtu3_wr(u->mac, U3D_EPIECR, 0xffffffffu);

	/* Start polling thread BEFORE pulling up D+ so we never miss the first SETUP! */
	if (kernel_thread_start(mtu3_usb_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		darwin_say("usb: mt6899: failed to start polling thread\n");
	}

	/* Connect D+ pull-up in High-Speed mode */
	delay_for_interval(20, NSEC_PER_MSEC);
	mtu3_wr(u->mac, U3D_POWER_MANAGEMENT, HS_ENABLE | SOFT_CONN);

	darwin_say("usb: mt6899: CDC-ACM started (OTG=%#x U2C=%#x sep=%u)\n",
	    mtu3_rd(u->ippc, IPPC_OTG_STS), mtu3_rd(u->ippc, IPPC_U2_CTRL_0P),
	    (unsigned)u->separate_fifo);
}

#endif /* _DARWIN_MTU3_USB_H */
