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
 * GCM Cryptographic Extensions
 *
 */

#include <assert.h>
#include <ipxe/aes.h>
#include <ipxe/gcm.h>

/** A 16-byte vector register */
typedef uint8_t gcm_vector_t __attribute__ (( vector_size ( 16 ) ));

/**
 * Multiply polynomial by hash key in situ
 *
 * @v gcm		GCM context
 * @v poly		Multiplicand and result
 */
static __attribute__ (( target ( "+aes" ) )) void
gcm_multiply_pmull ( struct gcm_context *gcm, union gcm_block *poly ) {
	gcm_vector_t rhash;
	gcm_vector_t rval;
	gcm_vector_t rlo;
	gcm_vector_t rmid;
	gcm_vector_t rtmp;
	gcm_vector_t rhi;

	/* Sanity check */
	build_assert ( ( gcm_offset ( key ) % GCM_BLOCKSIZE ) == 0 );

	/* Multiply using the 64-bit algorithm */
	asm ( /* Load hash key, load and swap data value */
	      "ld1 {%6.16b}, %0\n\t"
	      "ld1 {%1.16b}, %7\n\t"
	      "rev64 %6.16b, %6.16b\n\t"
	      "ext %2.16b, %6.16b, %6.16b, #8\n\t"
	      /* Multiply polynomials */
	      "pmull %3.1q, %1.1d, %2.1d\n\t"
	      "pmull %4.1q, %1.1d, %6.1d\n\t"
	      "pmull2 %6.1q, %1.2d, %6.2d\n\t"
	      "pmull2 %5.1q, %1.2d, %2.2d\n\t"
	      "eor %4.16b, %4.16b, %6.16b\n\t"
	      /* Multiprecision REDC() step 1 */
	      "pmull %6.1q, %3.1d, %8.1d\n\t"
	      "eor %4.16b, %4.16b, %6.16b\n\t"
	      "ext %3.16b, %3.16b, %3.16b, #8\n\t"
	      "eor %4.16b, %4.16b, %3.16b\n\t"
	      /* Multiprecision REDC() step 2 */
	      "pmull %6.1q, %4.1d, %8.1d\n\t"
	      "eor %5.16b, %5.16b, %6.16b\n\t"
	      "ext %5.16b, %5.16b, %5.16b, #8\n\t"
	      "eor %5.16b, %5.16b, %4.16b\n\t"
	      /* Swap and save data value */
	      "rev64 %5.16b, %5.16b\n\t"
	      "st1 {%5.16b}, %0\n\t"
	      : "+m" ( *poly ),
		"=&w" ( rhash ),
		"=&w" ( rval ),
		"=&w" ( rlo ),
		"=&w" ( rmid ),
		"=&w" ( rhi ),
		"=&w" ( rtmp )
	      : "m" ( gcm->key ),
		"w" ( GCM_REVPOLY64 ) );
}

/**
 * Enable hardware acceleration (if supported)
 *
 */
void gcm_accelerate ( void ) {
	uint64_t aa64isar0;

	/* Read ID_AA64ISAR0_EL1 (will be emulated at EL0) */
	asm ( "mrs %0, ID_AA64ISAR0_EL1" : "=r" ( aa64isar0 ) );

	/* Check for GCM instruction support */
	if ( ( aa64isar0 & AA64ISAR0_AES_MASK ) >= AA64ISAR0_AES_GCM ) {
		DBGC ( &aa64isar0, "GCM enabled GCM-CE acceleration\n" );
		gcm_multiply_key = gcm_multiply_pmull;
		gcm_cache_key = gcm_cache_accel;
	}
}
