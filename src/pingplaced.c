/*
 * pingplaced - turn ICMPv6 echo requests into pixels.
 *
 * usage: pingplaced CANVAS.bmp PREFIX LOG_DIR OWNERS BANS CONTROL ASNS
 *
 * PREFIX is the base of a /68.
 *
 * Destination address, after the 64 bit network part:
 *
 *   eXXX:YYYR:RGGB:B...    e = fixed, X/Y = position, RGB = colour, . = ignored
 *
 * The kernel answers the pings; we only get a copy of each request through a
 * raw socket, and look at nothing but its addresses: the destination is the
 * pixel, the source /64, /48 and /32 are what gets rate limited. Pings over any
 * limit are still answered, they just don't draw.
 *
 * If several ASes share a /32, each has its own limit there. ASNS says who is
 * who: sorted "FIRST LAST ASN" lines, from pingplace-asn.py. Addresses that
 * aren't in it, or all of them if it is missing, just share their /32's limit.
 *
 * The canvas is an ordinary top-down 24 bit BMP, mmapped. Its pixel data
 * starts at 4096, and the gap after the headers holds native-endian u64s:
 *   64: creation time in ns
 *   72: number of pixel changes so far (bumped after the pixel is written)
 *   80: number of pings so far, including those that weren't allowed to draw
 *
 * Every pixel change is also logged, see struct record; pingplace-log.py
 * prints the logs. When they outgrow LOG_MAX, the oldest file is deleted.
 *
 * For the admin panel, pingplace-admin.py:
 *   OWNERS   who last drew each pixel, see struct owner. Rebuilt from the logs
 *            if it is missing or belongs to another canvas.
 *   BANS     text, one "PREFIX/LENGTH ..." per line; these don't get to draw.
 *   CONTROL  unix datagram socket taking commands, see control().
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
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SIDE 4096
#define PIXELS_OFF 4096
#define FILE_SIZE (PIXELS_OFF + SIDE * SIDE * 3)
#define CREATED_OFF 64
#define CHANGES_OFF 72
#define PINGS_OFF 80
#define BATCH 256

#define OWNERS_OFF 4096         /* the canvas's creation time is at 0 */
#define OWNERS_SIZE (OWNERS_OFF + SIDE * SIDE * sizeof(struct owner))

#define LOG_MAX 100000000000ll  /* bytes, all files together */
#define LOG_SEGMENT 1000000000ll /* bytes per file */
#define LOG_RETRY 60            /* seconds to wait after an error */

/* Pings per second, and how many may arrive at once after a pause. */
#define RATE_64 150             /* per source /64 */
#define RATE_48 1000            /* per source /48, all its /64s together */
#define RATE_32 10000           /* per source /32, or each AS's part of it */
#define SLOT_BITS 20            /* 16 MiB per table, one for each limit */
#define WAYS 8                  /* slots a given network may live in */

static void put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		p[i] = v >> (8 * i);
}

