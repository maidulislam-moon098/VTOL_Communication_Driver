// SPDX-License-Identifier: GPL-2.0
/*
 * chaos_relay - a bad serial cable for testing.
 *
 * Creates two pseudo-terminals A and B and relays bytes between their
 * masters in both directions, applying impairments on the way:
 *
 *   tellinkattach <-> ptsA | master A <-[chaos]-> master B | ptsB <-> tellinkattach
 *
 *   chaos_relay -A /tmp/ptyA -B /tmp/ptyB [options]
 *     -A path   symlink to pty A's slave (like socat link=)
 *     -B path   symlink to pty B's slave
 *     -e ber    bit-error rate per bit (e.g. 1e-4)
 *     -p prob   probability to drop each byte
 *     -g prob   probability to insert a random byte after each byte
 *     -D ms     one-way delay in milliseconds
 *     -r baud   emulate line speed (8N1: baud/10 bytes per second); 0 = unlimited
 *     -s seed   RNG seed (default: time)
 *     -v sec    print stats every <sec> seconds
 *
 * Stats are printed to stderr on exit (SIGINT/SIGTERM).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CHUNK	512
#define QLEN	1024

struct pending {
	uint64_t due_us;	/* earliest time it may go out (delay) */
	size_t len;
	size_t off;		/* bytes already written */
	uint8_t data[CHUNK * 3];	/* room for inserted garbage */
};

struct dir {
	const char *name;
	int in;			/* master fd we read from */
	int out;		/* master fd we write to */
	struct pending q[QLEN];
	size_t head, tail, count;
	uint64_t line_free_us;	/* rate emulation: line busy until then */
	int blocked;		/* last write hit EAGAIN */

	uint64_t bytes_in, bytes_out, dropped, flipped, inserted, overflow;
};

static struct {
	double ber, p_drop, p_garbage;
	uint64_t delay_us;
	unsigned long baud;
	unsigned int stats_every;
} cfg;

static struct dir dirs[2];
static volatile sig_atomic_t g_stop;
static uint64_t rng_state;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* xorshift64*: fast, good enough for fault injection, reproducible by seed. */
static uint64_t rnd64(void)
{
	rng_state ^= rng_state >> 12;
	rng_state ^= rng_state << 25;
	rng_state ^= rng_state >> 27;
	return rng_state * 2685821657736338717ULL;
}

static double rnd01(void)
{
	return (double)(rnd64() >> 11) / (double)(1ULL << 53);
}

