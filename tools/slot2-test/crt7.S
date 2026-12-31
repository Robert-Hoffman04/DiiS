.section .init,"ax"
.arm
.global _start
_start: mov r0,#0x04000000
str r0,[r0,#0x208]
ldr sp,=0x0380F000
b main
.pool
