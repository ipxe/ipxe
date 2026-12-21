/*
 * Copyright (C) 2022 Michael Brown <mbrown@fensystems.co.uk>.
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
 * Galois/Counter Mode (GCM)
 *
 * The GCM algorithm is specified in
 *
 * https://nvlpubs.nist.gov/nistpubs/Legacy/SP/nistspecialpublication800-38d.pdf
 * https://csrc.nist.rip/groups/ST/toolkit/BCM/documents/proposedmodes/gcm/gcm-spec.pdf
 *
 */

#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <byteswap.h>
#include <ipxe/crypto.h>
#include <ipxe/gcm.h>

/**
 * Perform encryption
 *
 * This value is chosen to allow for ANDing with a fragment length.
 */
#define GCM_FL_ENCRYPT 0x00ff

/**
 * Calculate hash over an initialisation vector value
 *
 * The hash calculation for a non 96-bit initialisation vector is
 * identical to the calculation used for additional data, except that
 * the non-additional data length counter is used.
 */
#define GCM_FL_IV 0x0100

/**
 * Context for which multiplication tables are cached
 *
 * GCM operates much more efficiently with a cached multiplication
 * table, which costs 4kB per hash key.  Since this exceeds the
 * available stack space, we place a single 4kB cache in .bss and
 * recalculate the cached values as required.  In the common case of a
 * single HTTPS connection being used to download a (relatively) large
 * file, the same key will be used repeatedly for almost all GCM
 * operations, and so the overhead of recalculation is negligible.
 */
static const struct gcm_context *gcm_cached_ctx;

/**
 * Cached multiplication table (M0) for Shoup's method
 *
 * Each entry within this table represents the result of multiplying
 * the cached hash key by an arbitrary 8-bit polynomial.
 */
static union gcm_block gcm_cached_mult[256];

/**
 * Cached reduction table (R) for Shoup's method
 *
 * Each entry within this table represents the result of multiplying
 * the fixed polynomial x^128 by an arbitrary 8-bit polynomial.  Only
 * the leftmost 16 bits are stored, since all other bits within the
 * result will always be zero.
 */
static uint16_t gcm_cached_reduce[256];

static void gcm_cache_tables ( struct gcm_context *gcm );
static void gcm_multiply_tables ( struct gcm_context *gcm,
				  union gcm_block *poly );

/** GCM hardware acceleration mode has been selected */
static int gcm_selected;

/** Multiply polynomial by hash key in situ */
void ( * gcm_multiply_key ) ( struct gcm_context *gcm,
			      union gcm_block *poly ) = gcm_multiply_tables;

/** Construct cached hash key */
void ( * gcm_cache_key ) ( struct gcm_context *gcm ) = gcm_cache_tables;

/**
 * Reverse bits in a byte
 *
 * @v byte		Byte
 * @ret etyb		Bit-reversed byte
 */
static inline __attribute__ (( always_inline )) uint8_t
gcm_reverse ( const uint8_t byte ) {
	uint8_t etyb = etyb;
	uint8_t mask;

	for ( mask = 1 ; mask ; mask <<= 1 ) {
		etyb <<= 1;
		if ( byte & mask )
			etyb |= 1;
	}
	return etyb;
}

/**
 * Update GCM counter
 *
 * @v ctr		Counter
 * @v delta		Amount to add to counter
 */
static inline __attribute__ (( always_inline )) void
gcm_count ( union gcm_block *ctr, uint32_t delta ) {
	uint32_t *value = &ctr->ctr.value;

	/* Update counter modulo 2^32 */
	*value = cpu_to_be32 ( be32_to_cpu ( *value ) + delta );
}

/**
 * XOR partial data block
 *
 * @v src1		Source buffer 1
 * @v src2		Source buffer 2
 * @v dst		Destination buffer
 * @v len		Length
 */
static inline void gcm_xor ( const void *src1, const void *src2, void *dst,
			     size_t len ) {
	uint8_t *dst_bytes = dst;
	const uint8_t *src1_bytes = src1;
	const uint8_t *src2_bytes = src2;

	/* XOR one byte at a time */
	while ( len-- )
		*(dst_bytes++) = ( *(src1_bytes++) ^ *(src2_bytes++) );
}

