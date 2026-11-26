// SPDX-License-Identifier: GPL-2.0
/*
 * Kbuild only compiles sources inside the module directory, so this file
 * pulls the shared codec from common/ into the tellink module. The same
 * tl_frame.c is compiled by tests/ in user space.
 */
#include "../common/tl_frame.c"
