/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_SET_MEMORY_H
#define _LKL_SET_MEMORY_H
int set_memory_uc(unsigned long address, int pages);
int set_memory_wb(unsigned long address, int pages);
#endif
