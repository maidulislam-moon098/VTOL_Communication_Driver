// SPDX-License-Identifier: GPL-2.0
/*
 * test_frame.c - user-space unit tests for common/tl_frame.c
 *
 * Build and run:  make -C tests && ./tests/test_frame [seed]
 * Built with -fsanitize=address,undefined by default.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_frame.h"

static int g_failures;
static int g_checks;

#define CHECK(cond) do {						\
	g_checks++;							\
	if (!(cond)) {							\
		g_failures++;						\
		fprintf(stderr, "%s:%d: CHECK failed: %s\n",		\
			__FILE__, __LINE__, #cond);			\
	}								\
} while (0)

/* Small deterministic PRNG (xorshift32) so failures are reproducible. */
static u32 g_rng = 0x12345678;

static u32 rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}

static u32 rnd_range(u32 n)	/* 0 .. n-1 */
{
	return n ? rnd() % n : 0;
}

/* Payloads biased to contain many END/ESC bytes, which exercise stuffing. */
static void rnd_payload(u8 *p, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		switch (rnd_range(8)) {
		case 0:
			p[i] = TL_END;
			break;
		case 1:
			p[i] = TL_ESC;
			break;
		default:
			p[i] = (u8)rnd();
		}
	}
}

/* ------------------------------------------------------- packet collector */

#define MAX_COLLECT 4096

struct collected {
	u8 type;
	u8 seq;
	size_t len;
	u8 data[TL_MAX_PAYLOAD];
};

struct collector {
	struct collected *pkts;
	size_t npkts;
	size_t events[TL_EV_BAD_VERSION + 1];
};

static void collector_cb(void *ctx, enum tl_event ev, const struct tl_packet *pkt)
{
	struct collector *c = ctx;

	c->events[ev]++;
	if (ev == TL_EV_FRAME && c->npkts < MAX_COLLECT) {
		struct collected *dst = &c->pkts[c->npkts++];

		dst->type = pkt->type;
		dst->seq = pkt->seq;
		dst->len = pkt->len;
		memcpy(dst->data, pkt->payload, pkt->len);
	}
}

static struct collector *collector_new(void)
{
	struct collector *c = calloc(1, sizeof(*c));

	c->pkts = calloc(MAX_COLLECT, sizeof(*c->pkts));
	return c;
}

static void collector_free(struct collector *c)
{
	free(c->pkts);
	free(c);
}

/* Fresh decoder with the given capacity (payload bytes). */
static u8 g_rbuf[TL_DECODE_BUF(TL_MAX_PAYLOAD)];

static void dec_init(struct tl_decoder *d, size_t max_payload)
{
	tl_decoder_init(d, g_rbuf, TL_DECODE_BUF(max_payload));
}

/* Stuff an arbitrary raw body (hdr..crc) into a frame, for crafted inputs. */
static size_t stuff_raw(u8 *out, const u8 *body, size_t n)
{
	size_t pos = 0, i;

	out[pos++] = TL_END;
	for (i = 0; i < n; i++) {
		if (body[i] == TL_END) {
			out[pos++] = TL_ESC;
			out[pos++] = TL_ESC_END;
		} else if (body[i] == TL_ESC) {
			out[pos++] = TL_ESC;
			out[pos++] = TL_ESC_ESC;
		} else {
			out[pos++] = body[i];
		}
	}
	out[pos++] = TL_END;
	return pos;
}

/* Build hdr|seq|payload|crc with an explicit version, for crafted inputs. */
static size_t make_body(u8 *body, u8 version, u8 type, u8 seq,
			const u8 *payload, size_t len)
{
	u16 crc;

	body[0] = (u8)((version << 4) | type);
	body[1] = seq;
	memcpy(body + 2, payload, len);
	crc = tl_crc16(TL_CRC_INIT, body, len + 2);
	body[len + 2] = (u8)(crc >> 8);
	body[len + 3] = (u8)crc;
	return len + 4;
}

/* ------------------------------------------------------------------ tests */

static void test_crc_vector(void)
{
	const u8 check[] = "123456789";

	CHECK(tl_crc16(TL_CRC_INIT, check, 9) == 0x29B1);
	/* Chaining must equal one-shot. */
	CHECK(tl_crc16(tl_crc16(TL_CRC_INIT, check, 4), check + 4, 5) == 0x29B1);
	CHECK(tl_crc16(TL_CRC_INIT, NULL, 0) == TL_CRC_INIT);
}

