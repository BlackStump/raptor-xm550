/*
 * findme -- make the camera findable on whatever network it is plugged into
 *
 *  - Link-local address. While eth0 has no address from DHCP, it takes one
 *    in 169.254.0.0/16 (RFC 3927): it picks one from its MAC, asks on the
 *    wire (ARP probe) whether anything has it, and moves on if so. A laptop
 *    on a direct cable with no DHCP server does the same, so the two meet
 *    with nothing set by hand. When DHCP gives eth0 an address, the
 *    link-local one is dropped. DHCP itself keeps trying (S41linkfix).
 *
 *  - mDNS (RFC 6762/6763). Answers <hostname>.local with the camera's
 *    address, DHCP or link-local, and lists its services (-s), so it shows
 *    up in a Bonjour/Avahi browser ("avahi-browse -at", Discovery on a Mac,
 *    Service Browser on Android) and opens as http://<hostname>.local:8080.
 *
 *  - -x CMD runs (via sh) whenever the announced address changes after the
 *    first one, so services bound at boot (ONVIF discovery) follow it.
 *
 * Usage: findme [-i eth0] [-x CMD] [-s _type._tcp:port] ... [-f]
 *   -f stays in the foreground and logs to stderr; otherwise it forks and
 *   logs to syslog as "findme".
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/if_ether.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define MDNS_PORT 5353
#define MDNS_GROUP "224.0.0.251"
#define LL_LABEL_SFX ":ll"
#define LL_WAIT 15     /* s without a DHCP address before taking a link-local one */
#define PROBES 3
#define DEFEND_SEC 10
#define MAX_SVC 8

static const char *ifname = "eth0";
static const char *hook;
static int fg;
static struct { char type[64]; int port; } svc[MAX_SVC];
static int nsvc;

static int ifindex;
static unsigned char mac[6];
static char host[64]; /* hostname, no .local */

static void logm(int pri, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (fg) {
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	} else {
		vsyslog(pri, fmt, ap);
	}
	va_end(ap);
}

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int run(const char *fmt, ...)
{
	char cmd[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(cmd, sizeof cmd, fmt, ap);
	va_end(ap);
	int r = system(cmd);
	return WIFEXITED(r) ? WEXITSTATUS(r) : -1;
}

/* eth0's addresses: the first not in 169.254/16, and our link-local one */
static void addrs(struct in_addr *dhcp, struct in_addr *ll)
{
	struct ifaddrs *ia, *p;
	size_t n = strlen(ifname);

	dhcp->s_addr = ll->s_addr = 0;
	if (getifaddrs(&ia) < 0)
		return;
	for (p = ia; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
			continue;
		if (strncmp(p->ifa_name, ifname, n) || (p->ifa_name[n] && p->ifa_name[n] != ':'))
			continue;
		struct in_addr a = ((struct sockaddr_in *)p->ifa_addr)->sin_addr;
		uint32_t h = ntohl(a.s_addr);
		if ((h >> 16) == 0xa9fe) {
			if (!ll->s_addr)
				*ll = a;
		} else if (!dhcp->s_addr) {
			*dhcp = a;
		}
	}
	freeifaddrs(ia);
}

/* ---------------------------------------------------------------- ARP */

static int arp_fd = -1;

static void arp_send(uint32_t sender_ip, uint32_t target_ip)
{
	struct ether_arp a;
	struct sockaddr_ll to = {0};

	memset(&a, 0, sizeof a);
	a.arp_hrd = htons(ARPHRD_ETHER);
	a.arp_pro = htons(ETH_P_IP);
	a.arp_hln = 6;
	a.arp_pln = 4;
	a.arp_op = htons(ARPOP_REQUEST);
	memcpy(a.arp_sha, mac, 6);
	memcpy(a.arp_spa, &sender_ip, 4);
	memcpy(a.arp_tpa, &target_ip, 4);
	to.sll_family = AF_PACKET;
	to.sll_protocol = htons(ETH_P_ARP);
	to.sll_ifindex = ifindex;
	to.sll_halen = 6;
	memset(to.sll_addr, 0xff, 6);
	sendto(arp_fd, &a, sizeof a, 0, (struct sockaddr *)&to, sizeof to);
}

/* does this ARP packet, from someone else, claim ip (or probe for it)? */
static int arp_conflict(const unsigned char *buf, int len, uint32_t ip, int probing)
{
	const struct ether_arp *a = (const void *)buf;
	uint32_t spa, tpa;

	if (len < (int)sizeof *a || !memcmp(a->arp_sha, mac, 6))
		return 0;
	memcpy(&spa, a->arp_spa, 4);
	memcpy(&tpa, a->arp_tpa, 4);
	if (spa == ip)
		return 1;
	/* another host probing for the same address while we are */
	return probing && spa == 0 && tpa == ip;
}

/* ------------------------------------------------------- link-local */

enum { LL_IDLE, LL_WAITING, LL_PROBING, LL_HELD };
static int ll_state = LL_IDLE;
static uint32_t ll_cand; /* network order */
static int ll_try, ll_probes;
static double ll_next, ll_last_defend;

static uint32_t ll_pick(void)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < 6; i++)
		h = (h ^ mac[i]) * 16777619u;
	h = (h ^ (uint32_t)ll_try) * 16777619u;
	if (ll_try > 0)
		h ^= (uint32_t)rand();
	/* 169.254.1.0 - 169.254.254.255 */
	return htonl(0xa9fe0000u | ((1 + (h % 254)) << 8) | ((h >> 8) & 0xff));
}

