/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_BARRIER_H
#define _ASM_LKL_BARRIER_H

/* LKL runs a single Linux CPU, but its PCI devices still access memory
 * concurrently. The generic compiler barriers do not order MMIO or DMA. */
#if defined(__x86_64__)
#define __mb() asm volatile("mfence" ::: "memory")
#define __rmb() asm volatile("lfence" ::: "memory")
#define __wmb() asm volatile("sfence" ::: "memory")
#elif defined(__aarch64__)
#define __mb() asm volatile("dsb sy" ::: "memory")
#define __rmb() asm volatile("dsb ld" ::: "memory")
#define __wmb() asm volatile("dsb st" ::: "memory")
#elif defined(__riscv)
#define __mb() asm volatile("fence iorw, iorw" ::: "memory")
#define __rmb() asm volatile("fence ir, ir" ::: "memory")
#define __wmb() asm volatile("fence ow, ow" ::: "memory")
#endif

#include <asm-generic/barrier.h>

#endif
