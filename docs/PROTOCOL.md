# TelLink wire protocol (v1)

## Frame layout

```
END | stuffed( hdr:1 | seq:1 | payload:N | crc16:2 ) | END
```

| Field   | Size | Meaning |
|---------|------|---------|
| END     | 1    | `0xC0`. Frame delimiter. Sent before **and** after every frame. |
| hdr     | 1    | High nibble = protocol version (`1`). Low nibble = frame type. |
| seq     | 1    | Sender's frame counter, increments by 1 per frame and wraps at 255. |
| payload | 0..MTU | For type `0` (DATA): exactly one raw IPv4 or IPv6 packet. |
| crc16   | 2    | CRC-16/CCITT-FALSE over `hdr, seq, payload` (unstuffed), big-endian. |

Frame types:

| Type | Name | Payload |
|------|------|---------|
| 0    | DATA | One IP packet. The receiver reads the IP version nibble to choose IPv4 or IPv6. |
| 1-15 | reserved | Receivers count these as frame errors and drop them. |

## Byte stuffing (SLIP-style, RFC 1055)

Inside a frame:

| Original byte | Sent as |
|---------------|---------|
| `0xC0` (END)  | `0xDB 0xDC` (ESC, ESC_END) |
| `0xDB` (ESC)  | `0xDB 0xDD` (ESC, ESC_ESC) |

Why SLIP-style and not COBS:
- It can be decoded one byte at a time with no lookahead, which fits the kernel's `receive_buf` exactly.
- It's easy to resynchronize: any `END` byte is a frame boundary, whatever came before it.
- The cost is worst-case 2x expansion (a payload of all `0xC0` bytes). COBS has a bounded overhead of
  about 0.4%, but it needs a whole block before decoding. For mostly-IP traffic, the average SLIP
  overhead is small (about 2 escaped bytes per 256 random bytes). This tradeoff is worth measuring in M8.

## CRC

CRC-16/CCITT-FALSE: polynomial `0x1021`, initial value `0xFFFF`, no reflection, no final XOR.
Check value: `CRC("123456789") = 0x29B1`.
It detects every single-bit error, every odd number of bit errors, and every burst of up to 16 bits.

## Receiver rules

The decoder is a byte-at-a-time state machine (`HUNT`, `DATA`, `ESC`).

| Situation | Action | Counter |
|-----------|--------|---------|
| Start-up, or after an oversize frame or invalid escape | Discard bytes until the next `END` (`HUNT`) | - |
| `END` with an empty buffer (back-to-back `END`s) | Ignore. This is normal between frames. | - |
| Fewer than 4 bytes before `END` | Drop | `runts` |
| CRC mismatch | Drop | `crc_errors` |
| Version != 1 | Drop | `bad_versions` |
| More than `max_mtu + 4` bytes without an `END` | Drop, then `HUNT` | `oversize` |
| `ESC` followed by anything other than `ESC_END` / `ESC_ESC` | Drop, then `HUNT` (an `END` restarts immediately) | `bad_escapes` |
| UART reported a parity, framing or overrun error on a byte | Drop the current frame, then `HUNT` | `line_errors` |
| Unknown type, or DATA with a payload that is not IPv4/IPv6 | Drop (in the driver, not the codec) | `rx_frame_errors` |
| Sequence number jump | Deliver the frame and count the missing frames | `rx_seq_gaps` (debugfs) |

Because every frame starts **and** ends with `END`, losing one `END` between two frames still leaves
a delimiter, and both frames survive. If a frame's only delimiter is lost, it merges with its
neighbour and the CRC rejects the merged frame.

## MTU

- Default MTU is 256 (module parameter `mtu`).
- The upper bound is module parameter `max_mtu` (default 1500). `ip link set tel0 mtu X` is limited
  to `68..max_mtu`.
- The RX and TX buffers are sized for `max_mtu` when the interface is attached, so changing the MTU
  never reallocates them. The receiver accepts any frame up to `max_mtu`, even if the current MTU is smaller.
- IPv6 needs an MTU of at least 1280. With the default of 256, only IPv4 works.

## Overhead (for M8)

On the wire, each payload byte costs 10 bits (8N1). Per frame the overhead is 2 x END + 4 bytes of
header and CRC, plus 1 extra byte for each `0xC0` or `0xDB` in the frame. The theoretical maximum IP
throughput is:

```
goodput = (baud / 10) * N / (N + 6 + escapes)        bytes/s, for an N-byte IP packet
```