static int open_pty(const char *link, int *master_out, int *slave_out)
{
	struct termios tio;
	const char *name;
	int m, s;

	m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) {
		perror("posix_openpt");
		return -1;
	}
	name = ptsname(m);
	if (!name) {
		perror("ptsname");
		return -1;
	}

	/*
	 * Keep the slave open ourselves: if no one holds it, read() on the
	 * master returns EIO while tellinkattach is restarting.
	 */
	s = open(name, O_RDWR | O_NOCTTY);
	if (s < 0) {
		perror(name);
		return -1;
	}

	/* Raw on both sides so the default n_tty never echoes or edits bytes. */
	if (tcgetattr(s, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(s, TCSANOW, &tio);
	}
	if (tcgetattr(m, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(m, TCSANOW, &tio);
	}

	if (link) {
		unlink(link);
		if (symlink(name, link) < 0) {
			perror(link);
			return -1;
		}
	}
	fprintf(stderr, "chaos_relay: %s%s%s\n", name, link ? " <- " : "",
		link ? link : "");
	*master_out = m;
	*slave_out = s;
	return 0;
}

/* Read what is available on d->in, impair it, and queue it. */
static void dir_read(struct dir *d)
{
	uint8_t buf[CHUNK];
	struct pending *p;
	ssize_t n;
	ssize_t i;
	int bit;

	if (d->count == QLEN) {
		/* Queue full: leave data in the kernel; POLLIN is off anyway. */
		return;
	}
	n = read(d->in, buf, sizeof(buf));
	if (n <= 0) {
		if (n < 0 && errno != EAGAIN && errno != EINTR && errno != EIO)
			perror("read");
		return;
	}
	d->bytes_in += (uint64_t)n;

	p = &d->q[d->tail];
	p->len = 0;
	p->off = 0;
	p->due_us = now_us() + cfg.delay_us;

	for (i = 0; i < n; i++) {
		uint8_t c = buf[i];

		if (cfg.p_drop > 0 && rnd01() < cfg.p_drop) {
			d->dropped++;
			continue;
		}
		if (cfg.ber > 0) {
			for (bit = 0; bit < 8; bit++) {
				if (rnd01() < cfg.ber) {
					c ^= (uint8_t)(1u << bit);
					d->flipped++;
				}
			}
		}
		p->data[p->len++] = c;
		if (cfg.p_garbage > 0 && rnd01() < cfg.p_garbage) {
			p->data[p->len++] = (uint8_t)rnd64();
			d->inserted++;
		}
	}
	if (p->len == 0)
		return;
	d->tail = (d->tail + 1) % QLEN;
	d->count++;
}

/* Byte time on the emulated line, in microseconds. */
static uint64_t byte_us(void)
{
	return cfg.baud ? 10000000ull / cfg.baud : 0;
}

/* Write due data to d->out, respecting delay and line rate. */
static void dir_write(struct dir *d, uint64_t now)
{
	while (d->count) {
		struct pending *p = &d->q[d->head];
		size_t n = p->len - p->off;
		ssize_t w;

		if (now < p->due_us)
			return;
		if (cfg.baud) {
			/* Send at most ~2 ms worth of bytes per step. */
			size_t burst = cfg.baud / 10 / 500;

			if (now < d->line_free_us)
				return;
			if (burst < 1)
				burst = 1;
			if (n > burst)
				n = burst;
		}

		w = write(d->out, p->data + p->off, n);
		if (w < 0) {
			if (errno == EAGAIN) {
				d->blocked = 1;
				return;
			}
			if (errno != EINTR && errno != EIO)
				perror("write");
			/* EIO: nobody on the other side yet, drop the chunk. */
			w = (ssize_t)n;
		}
		d->blocked = 0;
		d->bytes_out += (uint64_t)w;
		p->off += (size_t)w;
		if (cfg.baud) {
			if (d->line_free_us < now)
				d->line_free_us = now;
			d->line_free_us += (uint64_t)w * byte_us();
		}
		if (p->off == p->len) {
			d->head = (d->head + 1) % QLEN;
			d->count--;
		}
		if (cfg.baud)
			return;	/* re-evaluate the rate next loop */
	}
}

/* When must we wake up next for this direction? UINT64_MAX = no deadline. */
static uint64_t dir_deadline(const struct dir *d)
{
	uint64_t t;

	if (!d->count || d->blocked)
		return UINT64_MAX;
	t = d->q[d->head].due_us;
	if (cfg.baud && d->line_free_us > t)
		t = d->line_free_us;
	return t;
}

static void print_stats(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		const struct dir *d = &dirs[i];

		fprintf(stderr,
			"chaos_relay %s: in=%llu out=%llu dropped=%llu flipped_bits=%llu inserted=%llu queued=%zu\n",
			d->name, (unsigned long long)d->bytes_in,
			(unsigned long long)d->bytes_out,
			(unsigned long long)d->dropped,
			(unsigned long long)d->flipped,
			(unsigned long long)d->inserted, d->count);
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s -A linkA -B linkB [-e ber] [-p drop] [-g garbage] [-D ms] [-r baud] [-s seed] [-v sec]\n",
		prog);
	exit(2);
}

