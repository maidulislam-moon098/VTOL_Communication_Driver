// SPDX-License-Identifier: GPL-2.0
/*
 * tl_frame.c - TelLink framing (shared by kernel module and user-space tests).
 *
 * Rules: no allocation, no libc, no kernel helpers, no locks. Every
 * function only touches the memory passed in, so it is safe in any context.
 */
#include "tl_frame.h"

enum tl_dec_state {
	TL_S_HUNT = 0,	/* discard until END (start-up / after error) */
	TL_S_DATA,	/* collecting unstuffed bytes */
	TL_S_ESC,	/* previous byte was ESC */
};

u16 tl_crc16(u16 crc, const u8 *data, size_t len)
{
	size_t i;
	int bit;

	/*
	 * Bitwise MSB-first CRC. Simple and easy to check by hand. A 256-entry
	 * table would be about 8x faster: a candidate optimization for M8.
	 */
	for (i = 0; i < len; i++) {
		crc ^= (u16)data[i] << 8;
		for (bit = 0; bit < 8; bit++) {
			if (crc & 0x8000)
				crc = (u16)((crc << 1) ^ 0x1021);
			else
				crc = (u16)(crc << 1);
		}
	}
	return crc;
}

/* ---------------------------------------------------------------- encoder */

struct tl_writer {
	u8 *out;
	size_t size;
	size_t pos;
	int overflow;
};

static void tl_put_raw(struct tl_writer *w, u8 b)
{
	if (w->pos >= w->size) {
		w->overflow = 1;
		return;
	}
	w->out[w->pos++] = b;
}

static void tl_put_stuffed(struct tl_writer *w, u8 b)
{
	if (b == TL_END) {
		tl_put_raw(w, TL_ESC);
		tl_put_raw(w, TL_ESC_END);
	} else if (b == TL_ESC) {
		tl_put_raw(w, TL_ESC);
		tl_put_raw(w, TL_ESC_ESC);
	} else {
		tl_put_raw(w, b);
	}
}

size_t tl_encode(u8 *out, size_t out_size, u8 type, u8 seq,
		 const u8 *payload, size_t len)
{
	struct tl_writer w = { .out = out, .size = out_size };
	u8 hdr;
	u16 crc;
	size_t i;

	if (len > TL_MAX_PAYLOAD || type > 0x0F)
		return 0;

	hdr = (u8)((TL_VERSION << 4) | type);

	crc = tl_crc16(TL_CRC_INIT, &hdr, 1);
	crc = tl_crc16(crc, &seq, 1);
	crc = tl_crc16(crc, payload, len);

	tl_put_raw(&w, TL_END);
	tl_put_stuffed(&w, hdr);
	tl_put_stuffed(&w, seq);
	for (i = 0; i < len; i++)
		tl_put_stuffed(&w, payload[i]);
	tl_put_stuffed(&w, (u8)(crc >> 8));
	tl_put_stuffed(&w, (u8)(crc & 0xFF));
	tl_put_raw(&w, TL_END);

	return w.overflow ? 0 : w.pos;
}

/* ---------------------------------------------------------------- decoder */

void tl_decoder_init(struct tl_decoder *d, u8 *buf, size_t cap)
{
	struct tl_dec_stats zero = { 0 };

	d->buf = buf;
	d->cap = cap;
	d->len = 0;
	d->state = TL_S_HUNT;
	d->stats = zero;
}

void tl_decoder_line_error(struct tl_decoder *d)
{
	d->stats.line_errors++;
	d->len = 0;
	d->state = TL_S_HUNT;
}

/* Store one unstuffed byte. Overflow drops the frame and starts hunting. */
static enum tl_event tl_push(struct tl_decoder *d, u8 c)
{
	if (d->len >= d->cap) {
		d->stats.oversize++;
		d->len = 0;
		d->state = TL_S_HUNT;
		return TL_EV_OVERSIZE;
	}
	d->buf[d->len++] = c;
	return TL_EV_NONE;
}

/* Called on END with d->len > 0: validate the collected frame. */
static enum tl_event tl_finish(struct tl_decoder *d, struct tl_packet *pkt)
{
	size_t n = d->len;
	u16 crc_rx, crc_calc;

	if (n < TL_OVERHEAD) {
		d->stats.runts++;
		return TL_EV_RUNT;
	}

	crc_rx = (u16)((d->buf[n - 2] << 8) | d->buf[n - 1]);
	crc_calc = tl_crc16(TL_CRC_INIT, d->buf, n - TL_CRC_LEN);
	if (crc_rx != crc_calc) {
		d->stats.crc_errors++;
		return TL_EV_CRC;
	}

	/* Version is checked after the CRC: only trust header bits once intact. */
	if ((d->buf[0] >> 4) != TL_VERSION) {
		d->stats.bad_versions++;
		return TL_EV_BAD_VERSION;
	}

	pkt->type = d->buf[0] & 0x0F;
	pkt->seq = d->buf[1];
	pkt->payload = d->buf + TL_HDR_LEN;
	pkt->len = n - TL_OVERHEAD;
	d->stats.frames++;
	return TL_EV_FRAME;
}

enum tl_event tl_decode_byte(struct tl_decoder *d, u8 c, struct tl_packet *pkt)
{
	enum tl_event ev;

	switch (d->state) {
	case TL_S_HUNT:
		if (c == TL_END) {
			d->len = 0;
			d->state = TL_S_DATA;
		}
		return TL_EV_NONE;

	case TL_S_DATA:
		if (c == TL_END) {
			if (d->len == 0)
				return TL_EV_NONE;	/* back-to-back END */
			ev = tl_finish(d, pkt);
			/* This END also opens the next frame: stay in DATA. */
			d->len = 0;
			return ev;
		}
		if (c == TL_ESC) {
			d->state = TL_S_ESC;
			return TL_EV_NONE;
		}
		return tl_push(d, c);

	case TL_S_ESC:
		if (c == TL_ESC_END || c == TL_ESC_ESC) {
			d->state = TL_S_DATA;
			return tl_push(d, c == TL_ESC_END ? TL_END : TL_ESC);
		}
		d->stats.bad_escapes++;
		d->len = 0;
		/*
		 * ESC + END: the frame is broken, but this END is still a valid
		 * frame boundary, so start collecting the next frame right away.
		 */
		d->state = (c == TL_END) ? TL_S_DATA : TL_S_HUNT;
		return TL_EV_BAD_ESC;
	}

	/* Unknown state (memory corruption?): resynchronize. */
	d->len = 0;
	d->state = TL_S_HUNT;
	return TL_EV_NONE;
}

void tl_decode(struct tl_decoder *d, const u8 *data, size_t len,
	       tl_event_cb cb, void *ctx)
{
	struct tl_packet pkt;
	enum tl_event ev;
	size_t i;

	for (i = 0; i < len; i++) {
		ev = tl_decode_byte(d, data[i], &pkt);
		if (ev != TL_EV_NONE && cb)
			cb(ctx, ev, ev == TL_EV_FRAME ? &pkt : 0);
	}
}
