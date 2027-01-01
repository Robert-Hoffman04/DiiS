.section .init,"ax"
.arm
.global _start
_start: .word 0xE7FFDEFF,0xE7FFDEFF
.space 0x7F8
ldr r0,=0x00042078
mcr p15,0,r0,c1,c0,0
ldr r0,=0x1E
mcr p15,0,r0,c9,c1,1
mov r0,#0x04000000
str r0,[r0,#0x208]
ldr sp,=0x02370000
b main
.pool