int main(int argc, char **argv)
{
	const char *link_a = NULL, *link_b = NULL;
	int ma, sa_fd, mb, sb_fd, opt;
	uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32);
	uint64_t next_stats = 0;
	struct sigaction sa;

	while ((opt = getopt(argc, argv, "A:B:e:p:g:D:r:s:v:h")) != -1) {
		switch (opt) {
		case 'A': link_a = optarg; break;
		case 'B': link_b = optarg; break;
		case 'e': cfg.ber = strtod(optarg, NULL); break;
		case 'p': cfg.p_drop = strtod(optarg, NULL); break;
		case 'g': cfg.p_garbage = strtod(optarg, NULL); break;
		case 'D': cfg.delay_us = strtoull(optarg, NULL, 10) * 1000u; break;
		case 'r': cfg.baud = strtoul(optarg, NULL, 10); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'v': cfg.stats_every = (unsigned int)strtoul(optarg, NULL, 10); break;
		default: usage(argv[0]);
		}
	}
	if (!link_a || !link_b)
		usage(argv[0]);
	rng_state = seed ? seed : 1;
	fprintf(stderr,
		"chaos_relay: ber=%g drop=%g garbage=%g delay=%llums baud=%lu seed=0x%llx\n",
		cfg.ber, cfg.p_drop, cfg.p_garbage,
		(unsigned long long)(cfg.delay_us / 1000), cfg.baud,
		(unsigned long long)seed);

	if (open_pty(link_a, &ma, &sa_fd) < 0 || open_pty(link_b, &mb, &sb_fd) < 0)
		return 1;

	dirs[0].name = "A->B";
	dirs[0].in = ma;
	dirs[0].out = mb;
	dirs[1].name = "B->A";
	dirs[1].in = mb;
	dirs[1].out = ma;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (cfg.stats_every)
		next_stats = now_us() + cfg.stats_every * 1000000ull;

	while (!g_stop) {
		struct pollfd pfd[2];
		uint64_t now = now_us(), deadline = UINT64_MAX;
		int timeout_ms, i;

		/* One pollfd per master: POLLIN for its outgoing dir, POLLOUT for incoming. */
		pfd[0].fd = ma;
		pfd[1].fd = mb;
		pfd[0].events = pfd[1].events = 0;
		if (dirs[0].count < QLEN)
			pfd[0].events |= POLLIN;
		if (dirs[1].count < QLEN)
			pfd[1].events |= POLLIN;
		if (dirs[0].blocked)
			pfd[1].events |= POLLOUT;
		if (dirs[1].blocked)
			pfd[0].events |= POLLOUT;

		for (i = 0; i < 2; i++) {
			uint64_t t = dir_deadline(&dirs[i]);

			if (t < deadline)
				deadline = t;
		}
		if (next_stats && next_stats < deadline)
			deadline = next_stats;
		if (deadline == UINT64_MAX)
			timeout_ms = -1;
		else if (deadline <= now)
			timeout_ms = 0;
		else
			timeout_ms = (int)((deadline - now + 999) / 1000);

		if (poll(pfd, 2, timeout_ms) < 0 && errno != EINTR) {
			perror("poll");
			break;
		}

		if (pfd[0].revents & POLLIN)
			dir_read(&dirs[0]);
		if (pfd[1].revents & POLLIN)
			dir_read(&dirs[1]);
		if (pfd[1].revents & POLLOUT)
			dirs[0].blocked = 0;
		if (pfd[0].revents & POLLOUT)
			dirs[1].blocked = 0;

		now = now_us();
		dir_write(&dirs[0], now);
		dir_write(&dirs[1], now);

		if (next_stats && now >= next_stats) {
			print_stats();
			next_stats = now + cfg.stats_every * 1000000ull;
		}
	}

	print_stats();
	if (link_a)
		unlink(link_a);
	if (link_b)
		unlink(link_b);
	close(sa_fd);
	close(sb_fd);
	close(ma);
	close(mb);
	return 0;
}