/**
 * XOR whole data block in situ
 *
 * @v src		Source block
 * @v dst		Destination block
 */
static inline void gcm_xor_block ( const union gcm_block *src,
				   union gcm_block *dst ) {

	/* XOR whole dwords */
	dst->dword[0] ^= src->dword[0];
	dst->dword[1] ^= src->dword[1];
	dst->dword[2] ^= src->dword[2];
	dst->dword[3] ^= src->dword[3];
}

/**
 * Multiply polynomial by (x)
 *
 * @v mult		Multiplicand
 * @v res		Result
 */
static void gcm_multiply_x ( const union gcm_block *mult,
			     union gcm_block *res ) {
	unsigned int i;
	uint8_t byte;
	uint8_t carry;

	/* Multiply by (x) by shifting all bits rightward */
	for ( i = 0, carry = 0 ; i < sizeof ( res->byte ) ; i++ ) {
		byte = mult->byte[i];
		res->byte[i] = ( ( carry << 7 ) | ( byte >> 1 ) );
		carry = ( byte & 0x01 );
	}

	/* If result overflows, reduce modulo the field polynomial */
	if ( carry )
		res->byte[0] ^= GCM_POLY;
}

/**
 * Construct cached tables
 *
 * @v gcm		GCM context
 */
static void gcm_cache_tables ( struct gcm_context *gcm ) {
	union gcm_block *mult;
	uint16_t reduce;
	unsigned int this;
	unsigned int other;
	unsigned int i;

	/* Calculate M0[1..255] and R[1..255]
	 *
	 * The R[] values are independent of the key, but the overhead
	 * of recalculating them here is negligible and saves on
	 * overall code size since the calculations are related.
	 */
	for ( i = 1 ; i < 256 ; i++ ) {

		/* Reverse bit order to compensate for poor life choices */
		this = gcm_reverse ( i );

		/* Construct entries */
		mult = &gcm_cached_mult[this];
		if ( this & 0x80 ) {

			/* Odd number: entry[i] = entry[i - 1] + poly */
			other = ( this & 0x7f ); /* bit-reversed (i - 1) */
			gcm_xor ( &gcm->key, &gcm_cached_mult[other], mult,
				  sizeof ( *mult ) );
			reduce = gcm_cached_reduce[other];
			reduce ^= be16_to_cpu ( GCM_POLY << 8 );
			gcm_cached_reduce[this] = reduce;

		} else {

			/* Even number: entry[i] = entry[i/2] * (x) */
			other = ( this << 1 ); /* bit-reversed (i / 2) */
			gcm_multiply_x ( &gcm_cached_mult[other], mult );
			reduce = be16_to_cpu ( gcm_cached_reduce[other] );
			reduce >>= 1;
			gcm_cached_reduce[this] = cpu_to_be16 ( reduce );
		}
	}

	/* Record cached context */
	gcm_cached_ctx = gcm;
}

/**
 * Multiply polynomial by (x^8) in situ
 *
 * @v poly		Multiplicand and result
 */
static void gcm_multiply_x_8 ( union gcm_block *poly ) {
	uint8_t *byte;
	uint8_t msb;

	/* Reduction table must already have been calculated */
	assert ( gcm_cached_ctx != NULL );

	/* Record most significant byte */
	byte = &poly->byte[ sizeof ( poly->byte ) - 1 ];
	msb = *byte;

	/* Multiply least significant bytes by shifting */
	for ( ; byte > &poly->byte[0] ; byte-- )
		*byte = *( byte - 1 );
	*byte = 0;

	/* Multiply most significant byte via reduction table */
	poly->word[0] ^= gcm_cached_reduce[msb];
}

/**
 * Multiply polynomial by hash key in situ using cached tables
 *
 * @v gcm		GCM context
 * @v poly		Multiplicand and result
 */