static void test_known_encoding(void)
{
	const u8 payload[] = { 0x45, TL_END, 0x00, TL_ESC, 0x7F };
	u8 out[64], expect[64];
	u8 body[16];
	size_t n, e = 0;
	u16 crc;

	body[0] = 0x10;		/* version 1, type DATA */
	body[1] = 7;		/* seq */
	memcpy(body + 2, payload, sizeof(payload));
	crc = tl_crc16(TL_CRC_INIT, body, 2 + sizeof(payload));

	expect[e++] = TL_END;
	expect[e++] = 0x10;
	expect[e++] = 7;
	expect[e++] = 0x45;
	expect[e++] = TL_ESC;
	expect[e++] = TL_ESC_END;
	expect[e++] = 0x00;
	expect[e++] = TL_ESC;
	expect[e++] = TL_ESC_ESC;
	expect[e++] = 0x7F;
	/* CRC bytes are stuffed too, if needed. */
	{
		const u8 cb[2] = { (u8)(crc >> 8), (u8)crc };
		int k;

		for (k = 0; k < 2; k++) {
			if (cb[k] == TL_END) {
				expect[e++] = TL_ESC;
				expect[e++] = TL_ESC_END;
			} else if (cb[k] == TL_ESC) {
				expect[e++] = TL_ESC;
				expect[e++] = TL_ESC_ESC;
			} else {
				expect[e++] = cb[k];
			}
		}
	}
	expect[e++] = TL_END;

	n = tl_encode(out, sizeof(out), TL_TYPE_DATA, 7, payload, sizeof(payload));
	CHECK(n == e);
	CHECK(memcmp(out, expect, e) == 0);

	/* Exactly one END at each end, none in between. */
	CHECK(out[0] == TL_END && out[n - 1] == TL_END);
	CHECK(memchr(out + 1, TL_END, n - 2) == NULL);
}

static void test_encode_limits(void)
{
	static u8 big[TL_MAX_PAYLOAD + 1];
	static u8 out[TL_ENCODED_MAX(TL_MAX_PAYLOAD + 1)];
	u8 tiny[5];

	/* Too large payload. */
	CHECK(tl_encode(out, sizeof(out), 0, 0, big, TL_MAX_PAYLOAD + 1) == 0);
	/* Type must fit in 4 bits. */
	CHECK(tl_encode(out, sizeof(out), 0x10, 0, big, 1) == 0);
	/* Output too small: 2 END + 4 bytes > 5. */
	CHECK(tl_encode(tiny, sizeof(tiny), 0, 0, NULL, 0) == 0);
	/* Exact fit works: zero-length payload = 6 bytes if no stuffing. */
	{
		u8 six[6];
		size_t n = tl_encode(six, sizeof(six), 0, 1, NULL, 0);
		/* CRC could need stuffing; accept 0 only in that case. */
		CHECK(n == 6 || n == 0);
	}
	/* Worst case (all END) fits TL_ENCODED_MAX. */
	memset(big, TL_END, TL_MAX_PAYLOAD);
	CHECK(tl_encode(out, TL_ENCODED_MAX(TL_MAX_PAYLOAD), 0, TL_END, big,
			TL_MAX_PAYLOAD) != 0);
}

static void test_roundtrip_random(void)
{
	static u8 payload[TL_MAX_PAYLOAD];
	static u8 enc[TL_ENCODED_MAX(TL_MAX_PAYLOAD)];
	struct tl_decoder d;
	int i;

	dec_init(&d, TL_MAX_PAYLOAD);
	for (i = 0; i < 2000; i++) {
		size_t len = rnd_range(TL_MAX_PAYLOAD + 1);
		u8 seq = (u8)rnd();
		u8 type = (u8)rnd_range(16);
		struct collector *c = collector_new();
		size_t n;

		rnd_payload(payload, len);
		n = tl_encode(enc, sizeof(enc), type, seq, payload, len);
		CHECK(n > 0);
		tl_decode(&d, enc, n, collector_cb, c);

		CHECK(c->npkts == 1);
		if (c->npkts == 1) {
			CHECK(c->pkts[0].type == type);
			CHECK(c->pkts[0].seq == seq);
			CHECK(c->pkts[0].len == len);
			CHECK(memcmp(c->pkts[0].data, payload, len) == 0);
		}
		collector_free(c);
	}
	CHECK(d.stats.frames == 2000);
	CHECK(d.stats.crc_errors == 0);
}

