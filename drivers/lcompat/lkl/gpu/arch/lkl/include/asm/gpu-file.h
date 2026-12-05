/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_GPU_FILE_H
#define _LKL_GPU_FILE_H
#include <linux/file.h>
#include <linux/fdtable.h>
struct file *lkl_gpu_client_fget(unsigned int fd);
int lkl_gpu_client_iterate_fd(struct files_struct *files, unsigned int first,
                              int (*visit)(const void *, struct file *,
                                           unsigned int),
                              const void *data);
#ifndef LKL_GPU_FILE_IMPLEMENTATION
#define fget lkl_gpu_client_fget
#define iterate_fd lkl_gpu_client_iterate_fd
#endif
#endif
