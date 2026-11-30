// Generic Ethernet bridge: a frame ring at DDR3 0x30400000 that any core can
// declare with the magic 'MSTRNET1'. Layout and protocol: docs/generic-net.md.

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../../shmem.h"
#include "../../hardware.h"
#include "../../cfg.h"
#include "generic_net.h"

extern int  ethernet_open(const char *iface, int promiscuous);
extern void ethernet_close(void);
extern void ethernet_send(const uint8_t *frame, int len);
extern int  ethernet_recv_nb(uint8_t *buf, int maxlen);
extern int  ethernet_set_mac_filter_mcast(const uint8_t *mac);
extern int  ethernet_read_iface_mac(const char *iface, uint8_t *out);
extern int  ethernet_macvlan_create(const char *parent, const char *name, const uint8_t *mac);
extern void ethernet_macvlan_delete(const char *name);
extern void ethernet_offload_off(const char *iface);
extern void ethernet_offload_on(const char *iface);
extern char is_mac_ring_eth();

#define GN_BASE      0x30400000UL
#define GN_SIZE      0x10000UL
#define GN_MAGIC     0x3154454E5254534DULL   // "MSTRNET1" in memory order
#define GN_VERSION   1

#define W_EPOCH      0
#define W_TXWR       1
#define W_TXRD       2
#define W_RXWR       3
#define W_RXRD       4
#define W_MAC        5
#define W_CFG        6
#define W_MAGIC      7
#define W_IPCFG      8
#define W_TXSLOT     0x200
#define W_RXSLOT     0xA00
#define SLOT_WORDS   0x100

#define CFG_IPREQ    (1u << 11)
#define CFG_MACOK    (1u << 15)

#define MIN_FRAME    14
#define MAX_FRAME    1536

#define DOWN_POLL_MS 100
#define RETRY_MS     1000

#define MACVLAN_NAME "gnet0"

enum { IF_NONE, IF_ETH0, IF_ETH1, IF_WLAN0, IF_TAP0, IF_MACVLAN };

static volatile uint64_t *w;
static int      purged;
static int      up;
static uint64_t up_cfg;
static uint64_t failed_cfg;
static unsigned long down_timer, retry_timer;
static uint32_t slots;
static uint32_t epoch = 0x100;
static uint32_t tx_rd, rx_wr;
static int      made_macvlan;
static const char *offload_iface;

static void link_close(void)
{
	ethernet_close();
	if (made_macvlan)
	{
		ethernet_macvlan_delete(MACVLAN_NAME);
		made_macvlan = 0;
	}
	if (offload_iface)
	{
		ethernet_offload_on(offload_iface);
		offload_iface = 0;
	}
}

static void pick_mac(uint64_t c, int iface, uint8_t *m)
{
	if (c & CFG_MACOK)
	{
		for (int i = 0; i < 6; i++) m[i] = (uint8_t)(c >> (16 + 8 * i));
		return;
	}
	uint8_t hw[6];
	if (iface == IF_WLAN0 && ethernet_read_iface_mac("wlan0", hw))
	{
		memcpy(m, hw, 6);
		return;
	}
	if (!ethernet_read_iface_mac("eth0", hw) && !ethernet_read_iface_mac("wlan0", hw))
		memset(hw, 0, sizeof hw);
	m[0] = 0x02; m[1] = 0x4D;
	memcpy(m + 2, hw + 2, 4);
}