/* Build a stream of frames, return encoded length and remember payloads. */
#define STREAM_FRAMES 200
struct stream {
	u8 *buf;
	size_t len;
	size_t plen[STREAM_FRAMES];
	u8 payload[STREAM_FRAMES][300];
};

static void stream_build(struct stream *s, int garbage)
{
	int i;

	s->buf = malloc(STREAM_FRAMES * (TL_ENCODED_MAX(300) + 64));
	s->len = 0;
	for (i = 0; i < STREAM_FRAMES; i++) {
		if (garbage) {
			size_t g = rnd_range(40), k;

			for (k = 0; k < g; k++)
				s->buf[s->len++] = (u8)rnd();
		}
		s->plen[i] = 1 + rnd_range(300);
		rnd_payload(s->payload[i], s->plen[i]);
		s->len += tl_encode(s->buf + s->len, TL_ENCODED_MAX(300),
				    TL_TYPE_DATA, (u8)i, s->payload[i], s->plen[i]);
	}
}

/* All frames of @s must appear in @c in order (extra frames allowed). */
static size_t stream_match(const struct stream *s, const struct collector *c)
{
	size_t want = 0, k;

	for (k = 0; k < c->npkts && want < STREAM_FRAMES; k++) {
		const struct collected *p = &c->pkts[k];

		if (p->seq == (u8)want && p->len == s->plen[want] &&
		    memcmp(p->data, s->payload[want], p->len) == 0)
			want++;
	}
	return want;
}

static void test_chunked_stream(void)
{
	struct stream *s = calloc(1, sizeof(*s));
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t pos = 0;

	stream_build(s, 0);
	dec_init(&d, 300);
	while (pos < s->len) {
		size_t chunk = 1 + rnd_range(64);

		if (chunk > s->len - pos)
			chunk = s->len - pos;
		tl_decode(&d, s->buf + pos, chunk, collector_cb, c);
		pos += chunk;
	}
	CHECK(c->npkts == STREAM_FRAMES);
	CHECK(stream_match(s, c) == STREAM_FRAMES);
	CHECK(d.stats.crc_errors == 0 && d.stats.runts == 0);

	free(s->buf);
	free(s);
	collector_free(c);
}

static void test_garbage_between_frames(void)
{
	struct stream *s = calloc(1, sizeof(*s));
	struct collector *c = collector_new();
	struct tl_decoder d;

	stream_build(s, 1);
	dec_init(&d, 300);
	tl_decode(&d, s->buf, s->len, collector_cb, c);

	/* Every real frame survives: garbage is always closed by a frame's END. */
	CHECK(stream_match(s, c) == STREAM_FRAMES);
	/* Garbage must show up as errors, not as frames (allow rare CRC luck). */
	CHECK(c->npkts <= STREAM_FRAMES + 1);
	printf("  garbage: frames=%u crc=%u runt=%u oversize=%u bad_esc=%u bad_ver=%u\n",
	       d.stats.frames, d.stats.crc_errors, d.stats.runts,
	       d.stats.oversize, d.stats.bad_escapes, d.stats.bad_versions);

	free(s->buf);
	free(s);
	collector_free(c);
}

static void test_leading_garbage_hunt(void)
{
	/* Decoder starts in HUNT: garbage before the first END is silently ignored. */
	u8 buf[64] = { 0x01, 0x02, TL_ESC, 0x99, 0x45 };
	const u8 p[] = { 0x45, 0x00 };
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n;

	n = 5 + tl_encode(buf + 5, sizeof(buf) - 5, 0, 1, p, sizeof(p));
	dec_init(&d, 100);
	tl_decode(&d, buf, n, collector_cb, c);
	CHECK(c->npkts == 1);
	CHECK(d.stats.crc_errors == 0 && d.stats.bad_escapes == 0 && d.stats.runts == 0);
	collector_free(c);
}

