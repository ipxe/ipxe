/*
 * Copyright (C) 2026 Michael Brown <mbrown@fensystems.co.uk>.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 *
 * You can also choose to distribute this program under the terms of
 * the Unmodified Binary Distribution Licence (as given in the file
 * COPYING.UBDL), provided that you have satisfied its requirements.
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

/** @file
 *
 * GCM hardware acceleration using CLMUL instructions
 *
 * The CLMUL instructions use SSE registers.  For the sake of not
 * having to think about the possible consequences across all various
 * runtime environments (BIOS/UEFI/Linux), we choose not to enable
 * "-msse" in CFLAGS for this file.  We include ".arch" directives to
 * ensure that the assembler knows that it is permitted to emit the
 * SSE2 instructions, and use fixed "%xmmN" registers rather than an
 * "x" constraint (which GCC would consider to be impossible without
 * "-msse").
 *
 * We rely upon the runtime environment to guarantee that using the
 * XMM registers is a safe operation:
 *
 * - For UEFI and Linux, the runtime environment guarantees that SSE
 *   registers are saved and restored across any context switch that
 *   occurs in the middle of the GCM calculation.
 *
 * - For BIOS, all C code in iPXE runs with interrupts disabled
 *   (unless it enables interrupts itself, e.g. by calling currticks()
 *   or by executing an explicit "sti" instruction), which guarantees
 *   that no other code will unexpectedly modify the SSE registers in
 *   the middle of the GCM operation.
 *
 * This file may be built for several ABIs with differing constraints
 * on the preservation of XMM registers:
 *
 * - IA32 UEFI requires all XMM registers to be preserved
 *
 * - X64 UEFI would allow us to modify any of "%xmm0"-"%xmm5"
 *
 * - BIOS via virt_call() would allow us to modify any of
 *   "%xmm0"-"%xmm7"
 *
 * - System V i386 would allow us to modify any of "%xmm0"-"%xmm7"
 *
 * - System V x86_64 would allow us to modify any of "%xmm0"-"%xmm15"
 *
 * We choose not to support acceleration under the IA32 UEFI ABI: this
 * allows us to omit saving and restoring registers, at the cost of
 * using unaccelerated GCM in the (vanishingly rare) IA32 UEFI
 * environment.
 */

#include <assert.h>
#include <ipxe/cpuid.h>
#include <ipxe/gcm.h>

/* Allow acceleration only if we may modify some XMM registers */
#if defined ( __i386__ ) && defined ( PLATFORM_efi )
#define GCM_CLMUL_ACCEL 0
#else
#define GCM_CLMUL_ACCEL 1
#endif

/** Low and high qword swap constant */
#define GCM_SWAP64 0x4e

/** Byte reversal constant */
static uint8_t gcm_reverse[16] __attribute__ (( aligned ( 16 ) )) = {
	15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0
};

/** Reversed polynomial p#[128](x) (mod x^128) */
static uint64_t gcm_revpoly64[2] __attribute__ (( aligned ( 16 ) ))
	= { GCM_REVPOLY64, 0 };

/**
 * Multiply polynomial by hash key in situ
 *
 * @v gcm		GCM context
 * @v poly		Multiplicand and result
 */
static void gcm_multiply_clmul ( struct gcm_context *gcm,
				 union gcm_block *poly ) {

	/* Sanity check */
	build_assert ( ( gcm_offset ( key ) % GCM_BLOCKSIZE ) == 0 );

	/* Multiply using the 64-bit algorithm with registers:
	 *
	 *   %xmm0 = Rval
	 *   %xmm1 = Rlo
	 *   %xmm2 = Rmid
	 *   %xmm3 = Rhi
	 *
	 * with Rpoly and Rhash as memory references.
	 */
	asm ( /* Allow SSSE3 and PCLMUL instructions */
	      ".arch .ssse3\n\t"
	      ".arch .pclmul\n\t"
	      /* Load and reverse input value */
	      "movdqu %0, %%xmm0\n\t"
	      "pshufb %2, %%xmm0\n\t"
	      /* Multiply polynomials */
	      "movdqa %%xmm0, %%xmm1\n\t"
	      "movdqa %%xmm0, %%xmm2\n\t"
	      "movdqa %%xmm0, %%xmm3\n\t"
	      "pclmullqhqdq %1, %%xmm0\n\t"
	      "pclmullqlqdq %1, %%xmm1\n\t"
	      "pclmulhqlqdq %1, %%xmm2\n\t"
	      "pclmulhqhqdq %1, %%xmm3\n\t"
	      "pxor %%xmm0, %%xmm2\n\t"
	      /* Multiprecision REDC() step 1 */
	      "movdqa %%xmm1, %%xmm0\n\t"
	      "pclmullqlqdq %3, %%xmm0\n\t"
	      "pxor %%xmm0, %%xmm2\n\t"
	      "pshufd %4, %%xmm2, %%xmm2\n\t"
	      "pxor %%xmm1, %%xmm2\n\t"
	      /* Multiprecision REDC() step 2 */
	      "movdqa %%xmm2, %%xmm0\n\t"
	      "pclmulhqlqdq %3, %%xmm0\n\t"
	      "pxor %%xmm0, %%xmm3\n\t"
	      "pxor %%xmm2, %%xmm3\n\t"
	      /* Reverse and store output value */
	      "pshufb %2, %%xmm3\n\t"
	      "movdqu %%xmm3, %0\n\t"
	      : "+m" ( *poly )
	      : "m" ( gcm->key ), "m" ( gcm_reverse ),
		"m" ( gcm_revpoly64 ), "i" ( GCM_SWAP64 ) );
}

/**
 * Enable hardware acceleration (if supported)
 *
 */
void gcm_accelerate ( void ) {
	struct x86_features features;

	/* Skip acceleration on unsupported platforms */
	if ( ! GCM_CLMUL_ACCEL )
		return;

	/* Detect CLMUL support */
	x86_features ( &features );
	if ( features.intel.ecx & CPUID_FEATURES_INTEL_ECX_PCLMULQDQ ) {
		DBGC ( &features, "GCM enabled CLMUL acceleration\n" );
		gcm_multiply_key = gcm_multiply_clmul;
		gcm_cache_key = gcm_cache_accel;
	}
}