static uint8_t *map_fd(int fd, size_t size)
{
	uint8_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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
	uint8_t *m = map_fd(fd, FILE_SIZE);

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
	uint8_t *m = map_fd(fd, FILE_SIZE);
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

struct owner {
	uint32_t time;          /* as in the record; 0 if nobody is known */
	uint8_t net[8];
	uint8_t rgb[3];         /* differs from the canvas if that was since erased */
	uint8_t unused;
};

static void set_owner(uint8_t *owners, const struct record *r)
{
	const uint8_t *p = r->pixel;
	size_t x = p[0] << 4 | p[1] >> 4, y = (p[1] & 0x0f) << 8 | p[2];
	struct owner o = { .time = r->time };
	memcpy(o.net, r->net, sizeof o.net);
	memcpy(o.rgb, p + 3, sizeof o.rgb);
	memcpy(owners + OWNERS_OFF + (y * SIDE + x) * sizeof o, &o, sizeof o);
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

/* Replay whatever the logs have on this canvas. */
static void replay_logs(uint8_t *owners, int dir, uint64_t created)
{
	struct dirent **names;
	int n = scandirat(dir, ".", &names, is_segment, alphasort);
	if (n < 0)
		err(1, "listing logs");
	for (int i = 0; i < n; i++) {           /* oldest first */
		int fd = openat(dir, names[i]->d_name, O_RDONLY | O_CLOEXEC);
		FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
		if (!f)
			err(1, "%s", names[i]->d_name);
		static struct record r[65536];
		size_t got;
		while ((got = fread(r, sizeof *r, 65536, f)))
			for (size_t j = 0; j < got; j++)
				if (r[j].time >= created / 1000000000)
					set_owner(owners, &r[j]);
		if (ferror(f))
			err(1, "%s", names[i]->d_name);
		fclose(f);
		free(names[i]);
	}
	free(names);
}

static uint8_t *open_owners(const char *path, const uint8_t *canvas, int log_dir)
{
	uint64_t created;
	memcpy(&created, canvas + CREATED_OFF, sizeof created);

	struct stat st;
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0 && errno != ENOENT)
		err(1, "%s", path);
	if (fd >= 0) {
		if (fstat(fd, &st))
			err(1, "%s", path);
		if (st.st_size == (off_t)OWNERS_SIZE) {
			uint8_t *m = map_fd(fd, OWNERS_SIZE);
			if (!memcmp(m, &created, sizeof created)) {
				close(fd);
				return m;
			}
			munmap(m, OWNERS_SIZE);
		}
		close(fd);
	}

	warnx("building %s from the logs", path);
	char tmp[4096];
	if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
		errx(1, "path too long");
	fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
	if (fd < 0)
		err(1, "%s", tmp);
	if ((errno = posix_fallocate(fd, 0, OWNERS_SIZE)))
		err(1, "allocating %s", tmp);
	uint8_t *m = map_fd(fd, OWNERS_SIZE);
	memcpy(m, &created, sizeof created);
	replay_logs(m, log_dir, created);
	if (fsync(fd) || rename(tmp, path))
		err(1, "%s", path);
	close(fd);
	return m;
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
 * nothing needs expiring. If all the slots for a network are busy, the one
 * closest to full is sacrificed.
 */
struct slot { uint64_t net, full; };

static int take(struct slot *slots, uint64_t net, uint64_t rate, uint64_t now)
{
	uint64_t interval = 1000000000ull / rate;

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
	if (slots[pick].full - now > (rate - 1) * interval)
		return 0;
	slots[pick].full += interval;
	return 1;
}

static struct range { uint8_t first[16], last[16]; uint32_t asn; } *ranges;
static size_t nranges;

/* Returns 0, or -1 with the old table still in place. */
static int load_asns(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f) {
		warn("%s", path);
		return -1;
	}
	struct range *list = NULL;
	size_t n = 0, room = 0;
	char line[256];
	int bad = 0;
	while (!bad && fgets(line, sizeof line, f)) {
		if (n == room) {
			room = room ? room * 2 : 1 << 17;
			list = reallocarray(list, room, sizeof *list);
			if (!list)
				err(1, "asns");
		}
		char first[64], last[64];
		struct range *r = &list[n];
		bad = sscanf(line, "%63s %63s %u", first, last, &r->asn) != 3 ||
		      inet_pton(AF_INET6, first, r->first) != 1 ||
		      inet_pton(AF_INET6, last, r->last) != 1 ||
		      memcmp(r->first, r->last, 16) > 0 ||
		      (n && memcmp(list[n - 1].last, r->first, 16) >= 0);
		n++;
	}
	if (bad)
		warnx("%s: bad or unsorted line: %s", path, line);
	if (ferror(f)) {
		warnx("%s: read error", path);
		bad = 1;
	}
	fclose(f);
	if (bad) {
		free(list);
		return -1;
	}
	free(ranges);
	ranges = list;
	nranges = n;
	return 0;
}

/* Returns 0 if unknown. */
static uint32_t find_asn(const uint8_t *src)
{
	size_t lo = 0, hi = nranges;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (memcmp(src, ranges[mid].first, 16) < 0)
			hi = mid;
		else if (memcmp(src, ranges[mid].last, 16) > 0)
			lo = mid + 1;
		else
			return ranges[mid].asn;
	}
	return 0;
}

/*
 * Smallest network first, so what it sends over its own limit doesn't eat into
 * those of the larger ones.
 */
