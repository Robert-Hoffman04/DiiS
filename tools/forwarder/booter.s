# Copies the sections of the DOL image at r3 to where they run and jumps to its entry. It runs from MEM2, because
# the sections land on the forwarder itself: position independent, no stack, no data.
# DOL header: 18 file offsets at 0x00, 18 addresses at 0x48, 18 sizes at 0x90, entry at 0xE0.
	.section .text.booter, "ax"
	.globl booter, booter_end
booter:
	li      5, 0
1:	slwi    6, 5, 2
	add     6, 3, 6
	lwz     7, 0x00(6)
	lwz     8, 0x48(6)
	lwz     9, 0x90(6)
	cmpwi   9, 0
	beq     4f
	add     7, 3, 7
	addi    7, 7, -1
	addi    10, 8, -1
	mtctr   9
2:	lbzu    0, 1(7)
	stbu    0, 1(10)
	bdnz    2b
	add     9, 8, 9
	rlwinm  10, 8, 0, 0, 26
3:	dcbst   0, 10
	sync
	icbi    0, 10
	addi    10, 10, 32
	cmplw   10, 9
	blt     3b
4:	addi    5, 5, 1
	cmpwi   5, 18
	blt     1b
	sync
	isync
	lwz     4, 0xE0(3)
	mtctr   4
	bctr
booter_end:
