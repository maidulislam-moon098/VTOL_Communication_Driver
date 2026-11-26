/* SPDX-License-Identifier: GPL-2.0 */
/*
 * tl_compat.h - fixed-width types for code shared by kernel and user space.
 *
 * In the kernel, <linux/types.h> already gives u8/u16/u32/u64 and size_t.
 * In user space, we build the same names from <stdint.h>/<stddef.h>.
 * Nothing else (no libc, no kernel helpers) may be used by tl_frame.c.
 */
#ifndef TL_COMPAT_H
#define TL_COMPAT_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

#endif /* TL_COMPAT_H */
