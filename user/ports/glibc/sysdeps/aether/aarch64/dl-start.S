/* ld.so _start, as sysdeps/aarch64/dl-start.S without enabling GCS:
   Aether has no shadow stacks and hwcap never offers one. */

#include <sysdep.h>

ENTRY (_start)
	/* Create an initial frame with 0 LR and FP */
	cfi_undefined (x30)
	mov	x29, #0
	mov	x30, #0

	/* Load and relocate all library dependencies.  */
	mov	x0, sp
	bl	_dl_start
	/* Returns user entry point in x0.  */
	mov	x21, x0

	adrp	x16, _rtld_local
	add	x16, x16, :lo12:_rtld_local

.globl _dl_start_user
.type _dl_start_user, %function
_dl_start_user:
	/* Get argc.  */
	ldr	x1, [sp]
	/* Get argv.  */
	add	x2, sp, 8
	/* Compute envp.  */
	add	x3, x2, x1, lsl 3
	add	x3, x3, 8
	/* Run the init functions of the loaded modules.  */
	ldr	x0, [x16]
	bl	_dl_init
	/* Load the finalizer function.  */
	adrp	x0, _dl_fini
	add	x0, x0, :lo12:_dl_fini
	/* Jump to the user's entry point.  */
	mov	x16, x21
	br	x16
END (_start)
