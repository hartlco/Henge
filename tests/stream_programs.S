// Counted image / buffer loops. x0 and x1 are pointers, x2 is the count.
#include "harness.h"

    .arch armv8.4-a
    .text
    .p2align 14
    .globl _stream_begin, _stream_finish
_stream_begin:

PROGRAM brighten
1:  ldp q0, q1, [x0, #-32]
    ldp q2, q3, [x0], #64
    uqadd v0.16b, v0.16b, v4.16b
    uqadd v1.16b, v1.16b, v4.16b
    uqadd v2.16b, v2.16b, v4.16b
    uqadd v3.16b, v3.16b, v4.16b
    stp q0, q1, [x1, #-32]
    stp q2, q3, [x1], #64
    subs x2, x2, #1
    b.ne 1b
END brighten

PROGRAM pipe_copy
1:  stnp q8, q9, [x1]
    add x1, x1, #32
    ldnp q8, q9, [x0]
    add x0, x0, #32
    subs x2, x2, #32
    b.hi 1b
END pipe_copy

PROGRAM shuffle
1:  ld4.16b {v16, v17, v18, v19}, [x0], #64
    eor.16b v16, v16, v18
    st4.16b {v16, v17, v18, v19}, [x1], #64
    subs w6, w6, #1
    b.ne 1b
END shuffle

PROGRAM narrow
1:  ldr q0, [x0], #32
    ldur q1, [x0, #-16]
    fmla.4s v0, v2, v3
    fmla.4s v1, v2, v3
    fcvtzs.4s v0, v0
    fcvtzs.4s v1, v1
    sqxtn.4h v0, v0
    sqxtn2.8h v0, v1
    str q0, [x1], #16
    subs x28, x28, #1
    b.ge 1b
END narrow

// Two independent indices and a 2:1 change in element size.
PROGRAM convert
1:  ldp q0, q1, [x0]
    add x0, x0, #32
    xtn.4h v2, v0
    xtn2.8h v2, v1
    add x9, x9, #2
    str q2, [x1], #16
    add x10, x10, #1
    cmp x10, x2
    b.lo 1b
END convert

PROGRAM copy_vec
1:  ldp q0, q1, [x0], #32
    stp q0, q1, [x1], #32
    subs x2, x2, #1
    b.ne 1b
END copy_vec

PROGRAM pre_copy
1:  ldp q16, q17, [x0, #32]!
    stp q16, q17, [x1, #32]!
    subs x7, x7, #1
    b.ne 1b
END pre_copy

// A general register operand must never see a host pointer.
PROGRAM expose
1:  ldr q0, [x0], #16
    dup.2d v1, x1
    str q1, [x1], #16
    subs x2, x2, #1
    b.ne 1b
END expose

// An explicit post-index register can change the stride.
PROGRAM variable
1:  ld1.16b {v0}, [x0], x11
    str q0, [x1], #16
    subs x2, x2, #1
    b.ne 1b
END variable

// Use a packed pixel to index a halfword table. Touch the first byte to
// populate the TLB, and combine scaled indices with an unscaled byte offset.
PROGRAM gather_color
    ldrb w9, [x0]
    ubfx x3, x2, #8, #8
    and x4, x2, #255
    ldrh w4, [x0, x4, lsl #1]
    ldrh w3, [x0, x3, lsl #1]
    ubfx x5, x2, #16, #8
    ldrh w5, [x0, x5, lsl #1]
    lsr x10, x2, #23
    and x10, x10, #510
    .globl _gather_last
_gather_last:
    ldrh w11, [x0, x10]
    orr w3, w3, w4, lsl #16
    orr w5, w5, w11, lsl #16
    stp w3, w5, [x1]
END gather_color

// Each pair must stay separate. A 9-bit index cannot be doubled, a
// halfword result is not a byte, and the base can change between loads.
PROGRAM gather_unsafe
    and x3, x2, #255
    and x4, x2, #510
    ldrh w8, [x0, x3, lsl #1]
    ldrh w9, [x0, x4, lsl #1]
    and x3, x2, #255
    ldrh w3, [x0, x3, lsl #1]
    ldrh w9, [x0, x3, lsl #1]
    and x3, x2, #255
    ldrh w8, [x0, x3, lsl #1]
    and x0, x1, #255
    ldrh w9, [x0, x3, lsl #1]
    // Wider extracts and operations that need the reserved scratch
    // registers must also break the group.
    and x3, x2, #255
    ldrh w8, [x1, x3, lsl #1]
    ubfx x3, x2, #11, #9
    ldrh w9, [x1, x3, lsl #1]
    and x3, x2, #255
    ldrh w8, [x1, x3, lsl #1]
    and x6, x2, #255
    ldrh w9, [x1, x3, lsl #1]
END gather_unsafe

    .p2align 14
_stream_finish:
