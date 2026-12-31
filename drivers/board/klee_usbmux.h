/*
 * Hardware-agnostic iOS usbmux protocol (from hackios-lynx-27.2/drivers/board/lynx_usbmux.c),
 * adapted for MT6899 (klee) on top of mtu3_usb.h's bulk endpoints (05ac:12a8).
 *
 *   Port 1: live loader/console log (printf, IOLog, /dev/console)
 *   Port 2/3/4: sync + reboot via PSCI
 *   Port 5: kernel message buffer (dmesg)
 *   Other ports: forwarded to 127.0.0.1:<port> (lockdownd 62078, SSH, services)
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _DARWIN_KLEE_USBMUX_H
#define _DARWIN_KLEE_USBMUX_H

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <netinet/in.h>
#include <sys/filio.h>
#include <sys/kpi_socket.h>
#include <sys/socket.h>
#include <sys/systm.h>

extern void darwin_ufs_data_probe_submit(const uint8_t *data, uint32_t len);
extern bool darwin_ufs_data32_feed(const uint8_t *data, uint32_t len);
extern void klee_usbmux_iokit(int connected);
extern int klee_usbmux_iokit_published(void);
extern void darwin_tl(const char *fmt, ...) __printflike(1, 2);
extern void psci_system_reset(void);
extern char loader_log[];
extern uint32_t loader_log_len;
extern uint32_t loader_log_ring_at;
extern bool loader_log_wrapped;

#define LMUX_LOADER_HEAD        (256u * 1024u)
#define LMUX_LOADER_RING        (1024u * 1024u)

static bool klee_usb_send(const void *header, uint32_t header_len, const void *data, uint32_t data_len, bool wait);

#define LMUX_PROTO_VERSION      0
#define LMUX_PROTO_TCP          6
#define LMUX_TH_FIN             0x01
#define LMUX_TH_SYN             0x02
#define LMUX_TH_RST             0x04
#define LMUX_TH_ACK             0x10
#define LMUX_HDR                8
#define LMUX_TCP_HDR            20
#define LMUX_MAX_PACKET         16384
#define LMUX_MAX_DATA           (LMUX_MAX_PACKET - LMUX_HDR - LMUX_TCP_HDR)
#define LMUX_WINDOW             (256 * 1024)
#define LMUX_CONNS              16
#define LMUX_RX_MAX             (256 * 1024)

struct lmux_conn {
	bool used, open, klog;
	uint32_t sending;
	uint16_t host_port, phone_port;
	uint32_t tx_seq, rx_next;
	socket_t so;
};

static struct lmux_conn lmux_conns[LMUX_CONNS];
static lck_grp_t *lmux_grp;
static lck_mtx_t *lmux_lock;
static uint8_t *lmux_rx;
static uint32_t lmux_rx_len;
static uint32_t lmux_said;

static inline void lmux_put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline void lmux_put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static inline uint32_t lmux_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint16_t lmux_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static size_t
lmux_loader_log_copy(uint64_t *cursor, char *out, size_t max)
{
	uint64_t pos = *cursor;
	size_t n = 0;

	if (pos < LMUX_LOADER_HEAD) {
		uint32_t avail = loader_log_len;
		if (avail > LMUX_LOADER_HEAD) avail = LMUX_LOADER_HEAD;
		if (pos < avail) {
			size_t cp = avail - (size_t)pos;
			if (cp > max) cp = max;
			memcpy(out, loader_log + pos, cp);
			pos += cp;
			n += cp;
		}
		if (n == max || pos < avail) { *cursor = pos; return n; }
		pos = LMUX_LOADER_HEAD;
	}
	uint32_t rpos = (uint32_t)(pos - LMUX_LOADER_HEAD);
	uint32_t rat = loader_log_ring_at;
	if (rpos < rat && n < max) {
		size_t cp = rat - rpos;
		if (cp > max - n) cp = max - n;
		memcpy(out + n, loader_log + LMUX_LOADER_HEAD + rpos, cp);
		n += cp;
		rpos += (uint32_t)cp;
	} else if (rpos > rat && n < max) {
		size_t cp = LMUX_LOADER_RING - rpos;
		if (cp > max - n) cp = max - n;
		memcpy(out + n, loader_log + LMUX_LOADER_HEAD + rpos, cp);
		n += cp;
		rpos = (rpos + (uint32_t)cp) % LMUX_LOADER_RING;
	}
	*cursor = LMUX_LOADER_HEAD + rpos;
	return n;
}

static bool
lmux_send_tcp(struct lmux_conn *c, uint8_t flags, uint32_t seq, uint32_t ack, const void *data, uint32_t len, bool wait)
{
	uint8_t p[LMUX_HDR + LMUX_TCP_HDR];
	if (len > LMUX_MAX_DATA) return false;
	bzero(p, sizeof(p));
	lmux_put32(p, LMUX_PROTO_TCP);
	lmux_put32(p + 4, LMUX_HDR + LMUX_TCP_HDR + len);
	lmux_put16(p + LMUX_HDR, c->phone_port);
	lmux_put16(p + LMUX_HDR + 2, c->host_port);
	lmux_put32(p + LMUX_HDR + 4, seq);
	lmux_put32(p + LMUX_HDR + 8, ack);
	p[LMUX_HDR + 12] = (LMUX_TCP_HDR / 4) << 4;
	p[LMUX_HDR + 13] = flags;
	lmux_put16(p + LMUX_HDR + 14, LMUX_WINDOW >> 8);
	return klee_usb_send(p, sizeof(p), data, len, wait);
}

static void
lmux_conn_free(struct lmux_conn *c)
{
	c->used = false;
	c->open = false;
	c->so = NULL;
}

static void
lmux_conn_thread(void *parameter, __unused wait_result_t result)
{
	struct lmux_conn *c = parameter;
	static uint8_t bufs[LMUX_CONNS][LMUX_MAX_DATA];
	uint8_t *buf = bufs[c - lmux_conns];
	socket_t so = c->so;
	size_t got = 0;
	errno_t rerr = 0;

	for (;;) {
		struct iovec iov = { .iov_base = buf, .iov_len = LMUX_MAX_DATA };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		uint32_t seq;
		got = 0;
		rerr = sock_receive(so, &msg, 0, &got);
		if (rerr != 0 || got == 0) {
			int avail = -1;
			errno_t ierr = sock_ioctl(so, FIONREAD, &avail);
			darwin_tl("klee usbmux: port %u<-%u recv end err=%d got=%zu fionread=%d(ierr=%d)\n",
			    c->phone_port, c->host_port, rerr, got, avail, ierr);
			break;
		}
		darwin_tl("klee usbmux: port %u<-%u recv got=%zu\n", c->phone_port, c->host_port, got);
		lck_mtx_lock(lmux_lock);
		if (!c->open) { lck_mtx_unlock(lmux_lock); break; }
		seq = c->tx_seq;
		uint32_t ack = c->rx_next;
		c->tx_seq += (uint32_t)got;
		lck_mtx_unlock(lmux_lock);
		if (!lmux_send_tcp(c, LMUX_TH_ACK, seq, ack, buf, (uint32_t)got, true)) {
			darwin_tl("klee usbmux: port %u<-%u usb_send failed\n", c->phone_port, c->host_port);
			break;
		}
	}
	lck_mtx_lock(lmux_lock);
	if (c->open) {
		uint32_t fin_seq = c->tx_seq, fin_ack = c->rx_next;
		uint8_t fin_flags = (rerr == 0 && got == 0) ? (LMUX_TH_FIN | LMUX_TH_ACK) : LMUX_TH_RST;
		if (fin_flags & LMUX_TH_FIN) c->tx_seq++;
		lck_mtx_unlock(lmux_lock);
		lmux_send_tcp(c, fin_flags, fin_seq, fin_ack, NULL, 0, false);
		lck_mtx_lock(lmux_lock);
	}
	c->open = false;
	while (c->sending) {
		lck_mtx_unlock(lmux_lock);
		delay_for_interval(1, NSEC_PER_MSEC);
		lck_mtx_lock(lmux_lock);
	}
	lck_mtx_unlock(lmux_lock);
	sock_close(so);
	lck_mtx_lock(lmux_lock);
	lmux_conn_free(c);
	lck_mtx_unlock(lmux_lock);
}

static void
lmux_klog_thread(void *parameter, __unused wait_result_t result)
{
	struct lmux_conn *c = parameter;
	static char chunk[LMUX_MAX_DATA];
	uint64_t cursor = 0;

	while (c->open) {
		size_t n = lmux_loader_log_copy(&cursor, chunk, sizeof(chunk));
		if (n == 0) {
			delay_for_interval(100, NSEC_PER_MSEC);
			continue;
		}
		lck_mtx_lock(lmux_lock);
		uint32_t seq = c->tx_seq;
		c->tx_seq += (uint32_t)n;
		lck_mtx_unlock(lmux_lock);
		if (!lmux_send_tcp(c, LMUX_TH_ACK, seq, c->rx_next, chunk, (uint32_t)n, true)) break;
	}
	lck_mtx_lock(lmux_lock);
	if (c->open) lmux_send_tcp(c, LMUX_TH_RST, c->tx_seq, c->rx_next, NULL, 0, false);
	lmux_conn_free(c);
	lck_mtx_unlock(lmux_lock);
}

static void
lmux_reboot_now(void)
{
	printf("klee usbmux: host asked for reboot\n");
	delay_for_interval(300, NSEC_PER_MSEC);
	psci_system_reset();
}

static struct lmux_conn *
lmux_find(uint16_t host_port, uint16_t phone_port)
{
	for (unsigned i = 0; i < LMUX_CONNS; i++) {
		if (lmux_conns[i].used && lmux_conns[i].host_port == host_port && lmux_conns[i].phone_port == phone_port) {
			return &lmux_conns[i];
		}
	}
	return NULL;
}

static void
lmux_tcp_syn(uint16_t host_port, uint16_t phone_port, uint32_t seq)
{
	struct sockaddr_in to = { .sin_len = sizeof(to), .sin_family = AF_INET, .sin_port = htons(phone_port) };
	struct lmux_conn *c = NULL, refused = { .host_port = host_port, .phone_port = phone_port };
	socket_t so = NULL;
	thread_t thread;

	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (phone_port == 2 || phone_port == 3 || phone_port == 4) {
		lmux_reboot_now();
		lmux_send_tcp(&refused, LMUX_TH_RST, 0, seq + 1, NULL, 0, false);
		return;
	}
	if (phone_port == 1) {
		lck_mtx_lock(lmux_lock);
		for (unsigned i = 0; i < LMUX_CONNS && !c; i++) {
			if (!lmux_conns[i].used) {
				c = &lmux_conns[i];
				bzero(c, sizeof(*c));
				c->used = c->open = c->klog = true;
				c->host_port = host_port;
				c->phone_port = phone_port;
				c->rx_next = seq + 1;
				c->tx_seq = 1;
			}
		}
		lck_mtx_unlock(lmux_lock);
		if (!c) { lmux_send_tcp(&refused, LMUX_TH_RST, 0, seq + 1, NULL, 0, false); return; }
		lmux_send_tcp(c, LMUX_TH_SYN | LMUX_TH_ACK, 0, seq + 1, NULL, 0, false);
		if (kernel_thread_start(lmux_klog_thread, c, &thread) == KERN_SUCCESS) thread_deallocate(thread);
		return;
	}
	lck_mtx_lock(lmux_lock);
	for (unsigned i = 0; i < LMUX_CONNS && !c; i++) {
		if (!lmux_conns[i].used) {
			c = &lmux_conns[i];
			bzero(c, sizeof(*c));
			c->used = true;
			c->host_port = host_port;
			c->phone_port = phone_port;
		}
	}
	lck_mtx_unlock(lmux_lock);
	if (!c) { lmux_send_tcp(&refused, LMUX_TH_RST, 0, seq + 1, NULL, 0, false); return; }
	errno_t err = sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &so);
	if (!err) err = sock_connect(so, (struct sockaddr *)&to, 0);
	darwin_tl("klee usbmux: syn %u->%u err=%d\n", host_port, phone_port, err);
	if (err) {
		if (so) sock_close(so);
		lmux_send_tcp(&refused, LMUX_TH_RST, 0, seq + 1, NULL, 0, false);
		lck_mtx_lock(lmux_lock);
		lmux_conn_free(c);
		lck_mtx_unlock(lmux_lock);
		return;
	}
	lck_mtx_lock(lmux_lock);
	c->so = so; c->open = true; c->rx_next = seq + 1; c->tx_seq = 1;
	lck_mtx_unlock(lmux_lock);
	lmux_send_tcp(c, LMUX_TH_SYN | LMUX_TH_ACK, 0, seq + 1, NULL, 0, false);
	if (kernel_thread_start(lmux_conn_thread, c, &thread) == KERN_SUCCESS) thread_deallocate(thread);
	else sock_shutdown(so, SHUT_RDWR);
}

static void
lmux_tcp_input(const uint8_t *t, uint32_t len)
{
	if (len < LMUX_TCP_HDR) return;
	uint16_t host_port = lmux_get16(t), phone_port = lmux_get16(t + 2);
	uint32_t seq = lmux_get32(t + 4), off = (t[12] >> 4) * 4;
	uint8_t flags = t[13];
	if (off < LMUX_TCP_HDR || off > len) return;
	if (flags & LMUX_TH_SYN) { lmux_tcp_syn(host_port, phone_port, seq); return; }
	lck_mtx_lock(lmux_lock);
	struct lmux_conn *c = lmux_find(host_port, phone_port);
	if (!c || !c->open) { lck_mtx_unlock(lmux_lock); return; }
	if (flags & LMUX_TH_RST) {
		if (c->so && !c->klog) {
			int avail = -1;
			errno_t ierr = sock_ioctl(c->so, FIONREAD, &avail);
			darwin_tl("klee usbmux: port %u->%u close flags=%#x fionread=%d(ierr=%d)\n",
			    host_port, phone_port, flags, avail, ierr);
		}
		c->open = false;
		if (c->so) sock_shutdown(c->so, SHUT_RDWR);
		lck_mtx_unlock(lmux_lock);
		return;
	}
	lck_mtx_unlock(lmux_lock);
	if (len > off && c->klog) {
		/* Optional one-shot data probe manifest. Ordinary log input stays ignored. */
		if (!darwin_ufs_data32_feed(t + off, len - off)) darwin_ufs_data_probe_submit(t + off, len - off);
		lck_mtx_lock(lmux_lock);
		uint32_t ack_seq = c->tx_seq;
		c->rx_next = seq + (len - off);
		uint32_t ack_val = c->rx_next;
		lck_mtx_unlock(lmux_lock);
		lmux_send_tcp(c, LMUX_TH_ACK, ack_seq, ack_val, NULL, 0, false);
	} else if (len > off) {
		struct iovec iov = { .iov_base = (void *)(uintptr_t)(t + off), .iov_len = len - off };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t sent = 0;
		lck_mtx_lock(lmux_lock);
		if (!c->open) { lck_mtx_unlock(lmux_lock); return; }
		c->sending++;
		lck_mtx_unlock(lmux_lock);
		errno_t err = sock_send(c->so, &msg, 0, &sent);
		darwin_tl("klee usbmux: port %u->%u send len=%u flags=%#x err=%d sent=%zu b0=%02x%02x%02x%02x\n",
		    host_port, phone_port, len - off, flags, err, sent,
		    t[off], (len - off > 1) ? t[off + 1] : 0, (len - off > 2) ? t[off + 2] : 0, (len - off > 3) ? t[off + 3] : 0);
		lck_mtx_lock(lmux_lock);
		c->sending--;
		if (err != 0) {
			if (c->open) { c->open = false; sock_shutdown(c->so, SHUT_RDWR); }
			lck_mtx_unlock(lmux_lock);
			return;
		}
		uint32_t ack_seq = c->tx_seq;
		c->rx_next = seq + (len - off);
		uint32_t ack_val = c->rx_next;
		lck_mtx_unlock(lmux_lock);
		lmux_send_tcp(c, LMUX_TH_ACK, ack_seq, ack_val, NULL, 0, false);
	}
	if (flags & LMUX_TH_FIN) {
		lck_mtx_lock(lmux_lock);
		if (c->open) {
			if (c->so && !c->klog) {
				int avail = -1;
				errno_t ierr = sock_ioctl(c->so, FIONREAD, &avail);
				darwin_tl("klee usbmux: port %u->%u fin fionread=%d(ierr=%d)\n",
				    host_port, phone_port, avail, ierr);
				sock_shutdown(c->so, SHUT_WR);
			} else {
				c->open = false;
			}
			c->rx_next = seq + (len - off) + 1;
			uint32_t ack_seq = c->tx_seq, ack_val = c->rx_next;
			lck_mtx_unlock(lmux_lock);
			lmux_send_tcp(c, LMUX_TH_ACK, ack_seq, ack_val, NULL, 0, false);
		} else {
			lck_mtx_unlock(lmux_lock);
		}
	}
}

static void
lmux_packet(const uint8_t *p, uint32_t len)
{
	uint32_t proto = lmux_get32(p);
	if (proto == LMUX_PROTO_VERSION && len >= LMUX_HDR + 12) {
		uint8_t v[LMUX_HDR + 12];
		bzero(v, sizeof(v));
		lmux_put32(v, LMUX_PROTO_VERSION);
		lmux_put32(v + 4, sizeof(v));
		lmux_put32(v + LMUX_HDR, 1);
		(void)klee_usb_send(v, sizeof(v), NULL, 0, false);
	} else if (proto == LMUX_PROTO_TCP) {
		lmux_tcp_input(p + LMUX_HDR, len - LMUX_HDR);
	} else if (lmux_said++ < 20) {
		printf("klee usbmux: unknown proto %u len %u\n", proto, len);
	}
}

static void
klee_usbmux_input(const uint8_t *data, uint32_t len)
{
	if (!lmux_rx) return;
	if (lmux_rx_len + len > LMUX_RX_MAX) { lmux_rx_len = 0; return; }
	memcpy(lmux_rx + lmux_rx_len, data, len);
	lmux_rx_len += len;
	while (lmux_rx_len >= LMUX_HDR) {
		uint32_t plen = lmux_get32(lmux_rx + 4);
		if (plen < LMUX_HDR || plen > LMUX_RX_MAX) { lmux_rx_len = 0; return; }
		if (lmux_rx_len < plen) return;
		lmux_packet(lmux_rx, plen);
		memmove(lmux_rx, lmux_rx + plen, lmux_rx_len - plen);
		lmux_rx_len -= plen;
	}
}

static void
klee_usbmux_reset(void)
{
	lmux_rx_len = 0;
	if (!lmux_lock) return;
	lck_mtx_lock(lmux_lock);
	for (unsigned i = 0; i < LMUX_CONNS; i++) {
		if (lmux_conns[i].used && lmux_conns[i].open) {
			lmux_conns[i].open = false;
			if (lmux_conns[i].so) sock_shutdown(lmux_conns[i].so, SHUT_RDWR);
		}
	}
	lck_mtx_unlock(lmux_lock);
}

static void
klee_usbmux_init(void)
{
	if (lmux_lock != NULL) return;
	lmux_grp = lck_grp_alloc_init("klee usbmux", LCK_GRP_ATTR_NULL);
	lmux_lock = lck_mtx_alloc_init(lmux_grp, LCK_ATTR_NULL);
	lmux_rx = kalloc_data(LMUX_RX_MAX, Z_WAITOK | Z_ZERO);
}

#endif /* _DARWIN_KLEE_USBMUX_H */
