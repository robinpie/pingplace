/*
 * pingplaced - turn ICMPv6 echo requests into pixels.
 *
 * usage: pingplaced CANVAS.bmp PREFIX LOG_DIR    (PREFIX is the base of a /68)
 *
 * Destination address, after the 64 bit network part:
 *
 *   eXXX:YYYR:RGGB:B...    e = fixed, X/Y = position, RGB = colour, . = ignored
 *
 * The kernel answers the pings; we only get a copy of each request through a
 * raw socket, and look at nothing but its addresses: the destination is the
 * pixel, the source /64 is what gets rate limited. Pings over the limit are
 * still answered, they just don't draw.
 *
 * The canvas is an ordinary top-down 24 bit BMP, mmapped. Its pixel data
 * starts at 4096, and the gap after the headers holds two native-endian u64s:
 *   64: creation time in ns
 *   72: number of pixel changes so far (bumped after the pixel is written)
 *
 * Every pixel change is also logged, see struct record; pingplace-log.py
 * prints the logs. When they outgrow LOG_MAX, the oldest file is deleted.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SIDE 4096
#define PIXELS_OFF 4096
#define FILE_SIZE (PIXELS_OFF + SIDE * SIDE * 3)
#define CREATED_OFF 64
#define CHANGES_OFF 72
#define BATCH 256

#define LOG_MAX 100000000000ll  /* bytes, all files together */
#define LOG_SEGMENT 1000000000ll /* bytes per file */
#define LOG_RETRY 60            /* seconds to wait after an error */

#define RATE 150                /* pings per second per source /64 */
#define BURST RATE              /* how many may arrive at once after a pause */
#define INTERVAL (1000000000ull / RATE)
#define SLOT_BITS 20            /* 16 MiB of table */
#define WAYS 8                  /* slots a given /64 may live in */

static void put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		p[i] = v >> (8 * i);
}

static uint8_t *map_fd(int fd)
{
	uint8_t *m = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		err(1, "mmap");
	return m;
}

/* Built under a temporary name, so a half-written canvas is never picked up. */
static uint8_t *create_canvas(const char *path)
{
	char tmp[4096];
	if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
		errx(1, "path too long");
	int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		err(1, "%s", tmp);
	if ((errno = posix_fallocate(fd, 0, FILE_SIZE)))
		err(1, "allocating %s", tmp);
	uint8_t *m = map_fd(fd);

	memcpy(m, "BM", 2);
	put32(m + 2, FILE_SIZE);
	put32(m + 10, PIXELS_OFF);
	put32(m + 14, 40);               /* BITMAPINFOHEADER */
	put32(m + 18, SIDE);
	put32(m + 22, (uint32_t)-SIDE);  /* negative height: top row first */
	m[26] = 1;                       /* planes */
	m[28] = 24;                      /* bits per pixel */
	put32(m + 34, SIDE * SIDE * 3);

	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t created = ts.tv_sec * 1000000000ull + ts.tv_nsec;
	memcpy(m + CREATED_OFF, &created, sizeof created);

	memset(m + PIXELS_OFF, 0xff, SIDE * SIDE * 3);
	if (fsync(fd) || rename(tmp, path))
		err(1, "%s", path);
	close(fd);
	return m;
}

static uint8_t *open_canvas(const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT)
			return create_canvas(path);
		err(1, "%s", path);
	}
	struct stat st;
	if (fstat(fd, &st))
		err(1, "%s", path);
	if (st.st_size != FILE_SIZE)
		errx(1, "%s: not a canvas (wrong size)", path);
	uint8_t *m = map_fd(fd);
	close(fd);
	if (memcmp(m, "BM", 2))
		errx(1, "%s: not a canvas (bad magic)", path);
	return m;
}

static int open_socket(void)
{
	int s = socket(AF_INET6, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMPV6);
	if (s < 0)
		err(1, "raw socket");

	struct icmp6_filter f;
	ICMP6_FILTER_SETBLOCKALL(&f);
	ICMP6_FILTER_SETPASS(ICMP6_ECHO_REQUEST, &f);
	if (setsockopt(s, IPPROTO_ICMPV6, ICMP6_FILTER, &f, sizeof f))
		err(1, "ICMP6_FILTER");

	int on = 1;
	if (setsockopt(s, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on))
		err(1, "IPV6_RECVPKTINFO");

	/* The default buffer only holds a few hundred pings. */
	int buf = 64 << 20;
	if (setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &buf, sizeof buf))
		warn("SO_RCVBUFFORCE");
	return s;
}

static void drop_caps(void)
{
	struct __user_cap_header_struct h = { .version = _LINUX_CAPABILITY_VERSION_3 };
	struct __user_cap_data_struct d[2] = { 0 };
	if (syscall(SYS_capset, &h, d))
		err(1, "capset");
}

/* Returns whether that changed anything. */
static int draw(uint8_t *canvas, const uint8_t *a)
{
	unsigned x = (a[8] & 0x0f) << 8 | a[9];
	unsigned y = a[10] << 4 | a[11] >> 4;
	uint8_t bgr[3] = {
		a[13] << 4 | a[14] >> 4,
		a[12] << 4 | a[13] >> 4,
		a[11] << 4 | a[12] >> 4,
	};
	uint8_t *p = canvas + PIXELS_OFF + (y * SIDE + x) * 3;

	if (!memcmp(p, bgr, 3))
		return 0;
	memcpy(p, bgr, 3);
	__atomic_fetch_add((uint64_t *)(canvas + CHANGES_OFF), 1, __ATOMIC_RELEASE);
	return 1;
}

struct record {
	uint32_t time;          /* unix, native-endian */
	uint8_t net[8];         /* source /64 */
	uint8_t pixel[6];       /* XX XY YY RR GG BB */
} __attribute__((packed));

