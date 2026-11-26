/* SPDX-License-Identifier: GPL-2.0 */
/*
 * tl_frame.h - TelLink framing: encoder, CRC and incremental decoder.
 *
 * Wire format (see docs/PROTOCOL.md):
 *   END | stuffed( hdr:1 | seq:1 | payload:N | crc16:2 ) | END
 *
 * Pure C. No allocation: the caller owns every buffer. Usable from the
 * kernel (process or atomic context: nothing here sleeps or takes locks)
 * and from user-space tests.
 */
#ifndef TL_FRAME_H
#define TL_FRAME_H

#include "tl_compat.h"

/* SLIP special bytes (RFC 1055). */
#define TL_END		0xC0
#define TL_ESC		0xDB
#define TL_ESC_END	0xDC
#define TL_ESC_ESC	0xDD

#define TL_VERSION	1
#define TL_TYPE_DATA	0

#define TL_HDR_LEN	2	/* hdr + seq */
#define TL_CRC_LEN	2
#define TL_OVERHEAD	(TL_HDR_LEN + TL_CRC_LEN)

/* Hard upper bound for one payload; the driver's max_mtu must not exceed it. */
#define TL_MAX_PAYLOAD	1500

/*
 * Worst-case encoded size for a payload of n bytes: every unstuffed byte
 * may double (all 0xC0), plus the two END delimiters.
 */
#define TL_ENCODED_MAX(n)	(2 * ((n) + TL_OVERHEAD) + 2)

/* Unstuffed bytes the decoder must be able to hold for an n-byte payload. */
#define TL_DECODE_BUF(n)	((n) + TL_OVERHEAD)

#define TL_CRC_INIT	0xFFFF

/*
 * CRC-16/CCITT-FALSE (poly 0x1021, no reflection, no xorout).
 * Chainable: pass TL_CRC_INIT first, then the previous return value.
 */
u16 tl_crc16(u16 crc, const u8 *data, size_t len);

/*
 * Encode one frame into @out.
 * Returns the number of bytes written, or 0 if @out is too small, @len is
 * larger than TL_MAX_PAYLOAD, or @type does not fit in 4 bits.
 * @payload may be NULL when @len is 0.
 */
size_t tl_encode(u8 *out, size_t out_size, u8 type, u8 seq,
		 const u8 *payload, size_t len);

/* What tl_decode_byte() found after consuming one byte. */
enum tl_event {
	TL_EV_NONE = 0,		/* nothing complete yet */
	TL_EV_FRAME,		/* a valid frame is in *pkt */
	TL_EV_CRC,		/* frame dropped: CRC mismatch */
	TL_EV_OVERSIZE,		/* frame dropped: longer than buffer */
	TL_EV_RUNT,		/* frame dropped: shorter than header + CRC */
	TL_EV_BAD_ESC,		/* frame dropped: ESC followed by junk */
	TL_EV_BAD_VERSION,	/* frame dropped: unknown version nibble */
};

struct tl_packet {
	u8 type;
	u8 seq;
	const u8 *payload;	/* points into the decoder buffer */
	size_t len;
};

/* Plain u32 counters: one writer (the decoder), aligned, so readers see whole values. */
struct tl_dec_stats {
	u32 frames;
	u32 crc_errors;
	u32 oversize;
	u32 runts;
	u32 bad_escapes;
	u32 bad_versions;
	u32 line_errors;
};

struct tl_decoder {
	u8 *buf;		/* caller-owned, holds unstuffed hdr..crc */
	size_t cap;
	size_t len;
	u8 state;		/* enum tl_dec_state, private */
	struct tl_dec_stats stats;
};

/*
 * @cap must be at least TL_OVERHEAD; use TL_DECODE_BUF(max_payload).
 * The decoder starts in HUNT state: it ignores bytes until the first END.
 */
void tl_decoder_init(struct tl_decoder *d, u8 *buf, size_t cap);

/*
 * The line (UART) reported a corrupted byte (parity/framing/overrun).
 * Drop the frame being collected and hunt for the next END.
 */
void tl_decoder_line_error(struct tl_decoder *d);

/*
 * Feed one byte. On TL_EV_FRAME, *pkt describes the frame; pkt->payload
 * stays valid only until the next call that feeds a byte.
 */
enum tl_event tl_decode_byte(struct tl_decoder *d, u8 c, struct tl_packet *pkt);

/* Chunk helper: feeds every byte and calls @cb for each non-NONE event. */
typedef void (*tl_event_cb)(void *ctx, enum tl_event ev,
			    const struct tl_packet *pkt);
void tl_decode(struct tl_decoder *d, const u8 *data, size_t len,
	       tl_event_cb cb, void *ctx);

#endif /* TL_FRAME_H */
