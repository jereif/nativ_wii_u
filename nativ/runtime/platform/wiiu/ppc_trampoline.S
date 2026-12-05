/* PowerPC 750 (Wii U Espresso) trampoline for --ppc-asm functions.
 *
 * Fixed register convention inside *_asm functions:
 *   r14..r28 = ARM r0..r14 (permanently live in PPC callee-saved GPRs)
 *   r29      = recomp_mem  (guest arena base pointer)
 *   r30      = Cpu *c      (pointer to Cpu struct: r[0..15] at +0, n/z/c/v at +64..+76, stop at +348)
 *   r3..r12  = scratch / C call arguments
 *   r0       = scratch / LR save
 *   r1       = host PowerPC stack pointer (16-byte aligned)
 */
	.text
	.align 2

/* void ppc_enter_asm(Cpu *c [r3], void (*asm_fn)(void) [r4]) */
	.globl ppc_enter_asm
	.type ppc_enter_asm, @function
ppc_enter_asm:
	mflr	%r0
	stwu	%r1, -96(%r1)
	stw	%r0, 100(%r1)
	stw	%r14, 16(%r1)
	stw	%r15, 20(%r1)
	stw	%r16, 24(%r1)
	stw	%r17, 28(%r1)
	stw	%r18, 32(%r1)
	stw	%r19, 36(%r1)
	stw	%r20, 40(%r1)
	stw	%r21, 44(%r1)
	stw	%r22, 48(%r1)
	stw	%r23, 52(%r1)
	stw	%r24, 56(%r1)
	stw	%r25, 60(%r1)
	stw	%r26, 64(%r1)
	stw	%r27, 68(%r1)
	stw	%r28, 72(%r1)
	stw	%r29, 76(%r1)
	stw	%r30, 80(%r1)
	stw	%r31, 84(%r1)

	mr	%r30, %r3
	lis	%r5, recomp_mem@ha
	lwz	%r29, recomp_mem@l(%r5)
	lwz	%r14, 0(%r30)
	lwz	%r15, 4(%r30)
	lwz	%r16, 8(%r30)
	lwz	%r17, 12(%r30)
	lwz	%r18, 16(%r30)
	lwz	%r19, 20(%r30)
	lwz	%r20, 24(%r30)
	lwz	%r21, 28(%r30)
	lwz	%r22, 32(%r30)
	lwz	%r23, 36(%r30)
	lwz	%r24, 40(%r30)
	lwz	%r25, 44(%r30)
	lwz	%r26, 48(%r30)
	lwz	%r27, 52(%r30)
	lwz	%r28, 56(%r30)

	mtctr	%r4
	bctrl

	stw	%r14, 0(%r30)
	stw	%r15, 4(%r30)
	stw	%r16, 8(%r30)
	stw	%r17, 12(%r30)
	stw	%r18, 16(%r30)
	stw	%r19, 20(%r30)
	stw	%r20, 24(%r30)
	stw	%r21, 28(%r30)
	stw	%r22, 32(%r30)
	stw	%r23, 36(%r30)
	stw	%r24, 40(%r30)
	stw	%r25, 44(%r30)
	stw	%r26, 48(%r30)
	stw	%r27, 52(%r30)
	stw	%r28, 56(%r30)

	lwz	%r14, 16(%r1)
	lwz	%r15, 20(%r1)
	lwz	%r16, 24(%r1)
	lwz	%r17, 28(%r1)
	lwz	%r18, 32(%r1)
	lwz	%r19, 36(%r1)
	lwz	%r20, 40(%r1)
	lwz	%r21, 44(%r1)
	lwz	%r22, 48(%r1)
	lwz	%r23, 52(%r1)
	lwz	%r24, 56(%r1)
	lwz	%r25, 60(%r1)
	lwz	%r26, 64(%r1)
	lwz	%r27, 68(%r1)
	lwz	%r28, 72(%r1)
	lwz	%r29, 76(%r1)
	lwz	%r30, 80(%r1)
	lwz	%r31, 84(%r1)
	lwz	%r0, 100(%r1)
	addi	%r1, %r1, 96
	mtlr	%r0
	blr

/* Called from *_asm: r4 = C GuestFn pointer (void (*)(Cpu *)) */
	.globl ppc_call_c
	.type ppc_call_c, @function