static void ll_drop(struct in_addr ll)
{
	run("ip addr del %s/16 dev %s 2>/dev/null", inet_ntoa(ll), ifname);
}

static void ll_tick(double t, struct in_addr dhcp, struct in_addr ll)
{
	if (dhcp.s_addr) {
		if (ll.s_addr) {
			char d[16];
			snprintf(d, sizeof d, "%s", inet_ntoa(dhcp));
			logm(LOG_INFO, "%s has %s from DHCP; dropping link-local %s", ifname, d,
			     inet_ntoa(ll));
			ll_drop(ll);
		}
		ll_state = LL_IDLE;
		return;
	}
	switch (ll_state) {
	case LL_IDLE:
		if (ll.s_addr) { /* left by an earlier run */
			ll_state = LL_HELD;
			ll_cand = ll.s_addr;
			break;
		}
		ll_state = LL_WAITING;
		ll_next = t + LL_WAIT;
		break;
	case LL_WAITING:
		if (t < ll_next)
			break;
		ll_cand = ll_pick();
		ll_probes = 0;
		ll_state = LL_PROBING;
		ll_next = t;
		/* fall through */
	case LL_PROBING:
		if (t < ll_next)
			break;
		if (ll_probes < PROBES) {
			arp_send(0, ll_cand);
			ll_probes++;
			ll_next = t + 1 + (rand() % 1000) / 1000.0;
			break;
		}
		{
			struct in_addr c = {ll_cand};
			if (run("ip addr add %s/16 brd 169.254.255.255 dev %s scope link label %s%s",
				inet_ntoa(c), ifname, ifname, LL_LABEL_SFX)) {
				logm(LOG_WARNING, "could not add %s to %s", inet_ntoa(c), ifname);
				ll_state = LL_WAITING;
				ll_next = t + 30;
				break;
			}
			logm(LOG_INFO, "no DHCP address on %s; using link-local %s", ifname,
			     inet_ntoa(c));
			arp_send(ll_cand, ll_cand);
			arp_send(ll_cand, ll_cand);
			ll_state = LL_HELD;
			ll_try = 0;
		}
		break;
	case LL_HELD:
		if (!ll.s_addr) /* removed by someone else */
			ll_state = LL_IDLE;
		break;
	}
}

