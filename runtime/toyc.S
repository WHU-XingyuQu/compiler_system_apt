# Small Linux RV64 runtime for local verification. It is independent of the
# course's libtoyc.a and implements the same getint/putint interface.
.option nopic
.text
.globl _start
_start:
    call main
    li a7, 93
    ecall

.globl getint
getint:
    addi sp, sp, -16
    li t0, 0
    li t1, 1
.L_getint_skip:
    li a0, 0
    mv a1, sp
    li a2, 1
    li a7, 63
    ecall
    blez a0, .L_getint_done
    lbu t2, 0(sp)
    li t3, 32
    ble t2, t3, .L_getint_skip
    li t3, 45
    bne t2, t3, .L_getint_digit
    li t1, -1
.L_getint_read:
    li a0, 0
    mv a1, sp
    li a2, 1
    li a7, 63
    ecall
    blez a0, .L_getint_done
    lbu t2, 0(sp)
.L_getint_digit:
    addi t2, t2, -48
    li t3, 9
    bgtu t2, t3, .L_getint_done
    li t3, 10
    mulw t0, t0, t3
    addw t0, t0, t2
    j .L_getint_read
.L_getint_done:
    mulw a0, t0, t1
    addi sp, sp, 16
    ret

.globl putint
putint:
    addi sp, sp, -32
    addi t0, sp, 32
    sext.w t1, a0
    sltz t2, t1
    bgez t1, .L_putint_digits
    neg t1, t1
.L_putint_digits:
    li t3, 10
.L_putint_loop:
    remu t4, t1, t3
    divu t1, t1, t3
    addi t4, t4, 48
    addi t0, t0, -1
    sb t4, 0(t0)
    bnez t1, .L_putint_loop
    beqz t2, .L_putint_write
    li t4, 45
    addi t0, t0, -1
    sb t4, 0(t0)
.L_putint_write:
    addi a2, sp, 32
    sub a2, a2, t0
    mv a1, t0
    li a0, 1
    li a7, 64
    ecall
    addi sp, sp, 32
    ret
.section .note.GNU-stack,"",@progbits
