// SPDX-License-Identifier: GPL-2.0
/*
 * tellinkattach - attach the TelLink line discipline to a tty (like slattach).
 *
 *   tellinkattach [-s baud] [-c] [-q] /dev/ttyX
 *
 * Opens the tty, puts it in raw mode at the given baud rate, switches the
 * line discipline to N_DEVELOPMENT (tellink.ko), prints the new interface
 * name (e.g. "tel0") on stdout, and then waits. The ldisc stays attached
 * only while this fd is open: on SIGINT/SIGTERM we restore N_TTY and the
 * original termios, and the kernel removes the interface.
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <linux/sockios.h>
#include <linux/tty.h>

#ifndef N_DEVELOPMENT
#define N_DEVELOPMENT 29	/* older uapi headers lack it */
#endif

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

struct baud_map {
	unsigned long baud;
	speed_t code;
};

static const struct baud_map bauds[] = {
	{ 9600, B9600 },	{ 19200, B19200 },	{ 38400, B38400 },
	{ 57600, B57600 },	{ 115200, B115200 },	{ 230400, B230400 },
	{ 460800, B460800 },	{ 500000, B500000 },	{ 921600, B921600 },
	{ 1000000, B1000000 },	{ 1500000, B1500000 },	{ 2000000, B2000000 },
	{ 3000000, B3000000 },	{ 4000000, B4000000 },
};

static int baud_to_speed(unsigned long baud, speed_t *out)
{
	size_t i;

	for (i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
		if (bauds[i].baud == baud) {
			*out = bauds[i].code;
			return 0;
		}
	}
	return -1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-s baud] [-c] [-q] <tty>\n"
		"  -s baud  line speed (default 115200)\n"
		"  -c       enable RTS/CTS hardware flow control\n"
		"  -q       quiet: print only the interface name\n",
		prog);
	exit(2);
}

int main(int argc, char **argv)
{
	unsigned long baud = 115200;
	int rtscts = 0, quiet = 0, opt, fd, ldisc;
	struct termios orig, tio;
	struct sigaction sa;
	char ifname[IFNAMSIZ] = "";
	speed_t speed;
	const char *path;

	while ((opt = getopt(argc, argv, "s:cqh")) != -1) {
		switch (opt) {
		case 's':
			baud = strtoul(optarg, NULL, 10);
			break;
		case 'c':
			rtscts = 1;
			break;
		case 'q':
			quiet = 1;
			break;
		default:
			usage(argv[0]);
		}
	}
	if (optind != argc - 1)
		usage(argv[0]);
	path = argv[optind];

	if (baud_to_speed(baud, &speed) < 0) {
		fprintf(stderr, "unsupported baud rate %lu\n", baud);
		return 1;
	}

	/* O_NOCTTY: don't make it our controlling terminal. */
	fd = open(path, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}

	if (tcgetattr(fd, &orig) < 0) {
		perror("tcgetattr");
		return 1;
	}

	/*
	 * Raw 8N1: no echo, no line editing, no CR/LF translation, no signals
	 * from special characters. All 256 byte values must pass through
	 * unchanged, or 0xC0/0xDB framing would break.
	 */
	tio = orig;
	cfmakeraw(&tio);
	tio.c_cflag |= CLOCAL | CREAD;	/* ignore modem lines, enable RX */
	if (rtscts)
		tio.c_cflag |= CRTSCTS;
	else
		tio.c_cflag &= ~CRTSCTS;
	tio.c_cc[VMIN] = 1;
	tio.c_cc[VTIME] = 0;
	cfsetispeed(&tio, speed);
	cfsetospeed(&tio, speed);
	if (tcsetattr(fd, TCSANOW, &tio) < 0) {
		perror("tcsetattr");
		return 1;
	}

	ldisc = N_DEVELOPMENT;
	if (ioctl(fd, TIOCSETD, &ldisc) < 0) {
		fprintf(stderr, "TIOCSETD(%d): %s (is tellink.ko loaded? are you root?)\n",
			ldisc, strerror(errno));
		tcsetattr(fd, TCSANOW, &orig);
		return 1;
	}

	if (ioctl(fd, SIOCGIFNAME, ifname) < 0) {
		perror("SIOCGIFNAME");
		strcpy(ifname, "?");
	}

	if (quiet)
		printf("%s\n", ifname);
	else
		printf("%s attached to %s at %lu baud%s\n", ifname, path, baud,
		       rtscts ? " (rtscts)" : "");
	fflush(stdout);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	/* Keep the fd open; the ldisc lives as long as it does. */
	while (!g_stop)
		pause();

	ldisc = N_TTY;
	if (ioctl(fd, TIOCSETD, &ldisc) < 0)
		perror("TIOCSETD(N_TTY)");	/* close() detaches anyway */
	tcsetattr(fd, TCSANOW, &orig);
	close(fd);
	if (!quiet)
		fprintf(stderr, "%s detached\n", ifname);
	return 0;
}