static void test_oversize(void)
{
	static u8 big[200], enc[TL_ENCODED_MAX(200) * 2];
	const u8 small[] = { 0x45, 1, 2, 3 };
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n;

	rnd_payload(big, sizeof(big));
	n = tl_encode(enc, sizeof(enc), 0, 1, big, sizeof(big));
	n += tl_encode(enc + n, sizeof(enc) - n, 0, 2, small, sizeof(small));

	dec_init(&d, 100);	/* capacity smaller than the first frame */
	tl_decode(&d, enc, n, collector_cb, c);
	CHECK(d.stats.oversize == 1);
	CHECK(c->npkts == 1);
	CHECK(c->npkts == 1 && c->pkts[0].seq == 2 && c->pkts[0].len == sizeof(small));

	/* Boundary: payload == capacity is accepted. */
	c->npkts = 0;
	n = tl_encode(enc, sizeof(enc), 0, 3, big, 100);
	tl_decode(&d, enc, n, collector_cb, c);
	CHECK(c->npkts == 1 && c->pkts[0].len == 100);
	collector_free(c);
}

static void test_single_bit_flips(void)
{
	/* Flip every bit of the unstuffed body: the CRC must reject all of them. */
	u8 payload[64], body[80], enc[200];
	struct tl_decoder d;
	size_t blen, bit, n;
	u32 accepted = 0;

	rnd_payload(payload, sizeof(payload));
	blen = make_body(body, TL_VERSION, TL_TYPE_DATA, 42, payload, sizeof(payload));

	dec_init(&d, 100);
	for (bit = 0; bit < blen * 8; bit++) {
		struct collector *c = collector_new();

		body[bit / 8] ^= (u8)(1u << (bit % 8));
		n = stuff_raw(enc, body, blen);
		tl_decode(&d, enc, n, collector_cb, c);
		accepted += (u32)c->npkts;
		body[bit / 8] ^= (u8)(1u << (bit % 8));
		collector_free(c);
	}
	CHECK(accepted == 0);
	CHECK(d.stats.crc_errors == blen * 8);
}

static void test_wire_bit_flips(void)
{
	/*
	 * Flip every bit of the encoded (stuffed) frame. Framing may break in
	 * many ways, but no corrupted payload may ever be delivered.
	 */
	u8 payload[48], enc[200], tail[200];
	const u8 probe[] = { 0x45, 0xAA };
	size_t n, tn, bit;
	u32 bad = 0, ok_after = 0;

	rnd_payload(payload, sizeof(payload));
	n = tl_encode(enc, sizeof(enc), 0, 9, payload, sizeof(payload));
	tn = tl_encode(tail, sizeof(tail), 0, 10, probe, sizeof(probe));

	for (bit = 0; bit < n * 8; bit++) {
		struct collector *c = collector_new();
		struct tl_decoder d;
		size_t k;

		dec_init(&d, 100);
		enc[bit / 8] ^= (u8)(1u << (bit % 8));
		tl_decode(&d, enc, n, collector_cb, c);
		tl_decode(&d, tail, tn, collector_cb, c);	/* recovery probe */
		enc[bit / 8] ^= (u8)(1u << (bit % 8));

		for (k = 0; k < c->npkts; k++) {
			const struct collected *p = &c->pkts[k];
			int is_orig = p->seq == 9 && p->len == sizeof(payload) &&
				      !memcmp(p->data, payload, p->len);
			int is_probe = p->seq == 10 && p->len == sizeof(probe) &&
				       !memcmp(p->data, probe, p->len);
			if (!is_orig && !is_probe)
				bad++;
			if (is_probe)
				ok_after++;
		}
		collector_free(c);
	}
	CHECK(bad == 0);
	/* The decoder must always resynchronize on the following frame. */
	CHECK(ok_after == n * 8);
}

static void test_runt_version_empty(void)
{
	u8 buf[64], body[16];
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n;

	dec_init(&d, 100);

	/* Back-to-back ENDs: no events at all. */
	buf[0] = TL_END; buf[1] = TL_END; buf[2] = TL_END;
	tl_decode(&d, buf, 3, collector_cb, c);
	CHECK(c->events[TL_EV_RUNT] == 0 && c->npkts == 0);

	/* Runt: 3 bytes between ENDs. */
	buf[0] = TL_END; buf[1] = 0x10; buf[2] = 0x01; buf[3] = 0x02; buf[4] = TL_END;
	tl_decode(&d, buf, 5, collector_cb, c);
	CHECK(c->events[TL_EV_RUNT] == 1);

	/* Valid CRC but version 2. */
	n = stuff_raw(buf, body, make_body(body, 2, 0, 0, (u8[]){ 0x45 }, 1));
	tl_decode(&d, buf, n, collector_cb, c);
	CHECK(c->events[TL_EV_BAD_VERSION] == 1);
	CHECK(c->npkts == 0);
	collector_free(c);
}