static int dotted(const char *s, uint8_t *a)
{
	unsigned v[4];
	if (sscanf(s, "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) != 4) return 0;
	for (int i = 0; i < 4; i++)
	{
		if (v[i] > 255) return 0;
		a[i] = (uint8_t)v[i];
	}
	return 1;
}

static void write_ipcfg(void)
{
	uint8_t b[64] = { 'C', '9', 'I', 'P', 0, 1 };
	unsigned len = 32;
	const char *sl = strchr(cfg.net_ip, '/');
	int st = cfg.net_ip[0] && dotted(cfg.net_ip, b + 8)
	      && (!sl || (sscanf(sl + 1, "%u", &len) == 1 && len <= 32));
	if (st)
	{
		uint32_t m = len ? ~0u << (32 - len) : 0;
		for (int i = 0; i < 4; i++) b[12 + i] = (uint8_t)(m >> (24 - 8 * i));
	}
	else memset(b + 8, 0, 8);
	dotted(cfg.net_gw, b + 16);
	dotted(cfg.net_server, b + 20);
	snprintf((char *)b + 24, 40, "%s", cfg.net_bootfile);
	b[7] = 0x80 | (st ? 1 : 2);
	for (int i = 7; i >= 0; i--)
	{
		uint64_t v;
		memcpy(&v, b + 8 * i, 8);
		w[W_IPCFG + i] = v;
		__sync_synchronize();
	}
}

static int link_open(uint64_t c)
{
	int iface = (c >> 12) & 7;
	uint8_t m[6];
	pick_mac(c, iface, m);

	const char *name;
	int promisc = 1;
	switch (iface)
	{
	case IF_ETH0:  name = "eth0"; break;
	case IF_ETH1:  name = "eth1"; break;
	case IF_WLAN0: name = "wlan0"; break;
	case IF_TAP0:  name = "tap0"; promisc = 0; break;
	case IF_MACVLAN:
		if (!ethernet_macvlan_create("eth0", MACVLAN_NAME, m)) return 0;
		made_macvlan = 1;
		name = MACVLAN_NAME;
		promisc = 0;
		break;
	default:
		return 0;
	}

	if (iface == IF_ETH0 || iface == IF_ETH1 || iface == IF_MACVLAN)
	{
		offload_iface = (iface == IF_ETH1) ? "eth1" : "eth0";
		ethernet_offload_off(offload_iface);
	}

	if (!ethernet_open(name, promisc))
	{
		link_close();
		return 0;
	}
	if (promisc) ethernet_set_mac_filter_mcast(m);

	uint8_t scratch[2048];
	while (ethernet_recv_nb(scratch, sizeof scratch) > 0) {}

	uint8_t mb[8] = { m[0], m[1], m[2], m[3], m[4], m[5], 0, 0x80 };
	uint64_t v;
	memcpy(&v, mb, 8);
	w[W_MAC] = v;
	if (c & CFG_IPREQ) write_ipcfg();
	__sync_synchronize();

	printf("generic_net: %s up, %02x:%02x:%02x:%02x:%02x:%02x, %u slots\n",
	       name, m[0], m[1], m[2], m[3], m[4], m[5], 1u << ((c >> 8) & 7));
	fflush(stdout);
	return 1;
}

static void link_down(void)
{
	if (!up) return;
	link_close();
	up = 0;
	printf("generic_net: down\n");
	fflush(stdout);
}

void generic_net_stop(void)
{
	link_down();
}

static int cfg_valid(uint64_t c)
{
	int iface = (c >> 12) & 7;
	return (c & 0xFF) == GN_VERSION && ((c >> 8) & 7) <= 3 && iface >= IF_ETH0 && iface <= IF_MACVLAN;
}

static void resync(void)
{
	uint32_t tx_wr = (uint32_t)w[W_TXWR];
	uint32_t core_tx_rd = (uint32_t)w[W_TXRD];
	tx_rd = (tx_wr - core_tx_rd <= slots) ? core_tx_rd : tx_wr;
	rx_wr = (uint32_t)w[W_RXRD];
	w[W_TXRD] = tx_rd;
	w[W_RXWR] = rx_wr;
	__sync_synchronize();
}

static void move_frames(void)
{
	uint64_t e = w[W_EPOCH];
	uint32_t tx_wr = (uint32_t)w[W_TXWR];
	uint32_t rx_rd = (uint32_t)w[W_RXRD];
	if ((e & 0xFF) != epoch || tx_wr - tx_rd > slots || rx_wr - rx_rd > slots)
	{
		epoch = e & 0xFF;
		resync();
		tx_wr = (uint32_t)w[W_TXWR];
		rx_rd = (uint32_t)w[W_RXRD];
	}

	uint8_t f[2048];
	uint32_t mask = slots - 1;
	if (tx_rd != tx_wr)
	{
		for (; tx_rd != tx_wr; tx_rd++)
		{
			volatile uint64_t *s = w + W_TXSLOT + (tx_rd & mask) * SLOT_WORDS;
			uint32_t len = (uint32_t)(s[0] & 0xFFFF);
			if (len < MIN_FRAME || len > MAX_FRAME) continue;
			memcpy(f, (const void *)(s + 1), len);
			ethernet_send(f, (int)len);
		}
		w[W_TXRD] = tx_rd;
	}

	uint32_t rx_old = rx_wr;
	while (rx_wr - rx_rd < slots)
	{
		int n = ethernet_recv_nb(f, sizeof f);
		if (n <= 0) break;
		if (n > MAX_FRAME) continue;
		volatile uint64_t *s = w + W_RXSLOT + (rx_wr & mask) * SLOT_WORDS;
		memcpy((void *)(s + 1), f, (size_t)n);
		s[0] = (uint64_t)n;
		rx_wr++;
	}
	if (rx_wr != rx_old)
	{
		__sync_synchronize();
		w[W_RXWR] = rx_wr;
	}
}

void generic_net_poll(void)
{
	if (is_mac_ring_eth()) return;

	if (!w)
	{
		if (!CheckTimer(retry_timer)) return;
		retry_timer = GetTimer(RETRY_MS);
		if (!(w = (volatile uint64_t *)shmem_map(GN_BASE, GN_SIZE))) return;
	}

	if (!purged)
	{
		purged = 1;
		if (w[W_MAGIC] == GN_MAGIC) w[W_MAGIC] = 0;
		return;
	}

	if (!up)
	{
		if (!CheckTimer(down_timer)) return;
		down_timer = GetTimer(DOWN_POLL_MS);
	}

	if (w[W_MAGIC] != GN_MAGIC)
	{
		link_down();
		return;
	}

	uint64_t c = w[W_CFG];
	if (up && c != up_cfg) link_down();
	if (!up)
	{
		if (!cfg_valid(c)) return;
		if (c == failed_cfg && !CheckTimer(retry_timer)) return;
		if (!link_open(c))
		{
			failed_cfg = c;
			retry_timer = GetTimer(RETRY_MS);
			return;
		}
		failed_cfg = 0;
		up = 1;
		up_cfg = c;
		slots = 1u << ((c >> 8) & 7);
		epoch = 0x100;
	}

	move_frames();
}
