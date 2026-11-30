// Host test for generic_net.cpp: the window is a mmap'd file, the network a
// pair of frame queues, the clock a counter.
//   make -C support/net/test

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <deque>
#include <vector>
#include <string>

#include "../../../cfg.h"
#include "../generic_net.h"

cfg_t cfg;

static uint64_t *win;
static unsigned long now_ms;
static int mapped_addr_ok;
static int ring_eth_named;

void *shmem_map(uint32_t address, uint32_t size)
{
	mapped_addr_ok = (address == 0x30400000u && size == 0x10000u);
	return win;
}
unsigned long GetTimer(unsigned long offset) { return now_ms + offset; }
unsigned long CheckTimer(unsigned long t) { return now_ms >= t; }
char is_mac_ring_eth() { return ring_eth_named; }

typedef std::vector<uint8_t> frame;
static std::deque<frame> wire_in;    // host -> guest
static std::vector<frame> wire_out;  // guest -> host
static std::string open_name;
static int open_promisc, is_open, opens, filter_set, macvlan_up;
static uint8_t filter_mac[6];

int ethernet_open(const char *iface, int promiscuous)
{
	open_name = iface; open_promisc = promiscuous; is_open = 1; opens++;
	return 1;
}
void ethernet_close(void) { is_open = 0; }
void ethernet_send(const uint8_t *f, int len) { wire_out.push_back(frame(f, f + len)); }
int ethernet_recv_nb(uint8_t *buf, int maxlen)
{
	if (!is_open || wire_in.empty()) return 0;
	frame f = wire_in.front(); wire_in.pop_front();
	int n = (int)f.size() < maxlen ? (int)f.size() : maxlen;
	memcpy(buf, f.data(), n);
	return n;
}
int ethernet_set_mac_filter_mcast(const uint8_t *mac) { memcpy(filter_mac, mac, 6); filter_set = 1; return 1; }
int ethernet_read_iface_mac(const char *iface, uint8_t *out)
{
	static const uint8_t eth0[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
	if (strcmp(iface, "eth0")) { memset(out, 0, 6); return 0; }
	memcpy(out, eth0, 6);
	return 1;
}
int ethernet_macvlan_create(const char *, const char *, const uint8_t *) { macvlan_up = 1; return 1; }
void ethernet_macvlan_delete(const char *) { macvlan_up = 0; }
void ethernet_offload_off(const char *) {}
void ethernet_offload_on(const char *) {}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static const uint64_t MAGIC = 0x3154454E5254534DULL;

static uint64_t mkcfg(int iface, int log2slots, int ipreq, const uint8_t *mac)
{
	uint64_t c = 1 | (uint64_t)log2slots << 8 | (uint64_t)ipreq << 11 | (uint64_t)iface << 12;
	if (mac)
	{
		c |= 1u << 15;
		for (int i = 0; i < 6; i++) c |= (uint64_t)mac[i] << (16 + 8 * i);
	}
	return c;
}

static void poll_for(unsigned ms)
{
	for (unsigned i = 0; i < ms; i++) { now_ms++; generic_net_poll(); }
}

static frame mkframe(int len, uint8_t seed)
{
	frame f(len);
	for (int i = 0; i < len; i++) f[i] = (uint8_t)(seed + i);
	return f;
}

// the core's side of the ring
static uint32_t c_tx_wr, c_rx_rd, c_slots = 8;
static void core_start(uint8_t ep)
{
	for (int i = 1; i <= 4; i++) win[i] = 0;
	win[0] = 0x4D4E455400000000ULL | ep;
	c_tx_wr = c_rx_rd = 0;
}
static int core_send(const frame &f)
{
	if (c_tx_wr - (uint32_t)win[2] >= c_slots) return 0;
	uint64_t *s = win + 0x200 + (c_tx_wr & (c_slots - 1)) * 0x100;
	memcpy(s + 1, f.data(), f.size());
	s[0] = f.size();
	win[1] = ++c_tx_wr;
	return 1;
}
static int core_recv(frame &f)
{
	if (c_rx_rd == (uint32_t)win[3]) return 0;
	uint64_t *s = win + 0xA00 + (c_rx_rd & (c_slots - 1)) * 0x100;
	uint8_t *p = (uint8_t *)(s + 1);
	f.assign(p, p + (uint32_t)s[0]);
	win[4] = ++c_rx_rd;
	return 1;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "gn_window.bin";
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, 0x10000)) { perror(path); return 2; }
	win = (uint64_t *)mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (win == MAP_FAILED) { perror("mmap"); return 2; }

	// a stale declaration from the previous core is cleared on the first pass
	win[7] = MAGIC;
	win[6] = mkcfg(1, 3, 0, 0);
	poll_for(1);
	CHECK(mapped_addr_ok);
	CHECK(win[7] == 0);

	// without the magic Main never writes and never opens
	for (int i = 0; i < 0x2000; i++) win[i] = 0xA5A5A5A5A5A5A5A5ULL ^ i;
	win[7] = 0;
	std::vector<uint64_t> snap(win, win + 0x2000);
	poll_for(1000);
	CHECK(!memcmp(snap.data(), win, 0x2000 * 8));
	CHECK(opens == 0);
	memset(win, 0, 0x10000);

	// declaration: eth0, 8 slots, own MAC, IP configuration
	snprintf(cfg.net_ip, sizeof cfg.net_ip, "10.0.9.5/24");
	snprintf(cfg.net_gw, sizeof cfg.net_gw, "10.0.9.1");
	snprintf(cfg.net_server, sizeof cfg.net_server, "10.0.9.2");
	snprintf(cfg.net_bootfile, sizeof cfg.net_bootfile, "vmunix");
	const uint8_t gmac[6] = { 0x08, 0x00, 0x2B, 0x01, 0x02, 0x03 };
	core_start(1);
	win[6] = mkcfg(1, 3, 1, gmac);
	win[7] = MAGIC;
	poll_for(100);
	CHECK(is_open && open_name == "eth0" && open_promisc);
	CHECK(filter_set && !memcmp(filter_mac, gmac, 6));
	CHECK(win[5] == (0x8000000000000000ULL | 0x0302012B0008ULL));
	const uint8_t *ip = (const uint8_t *)(win + 8);
	CHECK(!memcmp(ip, "C9IP\0\1", 6) && ip[7] == 0x81);
	CHECK(ip[8] == 10 && ip[11] == 5 && ip[12] == 255 && ip[14] == 255 && ip[15] == 0);
	CHECK(ip[16] == 10 && ip[19] == 1 && ip[23] == 2 && !strcmp((const char *)ip + 24, "vmunix"));

	// TX: frames in order, bad lengths skipped
	for (int i = 0; i < 3; i++) CHECK(core_send(mkframe(60 + i * 700, (uint8_t)i)));
	frame bad(4);
	CHECK(core_send(bad));
	poll_for(1);
	CHECK(wire_out.size() == 3);
	for (int i = 0; i < 3 && i < (int)wire_out.size(); i++) CHECK(wire_out[i] == mkframe(60 + i * 700, (uint8_t)i));
	CHECK(win[2] == 4);

	// a full TX ring drains in one pass
	wire_out.clear();
	for (int i = 0; i < 8; i++) CHECK(core_send(mkframe(100, (uint8_t)(0x40 + i))));
	CHECK(!core_send(mkframe(100, 0)));
	poll_for(1);
	CHECK(wire_out.size() == 8 && win[2] == 12);

	// RX: at most a ring's worth, the rest waits; oversize dropped
	for (int i = 0; i < 10; i++) wire_in.push_back(mkframe(64 + i, (uint8_t)(0x80 + i)));
	poll_for(1);
	CHECK(win[3] == 8 && wire_in.size() == 2);
	frame f;
	for (int i = 0; i < 8; i++) { CHECK(core_recv(f)); CHECK(f == mkframe(64 + i, (uint8_t)(0x80 + i))); }
	wire_in.push_back(frame(1600, 0));
	wire_in.push_back(mkframe(1536, 7));
	poll_for(1);
	CHECK(win[3] == 11);
	for (int i = 8; i < 10; i++) { CHECK(core_recv(f)); CHECK(f == mkframe(64 + i, (uint8_t)(0x80 + i))); }
	CHECK(core_recv(f) && f == mkframe(1536, 7));

	// core restart: new epoch, counters from 0
	core_start(2);
	wire_out.clear();
	poll_for(1);
	CHECK(win[2] == 0 && win[3] == 0);
	CHECK(core_send(mkframe(70, 1)));
	wire_in.push_back(mkframe(80, 2));
	poll_for(1);
	CHECK(wire_out.size() == 1 && win[3] == 1);
	CHECK(core_recv(f) && f == mkframe(80, 2));

	// counters far from Main's (Main restarted under a running core): adopt them
	win[1] = win[2] = 500; c_tx_wr = 500;
	win[3] = win[4] = 700; c_rx_rd = 700;
	wire_out.clear();
	poll_for(1);
	CHECK(win[2] == 500 && win[3] == 700);
	CHECK(core_send(mkframe(90, 3)));
	wire_in.push_back(mkframe(91, 4));
	poll_for(1);
	CHECK(wire_out.size() == 1 && win[3] == 701);
	CHECK(core_recv(f) && f == mkframe(91, 4));

	// heartbeat rewrite with the same word 6: no reopen
	int o = opens;
	win[6] = win[6]; win[7] = MAGIC;
	poll_for(300);
	CHECK(opens == o && is_open);

	// new word 6: tap0, 2 slots, no MAC -> reopen, derived MAC
	c_slots = 2;
	core_start(3);
	win[6] = mkcfg(4, 1, 0, 0);
	poll_for(1);
	CHECK(opens == o + 1 && open_name == "tap0" && !open_promisc);
	CHECK(win[5] == (0x8000000000000000ULL | 0x554433224D02ULL));
	for (int i = 0; i < 4; i++) wire_in.push_back(mkframe(64, (uint8_t)i));
	poll_for(1);
	CHECK(win[3] == 2 && wire_in.size() == 2);
	CHECK(core_send(mkframe(64, 9)) && core_send(mkframe(64, 10)) && !core_send(mkframe(64, 11)));

	// macvlan
	win[6] = mkcfg(5, 3, 0, gmac);
	poll_for(1);
	CHECK(open_name == "gnet0" && macvlan_up);

	// magic withdrawn: link closes, macvlan removed
	win[7] = 0;
	poll_for(1);
	CHECK(!is_open && !macvlan_up);

	// interface 0 or a bad version: stays down
	win[6] = mkcfg(0, 3, 0, 0); win[7] = MAGIC;
	poll_for(300);
	CHECK(!is_open);
	win[6] = mkcfg(1, 3, 0, 0) + 1;
	poll_for(300);
	CHECK(!is_open);

	// a core with a named ring bridge keeps the window
	win[6] = mkcfg(1, 3, 0, 0);
	ring_eth_named = 1;
	poll_for(300);
	CHECK(!is_open);
	ring_eth_named = 0;
	poll_for(100);
	CHECK(is_open && open_name == "eth0");

	printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