static void fill_record(struct record *r, uint32_t time, const uint8_t *src, const uint8_t *a)
{
	r->time = time;
	memcpy(r->net, src, sizeof r->net);
	for (int i = 0; i < 6; i++)     /* the address has it all, half a byte off */
		r->pixel[i] = a[8 + i] << 4 | a[9 + i] >> 4;
}

static int is_segment(const struct dirent *d)
{
	return !strncmp(d->d_name, "pixels-", 7);
}

/* Delete the oldest segments until there is room for a whole new one. */
static void prune_log(int dir)
{
	struct dirent **names;
	int n = scandirat(dir, ".", &names, is_segment, alphasort);
	if (n < 0) {
		warn("listing logs");
		return;
	}
	long long total = 0;
	for (int i = n - 1; i >= 0; i--) {      /* newest first */
		struct stat st;
		if (!fstatat(dir, names[i]->d_name, &st, 0))
			total += st.st_size;
		if (total > LOG_MAX - LOG_SEGMENT && unlinkat(dir, names[i]->d_name, 0))
			warn("deleting %s", names[i]->d_name);
		free(names[i]);
	}
	free(names);
}

/* Trouble with the log is no reason to stop drawing: complain, retry later. */
static void write_log(int dir, const struct record *r, size_t len, time_t now)
{
	static int fd = -1;
	static long long size;
	static time_t retry;

	if (fd >= 0 && size + (long long)len > LOG_SEGMENT) {
		close(fd);
		fd = -1;
	}
	if (fd < 0) {
		if (now < retry)
			return;
		prune_log(dir);
		char name[64];
		strftime(name, sizeof name, "pixels-%Y%m%dT%H%M%SZ.log", gmtime(&now));
		fd = openat(dir, name, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
		if (fd < 0) {
			warn("%s", name);
			retry = now + LOG_RETRY;
			return;
		}
		size = 0;
	}
	ssize_t w = write(fd, r, len);
	if (w != (ssize_t)len) {
		if (w < 0)
			warn("writing log");
		else
			warnx("writing log: short write");
		/* It may end in half a record now, so continue in a new file. */
		close(fd);
		fd = -1;
		retry = now + LOG_RETRY;
		return;
	}
	size += len;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

/*
 * Token bucket, stored as the time at which it will be full again. Once that
 * has passed, the slot says nothing a fresh one wouldn't, so it can be reused;
 * nothing needs expiring. If all the slots for a /64 are busy, the one closest
 * to full is sacrificed.
 */
static int allow(const uint8_t *src, uint64_t now)
{
	static struct { uint64_t net, full; } slots[1 << SLOT_BITS];
	uint64_t net;
	memcpy(&net, src, sizeof net);

	uint64_t h = (net ^ net >> 32) * 0x9e3779b97f4a7c15ull;
	size_t base = h >> (64 - SLOT_BITS) & ~(size_t)(WAYS - 1);
	size_t pick = base;
	for (size_t i = base; i < base + WAYS; i++) {
		if (slots[i].net == net) {
			pick = i;
			break;
		}
		if (slots[i].full < slots[pick].full)
			pick = i;
	}
	if (slots[pick].net != net || slots[pick].full < now) {
		slots[pick].net = net;
		slots[pick].full = now;
	}
	if (slots[pick].full - now > (BURST - 1) * INTERVAL)
		return 0;
	slots[pick].full += INTERVAL;
	return 1;
}

int main(int argc, char **argv)
{
	struct in6_addr prefix;
	if (argc != 4 || inet_pton(AF_INET6, argv[2], &prefix) != 1)
		errx(2, "usage: pingplaced CANVAS.bmp PREFIX LOG_DIR");

	uint8_t *canvas = open_canvas(argv[1]);
	int log_dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (log_dir < 0)
		err(1, "%s", argv[3]);
	int s = open_socket();
	drop_caps();

	static struct mmsghdr msgs[BATCH];
	static struct sockaddr_in6 from[BATCH];
	static union {
		struct cmsghdr align;
		char buf[CMSG_SPACE(sizeof(struct in6_pktinfo))];
	} ctl[BATCH];
	static struct record records[BATCH];

	for (;;) {
		for (int i = 0; i < BATCH; i++) {
			msgs[i].msg_hdr = (struct msghdr){
				.msg_name = &from[i],
				.msg_namelen = sizeof from[i],
				.msg_control = ctl[i].buf,
				.msg_controllen = sizeof ctl[i].buf,
			};
		}
		int n = recvmmsg(s, msgs, BATCH, MSG_WAITFORONE, NULL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			err(1, "recvmmsg");
		}
		uint64_t now = now_ns();
		time_t wall = time(NULL);
		size_t changed = 0;
		for (int i = 0; i < n; i++) {
			struct cmsghdr *c = CMSG_FIRSTHDR(&msgs[i].msg_hdr);
			if (!c || c->cmsg_level != IPPROTO_IPV6 || c->cmsg_type != IPV6_PKTINFO)
				continue;
			struct in6_pktinfo pi;
			memcpy(&pi, CMSG_DATA(c), sizeof pi);
			const uint8_t *a = pi.ipi6_addr.s6_addr;
			if (memcmp(a, prefix.s6_addr, 8) || (a[8] ^ prefix.s6_addr[8]) & 0xf0)
				continue;
			if (!allow(from[i].sin6_addr.s6_addr, now))
				continue;
			if (draw(canvas, a))
				fill_record(&records[changed++], wall, from[i].sin6_addr.s6_addr, a);
		}
		if (changed)
			write_log(log_dir, records, changed * sizeof *records, wall);
	}
}