static int allow(const uint8_t *src, uint64_t now)
{
	static struct slot slots64[1 << SLOT_BITS], slots48[1 << SLOT_BITS],
		slots32[1 << SLOT_BITS];
	uint64_t net64, net48 = 0;
	uint32_t net32;
	memcpy(&net64, src, 8);
	memcpy(&net48, src, 6);
	memcpy(&net32, src, 4);
	return take(slots64, net64, RATE_64, now) &&
	       take(slots48, net48, RATE_48, now) &&
	       take(slots32, (uint64_t)net32 << 32 | find_asn(src), RATE_32, now);
}

static struct ban { uint8_t net[16]; int bits; } *bans;
static size_t nbans;

/* Returns 0, or -1 with the old bans still in place. */
static int load_bans(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f && errno != ENOENT) {
		warn("%s", path);
		return -1;
	}
	struct ban *list = NULL;
	size_t n = 0;
	char line[256];
	while (f && fgets(line, sizeof line, f)) {
		char net[64];
		struct ban b;
		if (sscanf(line, "%63[^/ \n]/%d", net, &b.bits) != 2 ||
		    inet_pton(AF_INET6, net, b.net) != 1 ||
		    b.bits < 8 || b.bits > 64 || b.bits % 8) {
			warnx("%s: ignoring bad line: %s", path, line);
			continue;
		}
		list = reallocarray(list, n + 1, sizeof *list);
		if (!list)
			err(1, "bans");
		list[n++] = b;
	}
	int bad = f && ferror(f);
	if (f)
		fclose(f);
	if (bad) {
		warnx("%s: read error", path);
		free(list);
		return -1;
	}
	free(bans);
	bans = list;
	nbans = n;
	return 0;
}

static int banned(const uint8_t *src)
{
	for (size_t i = 0; i < nbans; i++)
		if (!memcmp(src, bans[i].net, bans[i].bits / 8))
			return 1;
	return 0;
}

/* Paint a rectangle white, optionally tiled with a small red "ADMIN REMOVED". */
static void erase(uint8_t *canvas, int x0, int y0, int w, int h, int label)
{
	enum { TEXT_W = 65, TEXT_H = 5, TILE_W = TEXT_W + 7, TILE_H = TEXT_H + 4 };
	static const char text[TEXT_H][TEXT_W + 1] = {
		".##..###..#...#.###.#..#.....###..####.#...#..##..#...#.####.###.",
		"#..#.#..#.##.##..#..##.#.....#..#.#....##.##.#..#.#...#.#....#..#",
		"####.#..#.#.#.#..#..#.##.....###..###..#.#.#.#..#.#...#.###..#..#",
		"#..#.#..#.#...#..#..#..#.....#.#..#....#...#.#..#..#.#..#....#..#",
		"#..#.###..#...#.###.#..#.....#..#.####.#...#..##....#...####.###.",
	};
	static const uint8_t white[3] = { 255, 255, 255 }, red[3] = { 0, 0, 255 };

	for (int y = 0; y < h; y++) {
		/* 2 pixels of margin; every other line is shifted by half a tile */
		int ty = (y + TILE_H - 2) % TILE_H;
		int shift = (y + TILE_H - 2) / TILE_H % 2 ? TILE_W - 2 : TILE_W / 2 - 2;
		uint8_t *p = canvas + PIXELS_OFF + ((y0 + y) * SIDE + x0) * 3;
		for (int x = 0; x < w; x++, p += 3) {
			int tx = (x + shift) % TILE_W;
			int ink = label && ty < TEXT_H && tx < TEXT_W && text[ty][tx] == '#';
			memcpy(p, ink ? red : white, 3);
		}
	}
	__atomic_fetch_add((uint64_t *)(canvas + CHANGES_OFF), 1, __ATOMIC_RELEASE);
}

static int open_control(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof a.sun_path)
		errx(1, "path too long");
	strcpy(a.sun_path, path);
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (s < 0)
		err(1, "control socket");
	unlink(path);
	umask(0177);                    /* only our own user may connect */
	if (bind(s, (struct sockaddr *)&a, sizeof a))
		err(1, "%s", path);
	umask(022);
	return s;
}

/*
 * One command per datagram, answered with "ok" or "error":
 *   bans                 read the ban list again
 *   asns                 read the AS table again
 *   white X Y W H        paint a rectangle white
 *   removed X Y W H      same, with text saying ADMIN REMOVED
 */