static void gcm_multiply_tables ( struct gcm_context *gcm,
				  union gcm_block *poly ) {
	union gcm_block res;
	uint8_t *byte;

	/* Sanity check */
	assert ( gcm_cache_key == gcm_cache_tables );

	/* Construct tables, if necessary */
	if ( gcm_cached_ctx != gcm )
		gcm_cache_tables ( gcm );

	/* Multiply using Shoup's algorithm */
	byte = &poly->byte[ sizeof ( poly->byte ) - 1 ];
	memcpy ( &res, &gcm_cached_mult[ *byte ], sizeof ( res ) );
	for ( byte-- ; byte >= &poly->byte[0] ; byte-- ) {
		gcm_multiply_x_8 ( &res );
		gcm_xor_block ( &gcm_cached_mult[ *byte ], &res );
	}

	/* Overwrite result */
	memcpy ( poly, &res, sizeof ( *poly ) );
}

/**
 * Construct hardware-accelerated pre-shifted cached key
 *
 * @v gcm		GCM context
 */
void gcm_cache_accel ( struct gcm_context *gcm ) {
	union gcm_block *key = &gcm->key;
	union gcm_block tmp;
	unsigned int toggle;
	uint8_t byte;
	uint8_t carry;
	int i;

	/* Copy key */
	memcpy ( &tmp, &gcm->key, sizeof ( tmp ) );

	/* Reverse byte order on little-endian CPUs */
	toggle = ( ( __BYTE_ORDER == __LITTLE_ENDIAN ) ?
		   ( sizeof ( key->byte ) - 1 ) : 0 );

	/* Divide by (x) by shifting all bits leftward, and correct order */
	for ( i = ( sizeof ( key->byte ) - 1 ), carry = 0 ; i >= 0 ; i-- ) {
		byte = tmp.byte[i];
		key->byte[ i ^ toggle ] = ( carry | ( byte << 1 ) );
		carry = ( byte >> 7 );
	}

	/* If result underflows, reduce modulo the field polynomial */
	if ( carry ) {
		key->byte[ 0 ^ toggle ] ^= ( GCM_POLY << 1 );
		key->byte[ ( sizeof ( key->byte ) - 1 ) ^ toggle ] |= 0x01;
	}
}

/**
 * Construct hash
 *
 * @v gcm		GCM context
 * @v hash		Hash to fill in
 */
static void gcm_hash ( struct gcm_context *gcm, union gcm_block *hash ) {

	/* Construct big-endian lengths block */
	hash->len.add = cpu_to_be64 ( gcm->len.len.add );
	hash->len.data = cpu_to_be64 ( gcm->len.len.data );
	DBGC2 ( gcm, "GCM %p len(A)||len(C):\n", gcm );
	DBGC2_HDA ( gcm, 0, hash, sizeof ( *hash ) );

	/* Update hash */
	gcm_xor_block ( &gcm->hash, hash );
	gcm_multiply_key ( gcm, hash );
	DBGC2 ( gcm, "GCM %p GHASH(H,A,C):\n", gcm );
	DBGC2_HDA ( gcm, 0, hash, sizeof ( *hash ) );
}

/**
 * Encrypt/decrypt/authenticate data
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v src		Input data
 * @v dst		Output data, or NULL to process additional data
 * @v len		Length of data
 * @v flags		Operation flags
 */