static void ll_arp(double t, const unsigned char *buf, int len)
{
	struct in_addr c = {ll_cand};

	if (ll_state == LL_PROBING && arp_conflict(buf, len, ll_cand, 1)) {
		logm(LOG_INFO, "link-local %s is taken; trying another", inet_ntoa(c));
		ll_try++;
		ll_state = LL_WAITING;
		ll_next = t + (ll_try > 10 ? 60 : 1);
	} else if (ll_state == LL_HELD && arp_conflict(buf, len, ll_cand, 0)) {
		if (t - ll_last_defend < DEFEND_SEC) {
			logm(LOG_INFO, "link-local %s is used by another host; giving it up",
			     inet_ntoa(c));
			ll_drop(c);
			ll_try++;
			ll_state = LL_WAITING;
			ll_next = t + 1;
		} else {
			ll_last_defend = t;
			arp_send(ll_cand, ll_cand);
		}
	}
}

/* ------------------------------------------------------------ mDNS */

static int md_fd = -1;
static int md_joined;

static void md_join(void)
{
	struct ip_mreqn m = {0};
	inet_aton(MDNS_GROUP, &m.imr_multiaddr);
	m.imr_ifindex = ifindex;
	setsockopt(md_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof m);
	md_joined = setsockopt(md_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0;
	setsockopt(md_fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m);
}

static int md_open(void)
{
	int one = 1, ttl = 255;
	unsigned char loop = 0;
	struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT)};

	md_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (md_fd < 0)
		return -1;
	setsockopt(md_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
	setsockopt(md_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
	if (bind(md_fd, (struct sockaddr *)&sa, sizeof sa) < 0)
		return -1;
	setsockopt(md_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	setsockopt(md_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
	md_join();
	return 0;
}

/* read a (possibly compressed) name at *off into out as a.b.c, lower case */
static int name_read(const unsigned char *m, int len, int *off, char *out, int outsz)
{
	int o = *off, jumped = 0, n = 0, hops = 0;

	for (;;) {
		if (o >= len)
			return -1;
		int l = m[o];
		if ((l & 0xc0) == 0xc0) {
			if (o + 1 >= len || ++hops > 16)
				return -1;
			if (!jumped)
				*off = o + 2;
			o = ((l & 0x3f) << 8) | m[o + 1];
			jumped = 1;
			continue;
		}
		if (l & 0xc0)
			return -1;
		o++;
		if (!l)
			break;
		if (o + l > len || n + l + 2 > outsz)
			return -1;
		if (n)
			out[n++] = '.';
		for (int i = 0; i < l; i++)
			out[n++] = (char)tolower(m[o + i]);
		o += l;
	}
	out[n] = 0;
	if (!jumped)
		*off = o;
	return 0;
}

struct pkt {
	unsigned char b[1400];
	int n, ok;
};

static void put(struct pkt *p, const void *d, int n)
{
	if (!p->ok || p->n + n > (int)sizeof p->b) {
		p->ok = 0;
		return;
	}
	memcpy(p->b + p->n, d, n);
	p->n += n;
}

static void put16(struct pkt *p, int v)
{
	unsigned char b[2] = {(unsigned char)(v >> 8), (unsigned char)v};
	put(p, b, 2);
}

static void put32(struct pkt *p, uint32_t v)
{
	put16(p, v >> 16);
	put16(p, v & 0xffff);
}

/* a name: label (an instance name, may hold dots) as one label, then rest
 * split at its dots */
static void put_name(struct pkt *p, const char *label, const char *rest)
{
	if (label) {
		unsigned char l = (unsigned char)strlen(label);
		put(p, &l, 1);
		put(p, label, l);
	}
	while (rest && *rest) {
		const char *e = strchr(rest, '.');
		int l = e ? (int)(e - rest) : (int)strlen(rest);
		unsigned char c = (unsigned char)l;
		put(p, &c, 1);
		put(p, rest, l);
		rest = e ? e + 1 : "";
	}
	put(p, "", 1);
}

enum { T_A = 1, T_PTR = 12, T_TXT = 16, T_SRV = 33, T_ANY = 255 };

struct rr_ctx {
	struct pkt *p;
	int count;
	int legacy; /* no cache-flush bits, short TTLs */
	uint32_t addr;
};

static void rr_head(struct rr_ctx *c, const char *label, const char *rest, int type, int unique,
		    uint32_t ttl)
{
	put_name(c->p, label, rest);
	put16(c->p, type);
	put16(c->p, (unique && !c->legacy ? 0x8000 : 0) | 1);
	put32(c->p, c->legacy && ttl > 10 ? 10 : ttl);
	c->count++;
}

static void rr_a(struct rr_ctx *c)
{
	char hl[80];
	snprintf(hl, sizeof hl, "%s.local", host);
	rr_head(c, NULL, hl, T_A, 1, 120);
	put16(c->p, 4);
	put(c->p, &c->addr, 4);
}

static void rr_svc_ptr(struct rr_ctx *c, int i)
{
	char t[80];
	snprintf(t, sizeof t, "%.60s.local", svc[i].type);
	rr_head(c, NULL, t, T_PTR, 0, 4500);
	struct pkt sub = {.ok = 1};
	put_name(&sub, host, t);
	put16(c->p, sub.n);
	put(c->p, sub.b, sub.n);
}

static void rr_srv_txt(struct rr_ctx *c, int i)
{
	char t[80], hl[80];
	snprintf(t, sizeof t, "%.60s.local", svc[i].type);
	snprintf(hl, sizeof hl, "%s.local", host);
	rr_head(c, host, t, T_SRV, 1, 120);
	struct pkt sub = {.ok = 1};
	put16(&sub, 0);
	put16(&sub, 0);
	put16(&sub, svc[i].port);
	put_name(&sub, NULL, hl);
	put16(c->p, sub.n);
	put(c->p, sub.b, sub.n);
	rr_head(c, host, t, T_TXT, 1, 4500);
	put16(c->p, 1);
	put(c->p, "", 1);
}

static void rr_enum(struct rr_ctx *c, int i)
{
	char t[80];
	snprintf(t, sizeof t, "%.60s.local", svc[i].type);
	rr_head(c, NULL, "_services._dns-sd._udp.local", T_PTR, 0, 4500);
	struct pkt sub = {.ok = 1};
	put_name(&sub, NULL, t);
	put16(c->p, sub.n);
	put(c->p, sub.b, sub.n);
}

static void md_sendto(struct pkt *p, const struct sockaddr_in *to)
{
	struct sockaddr_in g = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT)};
	if (!to) {
		inet_aton(MDNS_GROUP, &g.sin_addr);
		to = &g;
	}
	if (p->ok)
		sendto(md_fd, p->b, p->n, 0, (const struct sockaddr *)to, sizeof *to);
}

/* every record we have, unsolicited */
static void md_announce(uint32_t addr)
{
	struct pkt p = {.ok = 1};
	struct rr_ctx c = {.p = &p, .addr = addr};

	put16(&p, 0);
	put16(&p, 0x8400);
	put16(&p, 0);
	put16(&p, 0); /* answers, patched */
	put16(&p, 0);
	put16(&p, 0);
	rr_a(&c);
	for (int i = 0; i < nsvc; i++) {
		rr_svc_ptr(&c, i);
		rr_srv_txt(&c, i);
	}
	p.b[6] = (unsigned char)(c.count >> 8);
	p.b[7] = (unsigned char)c.count;
	md_sendto(&p, NULL);
}

static int name_is(const char *q, const char *label, const char *rest)
{
	char want[160];
	if (label)
		snprintf(want, sizeof want, "%s.%s", label, rest);
	else
		snprintf(want, sizeof want, "%s", rest);
	for (char *s = want; *s; s++)
		*s = (char)tolower(*s);
	return !strcmp(q, want);
}

static void md_query(const unsigned char *m, int len, const struct sockaddr_in *from,
		     uint32_t addr)
{
	if (len < 12 || (m[2] & 0x80) || (m[2] & 0x78)) /* responses, non-queries */
		return;
	int qd = (m[4] << 8) | m[5];
	int legacy = ntohs(from->sin_port) != MDNS_PORT;
	int off = 12, unicast = legacy;
	int want_a = 0, want_enum = 0, want_ptr[MAX_SVC] = {0}, want_srv[MAX_SVC] = {0};
	int any = 0;
	char hl[80];

	snprintf(hl, sizeof hl, "%s.local", host);
	for (int q = 0; q < qd && q < 16; q++) {
		char name[256];
		if (name_read(m, len, &off, name, sizeof name) < 0 || off + 4 > len)
			return;
		int type = (m[off] << 8) | m[off + 1];
		int cls = (m[off + 2] << 8) | m[off + 3];
		off += 4;
		if ((cls & 0x7fff) != 1 && (cls & 0x7fff) != 255)
			continue;
		int hit = 0;
		if (name_is(name, NULL, hl) && (type == T_A || type == T_ANY))
			want_a = hit = 1;
		if (name_is(name, NULL, "_services._dns-sd._udp.local") &&
		    (type == T_PTR || type == T_ANY))
			want_enum = hit = 1;
		for (int i = 0; i < nsvc; i++) {
			char t[80];
			snprintf(t, sizeof t, "%.60s.local", svc[i].type);
			if (name_is(name, NULL, t) && (type == T_PTR || type == T_ANY))
				want_ptr[i] = hit = 1;
			if (name_is(name, host, t) &&
			    (type == T_SRV || type == T_TXT || type == T_ANY))
				want_srv[i] = hit = 1;
		}
		if (hit && (cls & 0x8000))
			unicast = 1;
		any |= hit;
	}
	if (!any)
		return;

	struct pkt p = {.ok = 1};
	struct rr_ctx c = {.p = &p, .legacy = legacy, .addr = addr};
	put16(&p, legacy ? (m[0] << 8 | m[1]) : 0);
	put16(&p, 0x8400);
	put16(&p, 0);
	put16(&p, 0);
	put16(&p, 0);
	put16(&p, 0);
	if (legacy) { /* echo the questions back */
		put(&p, m + 12, off - 12);
		p.b[4] = m[4];
		p.b[5] = m[5];
	}
	if (want_a)
		rr_a(&c);
	if (want_enum)
		for (int i = 0; i < nsvc; i++)
			rr_enum(&c, i);
	for (int i = 0; i < nsvc; i++) {
		if (want_ptr[i])
			rr_svc_ptr(&c, i);
		if (want_srv[i])
			rr_srv_txt(&c, i);
	}
	int an = c.count;
	/* additional records: what the asker will want next */
	int add = 0;
	for (int i = 0; i < nsvc; i++) {
		if (want_ptr[i] && !want_srv[i])
			rr_srv_txt(&c, i);
		add |= want_ptr[i] | want_srv[i];
	}
	if (!want_a && add)
		rr_a(&c);
	p.b[6] = (unsigned char)(an >> 8);
	p.b[7] = (unsigned char)an;
	p.b[10] = (unsigned char)((c.count - an) >> 8);
	p.b[11] = (unsigned char)(c.count - an);
	md_sendto(&p, unicast ? from : NULL);
}

/* ------------------------------------------------------------ main */

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static int if_info(void)
{
	struct ifreq r = {0};
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return -1;
	snprintf(r.ifr_name, sizeof r.ifr_name, "%s", ifname);
	int ok = ioctl(s, SIOCGIFINDEX, &r) == 0;
	if (ok)
		ifindex = r.ifr_ifindex;
	ok = ok && ioctl(s, SIOCGIFHWADDR, &r) == 0;
	if (ok)
		memcpy(mac, r.ifr_hwaddr.sa_data, 6);
	close(s);
	return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
	int o;
	while ((o = getopt(argc, argv, "i:x:s:f")) != -1) {
		switch (o) {
		case 'i': ifname = optarg; break;
		case 'x': hook = optarg; break;
		case 'f': fg = 1; break;
		case 's': {
			char *c = strrchr(optarg, ':');
			if (!c || nsvc >= MAX_SVC || c - optarg >= 60) {
				fprintf(stderr, "findme: -s _type._tcp:port\n");
				return 2;
			}
			snprintf(svc[nsvc].type, sizeof svc[nsvc].type, "%.*s", (int)(c - optarg),
				 optarg);
			svc[nsvc].port = atoi(c + 1);
			nsvc++;
			break;
		}
		default:
			fprintf(stderr, "usage: findme [-i eth0] [-x CMD] [-s _type._tcp:port]... [-f]\n");
			return 2;
		}
	}
	if (if_info() < 0) {
		fprintf(stderr, "findme: no interface %s\n", ifname);
		return 1;
	}
	arp_fd = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ARP));
	if (arp_fd >= 0) {
		struct sockaddr_ll sl = {.sll_family = AF_PACKET,
					 .sll_protocol = htons(ETH_P_ARP),
					 .sll_ifindex = ifindex};
		bind(arp_fd, (struct sockaddr *)&sl, sizeof sl);
	}
	if (arp_fd < 0 || md_open() < 0) {
		perror("findme");
		return 1;
	}
	if (!fg) {
		if (daemon(0, 0) < 0)
			return 1;
		openlog("findme", LOG_PID, LOG_DAEMON);
	}
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	signal(SIGCHLD, SIG_DFL);
	srand((unsigned)time(NULL) ^ ((unsigned)mac[4] << 8 | mac[5]));

	uint32_t announced = 0;
	int first = 1, announce_left = 0;
	double next_tick = 0, next_announce = 0;
	logm(LOG_INFO, "on %s, %d service(s)", ifname, nsvc);

	while (!stop) {
		double t = now_s();
		struct in_addr dhcp, ll;

		if (t >= next_tick) {
			next_tick = t + 1;
			gethostname(host, sizeof host - 1);
			host[sizeof host - 1] = 0;
			char *d = strchr(host, '.');
			if (d)
				*d = 0;
			addrs(&dhcp, &ll);
			ll_tick(t, dhcp, ll);
			addrs(&dhcp, &ll);
			uint32_t a = dhcp.s_addr ? dhcp.s_addr : ll.s_addr;
			if (a != announced) {
				md_join();
				announced = a;
				announce_left = a ? 2 : 0;
				next_announce = t;
				if (a) {
					struct in_addr x = {a};
					logm(LOG_INFO, "%s.local is %s", host, inet_ntoa(x));
					if (hook && !first)
						run("%s >/dev/null 2>&1 &", hook);
					first = 0;
				}
			} else if (!md_joined) {
				md_join();
			}
		}
		if (announce_left && t >= next_announce && announced) {
			md_announce(announced);
			announce_left--;
			next_announce = t + 1;
		}

		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(md_fd, &rf);
		FD_SET(arp_fd, &rf);
		struct timeval tv = {0, 200000};
		if (select((md_fd > arp_fd ? md_fd : arp_fd) + 1, &rf, NULL, NULL, &tv) <= 0)
			continue;
		unsigned char buf[1500];
		if (FD_ISSET(arp_fd, &rf)) {
			int n = (int)recv(arp_fd, buf, sizeof buf, 0);
			if (n > 0)
				ll_arp(now_s(), buf, n);
		}
		if (FD_ISSET(md_fd, &rf)) {
			struct sockaddr_in from;
			socklen_t fl = sizeof from;
			int n = (int)recvfrom(md_fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
			if (n > 0 && announced)
				md_query(buf, n, &from, announced);
		}
	}
	logm(LOG_INFO, "exiting");
	return 0;
}