ppc_call_c:
	mflr	%r0
	stwu	%r1, -16(%r1)
	stw	%r0, 20(%r1)
	stw	%r14, 0(%r30)
	stw	%r15, 4(%r30)
	stw	%r16, 8(%r30)
	stw	%r17, 12(%r30)
	stw	%r18, 16(%r30)
	stw	%r19, 20(%r30)
	stw	%r20, 24(%r30)
	stw	%r21, 28(%r30)
	stw	%r22, 32(%r30)
	stw	%r23, 36(%r30)
	stw	%r24, 40(%r30)
	stw	%r25, 44(%r30)
	stw	%r26, 48(%r30)
	stw	%r27, 52(%r30)
	stw	%r28, 56(%r30)

	mr	%r3, %r30
	mtctr	%r4
	bctrl

	lwz	%r14, 0(%r30)
	lwz	%r15, 4(%r30)
	lwz	%r16, 8(%r30)
	lwz	%r17, 12(%r30)
	lwz	%r18, 16(%r30)
	lwz	%r19, 20(%r30)
	lwz	%r20, 24(%r30)
	lwz	%r21, 28(%r30)
	lwz	%r22, 32(%r30)
	lwz	%r23, 36(%r30)
	lwz	%r24, 40(%r30)
	lwz	%r25, 44(%r30)
	lwz	%r26, 48(%r30)
	lwz	%r27, 52(%r30)
	lwz	%r28, 56(%r30)
	lwz	%r0, 20(%r1)
	addi	%r1, %r1, 16
	mtlr	%r0
	blr

/* Called from *_asm: r4 = guest external/import address */
	.globl ppc_call_ext
	.type ppc_call_ext, @function
ppc_call_ext:
	mflr	%r0
	stwu	%r1, -16(%r1)
	stw	%r0, 20(%r1)
	stw	%r14, 0(%r30)
	stw	%r15, 4(%r30)
	stw	%r16, 8(%r30)
	stw	%r17, 12(%r30)
	stw	%r18, 16(%r30)
	stw	%r19, 20(%r30)
	stw	%r20, 24(%r30)
	stw	%r21, 28(%r30)
	stw	%r22, 32(%r30)
	stw	%r23, 36(%r30)
	stw	%r24, 40(%r30)
	stw	%r25, 44(%r30)
	stw	%r26, 48(%r30)
	stw	%r27, 52(%r30)
	stw	%r28, 56(%r30)

	mr	%r3, %r30
	bl	recomp_call_external

	lwz	%r14, 0(%r30)
	lwz	%r15, 4(%r30)
	lwz	%r16, 8(%r30)
	lwz	%r17, 12(%r30)
	lwz	%r18, 16(%r30)
	lwz	%r19, 20(%r30)
	lwz	%r20, 24(%r30)
	lwz	%r21, 28(%r30)
	lwz	%r22, 32(%r30)
	lwz	%r23, 36(%r30)
	lwz	%r24, 40(%r30)
	lwz	%r25, 44(%r30)
	lwz	%r26, 48(%r30)
	lwz	%r27, 52(%r30)
	lwz	%r28, 56(%r30)
	lwz	%r0, 20(%r1)
	addi	%r1, %r1, 16
	mtlr	%r0
	blr

/* Called from *_asm: r4 = guest indirect target address (blx rN / bx rN) */
	.globl ppc_call_indirect
	.type ppc_call_indirect, @function
ppc_call_indirect:
	mflr	%r0
	stwu	%r1, -16(%r1)
	stw	%r0, 20(%r1)
	stw	%r14, 0(%r30)
	stw	%r15, 4(%r30)
	stw	%r16, 8(%r30)
	stw	%r17, 12(%r30)
	stw	%r18, 16(%r30)
	stw	%r19, 20(%r30)
	stw	%r20, 24(%r30)
	stw	%r21, 28(%r30)
	stw	%r22, 32(%r30)
	stw	%r23, 36(%r30)
	stw	%r24, 40(%r30)
	stw	%r25, 44(%r30)
	stw	%r26, 48(%r30)
	stw	%r27, 52(%r30)
	stw	%r28, 56(%r30)

	mr	%r3, %r30
	bl	ppc_indirect_dispatch

	lwz	%r14, 0(%r30)
	lwz	%r15, 4(%r30)
	lwz	%r16, 8(%r30)
	lwz	%r17, 12(%r30)
	lwz	%r18, 16(%r30)
	lwz	%r19, 20(%r30)
	lwz	%r20, 24(%r30)
	lwz	%r21, 28(%r30)
	lwz	%r22, 32(%r30)
	lwz	%r23, 36(%r30)
	lwz	%r24, 40(%r30)
	lwz	%r25, 44(%r30)
	lwz	%r26, 48(%r30)
	lwz	%r27, 52(%r30)
	lwz	%r28, 56(%r30)
	lwz	%r0, 20(%r1)
	addi	%r1, %r1, 16
	mtlr	%r0
	blr

	.section .rodata
	.align 3
	.globl ppc_d_2p52_s32
ppc_d_2p52_s32:
	.long	0x43300000, 0x80000000
	.globl ppc_d_2p52_u32
ppc_d_2p52_u32:
	.long	0x43300000, 0x00000000
	.globl ppc_d_zero
ppc_d_zero:
	.long	0x00000000, 0x00000000