static void gcm_process ( struct cipher_algorithm *cipher,
			  struct gcm_context *gcm, const void *src,
			  void *dst, size_t len ) {
	struct cipher_algorithm *raw_cipher = cipher->priv;
	unsigned int flags = gcm->flags;
	void ( * multiply ) ( struct gcm_context *gcm, union gcm_block *poly )
		= gcm_multiply_key;
	union gcm_block tmp;
	uint64_t *total;
	size_t frag_len;
	size_t enc_len;
	unsigned int block;

	/* Calculate block number (for debugging) */
	block = ( ( ( gcm->len.len.add + 8 * sizeof ( tmp ) - 1 ) /
		    ( 8 * sizeof ( tmp ) ) ) +
		  ( ( gcm->len.len.data + 8 * sizeof ( tmp ) - 1 ) /
		    ( 8 * sizeof ( tmp ) ) ) + 1 );

	/* Update total length (in bits) */
	total = ( ( dst || ( flags & GCM_FL_IV ) ) ?
		  &gcm->len.len.data : &gcm->len.len.add );
	*total += ( len * 8 );

	/* Process data */
	for ( ; len ; src += frag_len, len -= frag_len, block++ ) {

		/* Calculate fragment length */
		frag_len = len;
		if ( frag_len > sizeof ( tmp ) )
			frag_len = sizeof ( tmp );

		/* Update hash with input data */
		if ( frag_len == sizeof ( tmp ) ) {
			gcm_xor_block ( src, &gcm->hash );
		} else {
			gcm_xor ( src, &gcm->hash, &gcm->hash, frag_len );
		}

		/* Encrypt/decrypt block, if applicable */
		if ( dst ) {

			/* Increment counter */
			gcm_count ( &gcm->ctr, 1 );

			/* Encrypt counter */
			DBGC2 ( gcm, "GCM %p Y[%d]:\n", gcm, block );
			DBGC2_HDA ( gcm, 0, &gcm->ctr, sizeof ( gcm->ctr ) );
			cipher_encrypt ( raw_cipher, gcm->raw, &gcm->ctr,
					 &tmp, sizeof ( tmp ) );
			DBGC2 ( gcm, "GCM %p E(K,Y[%d]):\n", gcm, block );
			DBGC2_HDA ( gcm, 0, &tmp, sizeof ( tmp ) );

			/* Encrypt/decrypt data */
			gcm_xor ( src, &tmp, dst, frag_len );
			dst += frag_len;

			/* Update hash with encrypted data, if applicable */
			enc_len = ( frag_len & flags );
			if ( enc_len == sizeof ( tmp ) ) {
				gcm_xor_block ( &tmp, &gcm->hash );
			} else {
				gcm_xor ( &tmp, &gcm->hash, &gcm->hash,
					  enc_len );
			}
		}

		/* Update hash */
		multiply ( gcm, &gcm->hash );
		DBGC2 ( gcm, "GCM %p X[%d]:\n", gcm, block );
		DBGC2_HDA ( gcm, 0, &gcm->hash, sizeof ( gcm->hash ) );
	}
}

/**
 * Set key
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v key		Key
 * @v keylen		Key length
 * @ret rc		Return status code
 */
int gcm_setkey ( struct cipher_algorithm *cipher, void *ctx,
		 const void *key, size_t keylen ) {
	struct cipher_algorithm *raw_cipher = cipher->priv;
	struct gcm_context *gcm = gcm_context ( ctx );
	int rc;

	/* Attempt (once) to enable GCM hardware acceleration */
	if ( ! gcm_selected ) {
		gcm_accelerate();
		gcm_selected = 1;
	}

	/* Initialise GCM context */
	memset ( gcm, 0, sizeof ( *gcm ) );

	/* Set underlying block cipher key */
	if ( ( rc = cipher_setkey ( raw_cipher, gcm->raw, key,
				    keylen ) ) != 0 )
		return rc;

	/* Construct GCM hash key */
	cipher_encrypt ( raw_cipher, gcm->raw, &gcm->ctr, &gcm->key,
			 sizeof ( gcm->key ) );
	DBGC2 ( gcm, "GCM %p H:\n", gcm );
	DBGC2_HDA ( gcm, 0, &gcm->key, sizeof ( gcm->key ) );

	/* Reset counter */
	gcm->ctr.ctr.value = cpu_to_be32 ( 1 );

	/* Construct cached key */
	gcm_cache_key ( gcm );

	return 0;
}

/**
 * Set initialisation vector
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v iv		Initialisation vector
 * @v ivlen		Initialisation vector length
 * @ret rc		Return status code
 */