static void test_bad_escape(void)
{
	const u8 p[] = { 0x45, 0x01 };
	u8 buf[64];
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n = 0;

	dec_init(&d, 100);
	/* ESC + junk -> HUNT, then a good frame. */
	buf[n++] = TL_END; buf[n++] = 0x10; buf[n++] = TL_ESC; buf[n++] = 0x55;
	buf[n++] = 0x01;
	n += tl_encode(buf + n, sizeof(buf) - n, 0, 1, p, sizeof(p));
	/* ESC + END -> the END starts the next frame immediately. */
	buf[n++] = 0x10; buf[n++] = TL_ESC;
	n += tl_encode(buf + n, sizeof(buf) - n, 0, 2, p, sizeof(p));

	tl_decode(&d, buf, n, collector_cb, c);
	CHECK(d.stats.bad_escapes == 2);
	CHECK(c->npkts == 2);
	collector_free(c);
}

static void test_lost_end_byte(void)
{
	/* Two frames: drop the first's trailing END; the second's leading END saves both. */
	const u8 a[] = { 0x45, 1, 2 }, b[] = { 0x45, 3, 4 };
	u8 buf[64];
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n;

	n = tl_encode(buf, sizeof(buf), 0, 1, a, sizeof(a));
	n--;	/* drop trailing END */
	n += tl_encode(buf + n, sizeof(buf) - n, 0, 2, b, sizeof(b));

	dec_init(&d, 100);
	tl_decode(&d, buf, n, collector_cb, c);
	CHECK(c->npkts == 2);
	collector_free(c);
}

static void test_line_error(void)
{
	const u8 p[] = { 0x45, 9 };
	u8 buf[32];
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t n, half;

	n = tl_encode(buf, sizeof(buf), 0, 1, p, sizeof(p));
	half = n / 2;

	dec_init(&d, 100);
	tl_decode(&d, buf, half, collector_cb, c);
	tl_decoder_line_error(&d);	/* UART flagged a byte mid-frame */
	tl_decode(&d, buf + half, n - half, collector_cb, c);
	CHECK(c->npkts == 0);
	CHECK(d.stats.line_errors == 1);

	/* The next frame decodes normally. */
	tl_decode(&d, buf, n, collector_cb, c);
	CHECK(c->npkts == 1);
	collector_free(c);
}

static void test_random_garbage_only(void)
{
	/* Pure noise must never crash and should almost never yield frames. */
	static u8 noise[1 << 16];
	struct collector *c = collector_new();
	struct tl_decoder d;
	size_t i;

	for (i = 0; i < sizeof(noise); i++)
		noise[i] = (u8)rnd();
	dec_init(&d, 256);
	tl_decode(&d, noise, sizeof(noise), collector_cb, c);
	CHECK(c->npkts <= 2);
	printf("  noise: %zu bytes -> %zu frames, crc=%u runt=%u oversize=%u bad_esc=%u\n",
	       sizeof(noise), c->npkts, d.stats.crc_errors, d.stats.runts,
	       d.stats.oversize, d.stats.bad_escapes);
	collector_free(c);
}

int main(int argc, char **argv)
{
	if (argc > 1)
		g_rng = (u32)strtoul(argv[1], NULL, 0) | 1;
	printf("test_frame: seed=0x%08x\n", g_rng);

	test_crc_vector();
	test_known_encoding();
	test_encode_limits();
	test_roundtrip_random();
	test_chunked_stream();
	test_garbage_between_frames();
	test_leading_garbage_hunt();
	test_oversize();
	test_single_bit_flips();
	test_wire_bit_flips();
	test_runt_version_empty();
	test_bad_escape();
	test_lost_end_byte();
	test_line_error();
	test_random_garbage_only();

	printf("test_frame: %d checks, %d failures\n", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