static void control(int s, uint8_t *canvas, const char *bans_path, const char *asns_path)
{
	char buf[128], verb[16];
	struct sockaddr_un from;
	socklen_t len = sizeof from;
	ssize_t n = recvfrom(s, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &len);
	if (n < 0)
		return;
	buf[n] = 0;

	int x, y, w, h, ok = 0;
	if (!strcmp(buf, "bans")) {
		ok = !load_bans(bans_path);
	} else if (!strcmp(buf, "asns")) {
		ok = !load_asns(asns_path);
	} else if (sscanf(buf, "%15s %d %d %d %d", verb, &x, &y, &w, &h) == 5 &&
		   (!strcmp(verb, "white") || !strcmp(verb, "removed")) &&
		   x >= 0 && y >= 0 && w > 0 && h > 0 &&
		   x < SIDE && y < SIDE && w <= SIDE - x && h <= SIDE - y) {
		erase(canvas, x, y, w, h, verb[0] == 'r');
		ok = 1;
	}
	warnx("admin: %s: %s", buf, ok ? "ok" : "error");
	const char *reply = ok ? "ok" : "error";
	sendto(s, reply, strlen(reply), 0, (struct sockaddr *)&from, len);
}

int main(int argc, char **argv)
{
	struct in6_addr prefix;
	if (argc != 8 || inet_pton(AF_INET6, argv[2], &prefix) != 1)
		errx(2, "usage: pingplaced CANVAS.bmp PREFIX LOG_DIR OWNERS BANS CONTROL ASNS");

	uint8_t *canvas = open_canvas(argv[1]);
	int log_dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (log_dir < 0)
		err(1, "%s", argv[3]);
	uint8_t *owners = open_owners(argv[4], canvas, log_dir);
	if (load_bans(argv[5]))
		errx(1, "can't start without the ban list");
	if (load_asns(argv[7]))
		warnx("no AS table, limiting whole /32s");
	int s = open_socket();
	drop_caps();
	int ctl_sock = open_control(argv[6]);

	static struct mmsghdr msgs[BATCH];
	static struct sockaddr_in6 from[BATCH];
	static union {
		struct cmsghdr align;
		char buf[CMSG_SPACE(sizeof(struct in6_pktinfo))];
	} ctl[BATCH];
	static struct record records[BATCH];

	for (;;) {
		struct pollfd fds[] = {
			{ .fd = s, .events = POLLIN },
			{ .fd = ctl_sock, .events = POLLIN },
		};
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		if (fds[1].revents)
			control(ctl_sock, canvas, argv[5], argv[7]);
		if (!fds[0].revents)
			continue;

		for (int i = 0; i < BATCH; i++) {
			msgs[i].msg_hdr = (struct msghdr){
				.msg_name = &from[i],
				.msg_namelen = sizeof from[i],
				.msg_control = ctl[i].buf,
				.msg_controllen = sizeof ctl[i].buf,
			};
		}
		int n = recvmmsg(s, msgs, BATCH, MSG_DONTWAIT, NULL);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			err(1, "recvmmsg");
		}
		uint64_t now = now_ns();
		time_t wall = time(NULL);
		size_t changed = 0, pings = 0;
		for (int i = 0; i < n; i++) {
			struct cmsghdr *c = CMSG_FIRSTHDR(&msgs[i].msg_hdr);
			if (!c || c->cmsg_level != IPPROTO_IPV6 || c->cmsg_type != IPV6_PKTINFO)
				continue;
			struct in6_pktinfo pi;
			memcpy(&pi, CMSG_DATA(c), sizeof pi);
			const uint8_t *a = pi.ipi6_addr.s6_addr;
			if (memcmp(a, prefix.s6_addr, 8) || (a[8] ^ prefix.s6_addr[8]) & 0xf0)
				continue;
			pings++;
			/* Bans first, so the banned don't use up their neighbours' limits. */
			if (banned(from[i].sin6_addr.s6_addr))
				continue;
			if (!allow(from[i].sin6_addr.s6_addr, now))
				continue;
			if (draw(canvas, a)) {
				fill_record(&records[changed], wall, from[i].sin6_addr.s6_addr, a);
				set_owner(owners, &records[changed++]);
			}
		}
		__atomic_fetch_add((uint64_t *)(canvas + PINGS_OFF), pings, __ATOMIC_RELAXED);
		if (changed)
			write_log(log_dir, records, changed * sizeof *records, wall);
	}
}
