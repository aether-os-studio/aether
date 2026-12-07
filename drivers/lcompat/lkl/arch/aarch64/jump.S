/* LKL may copy a saved jump buffer. Save the caller's nonvolatile registers,
 * stack and return PC directly; the buffer needs no self-relative pointers. */
.text
.global lcompat_jump_set
.global lcompat_jump_back
lcompat_jump_set:
    stp x19,x20,[x0]
    stp x21,x22,[x0,#16]
    stp x23,x24,[x0,#32]
    stp x25,x26,[x0,#48]
    stp x27,x28,[x0,#64]
    stp x29,x30,[x0,#80]
    mov x2,sp
    str x2,[x0,#96]
    stp d8,d9,[x0,#104]
    stp d10,d11,[x0,#120]
    stp d12,d13,[x0,#136]
    stp d14,d15,[x0,#152]
    br x1
lcompat_jump_back:
    ldp x19,x20,[x0]
    ldp x21,x22,[x0,#16]
    ldp x23,x24,[x0,#32]
    ldp x25,x26,[x0,#48]
    ldp x27,x28,[x0,#64]
    ldp x29,x30,[x0,#80]
    ldr x2,[x0,#96]
    mov sp,x2
    ldp d8,d9,[x0,#104]
    ldp d10,d11,[x0,#120]
    ldp d12,d13,[x0,#136]
    ldp d14,d15,[x0,#152]
    ret
.section .note.GNU-stack,"",%progbits