int gcm_setiv ( struct cipher_algorithm *cipher, void *ctx,
		const void *iv, size_t ivlen ) {
	struct gcm_context *gcm = gcm_context ( ctx );

	/* Reset non-key state */
	memset ( gcm, 0, gcm_offset ( key ) );
	build_assert ( gcm_offset ( key ) > gcm_offset ( hash ) );
	build_assert ( gcm_offset ( key ) > gcm_offset ( len ) );
	build_assert ( gcm_offset ( key ) > gcm_offset ( ctr ) );

	/* Reset counter */
	gcm->ctr.ctr.value = cpu_to_be32 ( 1 );

	/* Process initialisation vector */
	if ( ivlen == sizeof ( gcm->ctr.ctr.iv ) ) {

		/* Initialisation vector is exactly 96 bits, use it as-is */
		memcpy ( gcm->ctr.ctr.iv, iv, ivlen );

	} else if ( ivlen ) {

		/* Calculate hash over initialisation vector */
		gcm->flags = GCM_FL_IV;
		gcm_process ( cipher, gcm, iv, NULL, ivlen );
		gcm_hash ( gcm, &gcm->ctr );
		assert ( gcm->len.len.add == 0 );

		/* Reset non-key, non-counter state */
		memset ( gcm, 0, gcm_offset ( ctr ) );
		build_assert ( gcm_offset ( ctr ) > gcm_offset ( hash ) );
		build_assert ( gcm_offset ( ctr ) > gcm_offset ( len ) );
		build_assert ( gcm_offset ( ctr ) < gcm_offset ( key ) );

	} else {

		/* Zero-length IVs are not permitted */
		return -ENOTSUP;
	}

	DBGC2 ( gcm, "GCM %p Y[0]:\n", gcm );
	DBGC2_HDA ( gcm, 0, &gcm->ctr, sizeof ( gcm->ctr ) );
	return 0;
}

/**
 * Encrypt data
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v src		Data to encrypt
 * @v dst		Buffer for encrypted data, or NULL for additional data
 * @v len		Length of data
 */
void gcm_encrypt ( struct cipher_algorithm *cipher, void *ctx,
		   const void *src, void *dst, size_t len ) {
	struct gcm_context *gcm = gcm_context ( ctx );

	/* Process data */
	gcm->flags = GCM_FL_ENCRYPT;
	gcm_process ( cipher, gcm, src, dst, len );
}

/**
 * Decrypt data
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v src		Data to decrypt
 * @v dst		Buffer for decrypted data, or NULL for additional data
 * @v len		Length of data
 */
void gcm_decrypt ( struct cipher_algorithm *cipher, void *ctx,
		   const void *src, void *dst, size_t len ) {
	struct gcm_context *gcm = gcm_context ( ctx );

	/* Process data */
	gcm->flags = 0;
	gcm_process ( cipher, gcm, src, dst, len );
}

/**
 * Generate authentication tag
 *
 * @v cipher		Cipher algorithm
 * @v ctx		Context
 * @v auth		Authentication tag
 */
void gcm_auth ( struct cipher_algorithm *cipher, void *ctx, void *auth ) {
	struct cipher_algorithm *raw_cipher = cipher->priv;
	struct gcm_context *gcm = gcm_context ( ctx );
	union gcm_block *tag = auth;
	union gcm_block tmp;
	uint32_t offset;

	/* Construct hash */
	gcm_hash ( gcm, tag );

	/* Construct encrypted initial counter value */
	memcpy ( &tmp, &gcm->ctr, sizeof ( tmp ) );
	offset = ( ( -gcm->len.len.data ) / ( 8 * sizeof ( tmp ) ) );
	gcm_count ( &tmp, offset );
	cipher_encrypt ( raw_cipher, gcm->raw, &tmp, &tmp, sizeof ( tmp ) );
	DBGC2 ( gcm, "GCM %p E(K,Y[0]):\n", gcm );
	DBGC2_HDA ( gcm, 0, &tmp, sizeof ( tmp ) );

	/* Construct tag */
	gcm_xor_block ( &tmp, tag );
	DBGC2 ( gcm, "GCM %p T:\n", gcm );
	DBGC2_HDA ( gcm, 0, tag, sizeof ( *tag ) );
}

/**
 * Disable hardware acceleration (for testing)
 *
 */
void gcm_decelerate ( void ) {

	/* Restore original algorithm pointers */
	gcm_multiply_key = gcm_multiply_tables;
	gcm_cache_key = gcm_cache_tables;
	DBGC ( &gcm_selected, "GCM disabled hardware acceleration\n" );

	/* Mark hardware acceleration mode as selected */
	gcm_selected = 1;
}

/**
 * Check if hardware acceleration is currently enabled (for testing)
 *
 * @ret is_accelerated	GCM is using hardware acceleration
 */
int gcm_is_accelerated ( void ) {

	/* Check if hardware acceleration is enabled */
	return ( gcm_multiply_key != gcm_multiply_tables );
}
