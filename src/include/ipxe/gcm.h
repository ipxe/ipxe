#ifndef _IPXE_GCM_H
#define _IPXE_GCM_H

/** @file
 *
 * Galois/Counter Mode (GCM)
 *
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

#include <stdint.h>
#include <ipxe/crypto.h>

/**
 * GCM field polynomial
 *
 * GCM treats 128-bit blocks as polynomials in GF(2^128) with the
 * field polynomial p(x) = 1 + x + x^2 + x^7 + x^128.
 *
 * In a somewhat bloody-minded interpretation of "big-endian", the
 * constant term (with degree zero) is arbitrarily placed in the
 * leftmost bit of the big-endian binary representation (i.e. the most
 * significant bit of byte 0), thereby failing to correspond to the
 * bit ordering in any CPU architecture in existence.  This
 * necessitates some wholly gratuitous byte reversals when
 * constructing the multiplication tables, since all CPUs will treat
 * bit 0 as being the least significant bit within a byte.
 *
 * The field polynomial maps to the 128-bit constant
 * 0xe1000000000000000000000000000000 (with the x^128 term outside the
 * 128-bit range), and can therefore be treated as a single-byte
 * value.
 */
#define GCM_POLY 0xe1

/**
 * Hardware acceleration
 *
 * Some CPU architectures provide instructions that perform polynomial
 * multiplication in GF(2) (i.e. multiplication in which carries
 * between bits are discarded).  Due to the pathological bit-ordering
 * choices made by GCM (see above), using these instructions directly
 * would require us to bit-reverse every operand so that the constant
 * term (with degree zero) ends up in bit zero.
 *
 * This bit-reversal can be avoided by exploiting the intrinsic
 * symmetry in polynomial multiplication (for coefficients in any
 * field, not just in GF(2)).  For a polynomial f(x) of degree at most
 * N with coefficients f{i}, define f#[N](x) as the polynomial with
 * reversed coefficients, i.e.:
 *
 *   f(x)     = sum {i=0..N} f{i} * x^i
 *
 *   f#[N](x) = sum {i=0..N} f{N-i} * x^i
 *
 * We can relate a reversed polynomial to the original polynomial via:
 *
 *   f#[N](x) = sum {i=0..N} f{N-i} * x^i
 *            = sum {j=0..N} f{N-(N-j)} * x^(N-j)          (defining j=N-i)
 *            = x^N * sum {j=0..N} f{j} * x^(-j)
 *   f#[N](x) = x^N * f(1/x)                                      (Lemma 1)
 *
 * Reversing a polynomial within a frame larger than its degree
 * introduces a shift (i.e a multiplication by a power of x):
 *
 *   f#[M](x) = x^M * f(1/x)                                   (by lemma 1)
 *            = x^(M-N) * x^N * f(1/x)
 *   f#[M](x) = x^(M-N) * f#[N](x)				  (Lemma 2)
 *
 * Applying lemma 1 twice allows us to show that reversal distributes
 * across multiplication.  For polynomials f(x) and g(x) with degrees
 * of at most N and M respectively:
 *
 *   f#[N](x) * g#[M](x) = x^(N+M) * f(1/x) * g(1/x)
 *   f#[N](x) * g#[M](x) = (f.g)#[N+M](x)                         (lemma 3)
 *
 * We can also show that reversal distributes across a modular
 * equivalence (with a reversed modulus).  For polynomials f(x) and
 * g(x) of degree at most N that are in the same congruence class
 * modulo a polynomial p(x) of degree exactly P:
 *
 *       f(x) ≡ g(x)   (mod p(x))
 *       f(x) = g(x) + k(x) * p(x)    for some k(x) of degree at most (N-P)
 *   f#[N](x) = g#[N](x) + (k.p)#[N](x)              (reversing both sides)
 *            = g#[N](x) + k#[N-P](x) * p#[P](x)               (by lemma 3)
 *   f#[N](x) ≡ g#[N](x)   (mod p#[P](x))                         (lemma 4)
 *
 * Note that N>=P is required to ensure that the reversal k#[N-P](x)
 * is well-defined.  In the case N<P, then the lemma is trivially true
 * since f(x)=g(x) and so f#[N](x)=g#[N](x).
 *
 * The fundamental operation in GCM is to calculate the remainder r(x):
 *
 *                r(x) = h(x) * v(x) mod p(x)
 *
 * where p(x) is an irreducible polynomial with degree P=128 (the GCM
 * polynomial) and both the hash key h(x) and the data value v(x) have
 * degree P-1.  The pathological bit-ordering choices made by GCM mean
 * that we cannot easily perform calculations on values representing
 * h(x) or v(x), but we can perform calculations on their reversals
 * such as h#[P-1](x) and v#[P-1](x).  Note that p#[P](x) is also
 * irreducible, and so the reversed polynomial ring is also a field.
 *
 * Define the utility polynomial u(x) = x, and define the pre-shifted
 * hash key h'(x) as:
 *
 *               h'(x) = (1/x) * h(x) mod p(x)
 *
 * Then we have:
 *
 *           x * h'(x) ≡ h(x)   (mod p(x))
 *        u(x) * h'(x) ≡ h(x)   (mod p(x))
 *
 * and also:
 *
 *            u#[1](x) = 1
 *
 * The first step in the hardware-accelerated calculation is to
 * multiply the reversed pre-shifted hash key h'#[P-1](x) by the
 * reversed data value v#[P-1](x) to obtain the reversed double-width
 * product w#[2P-1](x):
 *
 *         w#[2P-1](x) = h'#[P-1](x) * v#[P-1](x)
 *                     = (h'.v)#[2P-2](x)                      (by lemma 3)
 *                     = u#[1](x) * (h'.v)#[2P-2](x)   (since u#[1](x) = 1)
 *                     = (u.h'.v)#[2P-1](x)                    (by lemma 3)
 *                     ≡ (h.v)#[2P-1](x)   (mod p#[P](x))      (by lemma 4)
 *
 * Note that the pre-shift in the hash key was required to pre-cancel
 * out the extra factor of x introduced by viewing the degree (2P-2)
 * polynomial obtained by multiplying two degree (P-1) polynomials as
 * a reversed double-width polynomial with degree (2P-1).
 *
 * By definition of r(x), we have:
 *
 *            (h.v)(x) ≡ r(x)               (mod p(x))
 *     (h.v)#[2P-1](x) ≡ r#[2P-1](x)        (mod p#[P](x))     (by lemma 4)
 *                     ≡ x^P * r#[P-1](x)   (mod p#[P](x))     (by lemma 2)
 *         w#[2P-1](x) ≡ x^P * r#[P-1](x)   (mod p#[P](x))     (from above)
 *
 * We can therefore find r#[P-1](x) by taking the calculated reversed
 * double-width product w#[2P-1](x) and then adding a carefully chosen
 * multiple of p#[P](x) to make it exactly divisible by x^P.  Dividing
 * by x^P (i.e. ignoring the low P coefficients) then gives exactly
 * the reversed result r#[P-1](x).
 *
 * This algorithm is essentially Montgomery REDC() reduction with the
 * auxiliary modulus x^P.  We can therefore find the solution by first
 * finding the fixed polynomial n'(x) such that:
 *
 *    n'(x) * p#[P](x) ≡ -1   (mod x^P)
 *
 * and then calculating the chosen multiple m(x) as:
 *
 *                m(x) = ((w#[2P-1](x) mod x^P) * n'(x)) mod x^P
 *
 * The expression:
 *
 *         y#[2P-1](x) = w#[2P-1](x) + (m(x) * p#[P](x))
 *
 * is then exactly divisible by x^P (as per the standard REDC()
 * proof), allowing the reversed remainder r#[P-1](x) to be trivially
 * extracted by ignoring the low P coefficients.
 *
 * The overall algorithm therefore takes the reversed input value
 * v#[P-1](x) and calculates the reversed output r#[P-1](x) as:
 *
 * Step 1: multiply the input value v#[P-1](x) by the hash key
 * constant h'#[P-1](x):
 *
 *         w#[2P-1](x) = h'#[P-1](x) * v#[P-1](x)
 *
 * Step 2: multiply low half of w#[2P-1](x) by the constant n'(x) and
 * discard the high half of the result:
 *
 *                m(x) = ((w#[2P-1](x) mod x^P) * n'(x)) mod x^P
 *
 * Step 3: multiply m(x) by the constant p#[P](x) and add this to
 * w#[2P-1](x):
 *
 *         y#[2P-1](x) = w#[2P-1](x) + (m(x) * p#[P](x))
 *
 * Step 4: discard the low (zero) half of y#[2P-1](x) and read out the
 * output value r#[P-1](x):
 *
 *          r#[P-1](x) = y#[2P-1](x) / x^P
 *
 * Applying this to the GCM polynomial (with coefficients in GF(2)):
 *
 *                p(x) = 1 + x + x^2 + x^7 + x^128
 *
 *          p#[128](x) = x^128 + x^127 + x^126 + x^121 + 1
 *
 * For any polynomials f(x) and g(x) with coefficients in GF(2):
 *
 *     (f(x) + g(x))^2 = f(x)^2 + 2 * f(x) * g(x) + g(x)^2
 *                     = f(x)^2 + 0 * f(x) * g(x) + g(x)^2
 *                     = f(x)^2 + g(x)^2
 *
 * i.e. each term may be squared individually since all cross terms
 * disappear.  We therefore have:
 *
 *      (p#[128](x))^2 = x^256 + x^254 + x^252 + x^242 + 1
 *                     ≡ 1    (mod x^128)
 *                     ≡ -1   (mod x^128)             (since 1=-1 in GF(2))
 *
 * i.e. p#[128](x) is its own negative inverse modulo x^128, and so:
 *
 *               n'(x) = p#[128](x)
 *                     = x^128 + x^127 + x^126 + x^121 + 1
 *                     ≡ x^127 + x^126 + x^121 + 1    (mod x^128)
 *
 * For an abstract CPU architecture with 128-bit registers and a full
 * 128x128-bit polynomial multiplication instruction that produces a
 * double-width result across two registers, the 128-bit algorithm may
 * be implemented as:
 *
 *         Rpoly := 0xc200000...000001   # n'(x)==p#[128](x) (mod x^128)
 *         Rhash := h'#[127](x)          # Pre-shifted hash key
 *          Rval := v#[127](x)           # Input data value
 *       Rhi:Rlo := Rhash * Rval         # Multiply together
 *      --:Rmult := Rlo * Rpoly          # Multiply by n'(x) (mod x^128)
 *        Rhi:-- ^= Rmult * Rpoly        # Multiply by p#[128](x) and add
 *           Rhi ^= Rmult                # ...including the x^128 term
 *                                       # ...ignoring the (zero) low half
 *    r#[127](x) := Rhi                  # Output result value
 *
 * For an abstract CPU architecture with 128-bit registers but with
 * only a 64x64-bit polynomial multiplication instruction, we may use
 * a two-step multiprecision REDC() with the base x^64.  With this
 * base, we may observe that:
 *
 *               n'(x) = p#[128](x)
 *                     = x^128 + x^127 + x^126 + x^121 + 1
 *                     ≡ 1   (mod x^64)
 *
 * The multiplication by n'(x) then becomes a no-op and may be elided
 * completely.  Similarly, the low 64-bit portion of p#[128](x) also
 * has the value 1, as does the 64-bit portion representing the x^128
 * term, and so only a single 64x64-bit multiplication is actually
 * required when multiplying p#[128](x) by a 64-bit value.
 *
 * The 64-bit algorithm may therefore be implemented as:
 *
 *         Rpoly := 0xc200000...000001   # n'(x)==p#[128](x) (mod x^128)
 *         Rhash := h'#[127](x)          # Pre-shifted hash key
 *          Rval := v#[127](x)           # Input data value
 *           Rlo := Rhash[lo] * Rval[lo] # Multiply together (in parts)
 *           Rhi := Rhash[hi] * Rval[hi] # ...with result split across:
 *          Rmid := Rhash[lo] * Rval[hi] #      <-- Rhi --><-- Rlo -->
 *          Rmid ^= Rhash[hi] * Rval[lo] #      <-0-><-- Rmid --><-0->
 *          Rmid ^= Rlo[lo] * Rpoly[hi]  # Multiply by p#[128](x) and add
 *          Rmid ^= (Rlo << 64)          # ...including the x^128 term
 *          Rmid ^= (Rlo >> 64)          # Merge Rlo[hi] into Rmid
 *           Rhi ^= Rmid[lo] * Rpoly[hi] # Multiply by p#[128](x) and add
 *           Rhi ^= (Rmid << 64)         # ...including the x^128 term
 *           Rhi ^= (Rmid >> 64)         # Merge Rmid[hi] into Rhi
 *    r#[127](x) := Rhi                  # Output result value
 *
 * Note that each paired (R << 64) ^ (R >> 64) can be combined into a
 * single operation that swaps two halves of a 128-bit register (or
 * that equivalently performs a 64-bit rotation), and that one of the
 * two swaps can be elided completely by choosing to swap Rmid rather
 * than Rlo:
 *
 *         Rpoly := 0xc200000...000001   # n'(x)==p#[128](x) (mod x^128)
 *         Rhash := h'#[127](x)          # Pre-shifted hash key
 *          Rval := v#[127](x)           # Input data value
 *           Rlo := Rhash[lo] * Rval[lo] # Multiply together (in parts)
 *           Rhi := Rhash[hi] * Rval[hi] # ...with result split across:
 *          Rmid := Rhash[lo] * Rval[hi] #      <-- Rhi --><-- Rlo -->
 *          Rmid ^= Rhash[hi] * Rval[lo] #      <-0-><-- Rmid --><-0->
 *          Rmid ^= Rlo[lo] * Rpoly[hi]  # Multiply by p#[128](x) and add
 *          Rmid := swap64(Rmid)         # ...swapping Rmid[hi] and Rmid[lo]
 *          Rmid ^= Rlo                  # ...add x^128 term and merge Rlo[hi]
 *           Rhi ^= Rmid[hi] * Rpoly[hi] # Multiply by p#[128](x) and add
 *           Rhi ^= Rmid                 # ...add x^128 term and merge Rmid[hi]
 *    r#[127](x) := Rhi                  # Output result value
 *
 * Only the high half of Rpoly is ever used in the 64-bit algorithm,
 * and so only the 64-bit constant 0xc200000000000000 is needed in
 * practice.
 */
#define GCM_REVPOLY64 0xc200000000000000ULL

/** A GCM counter */
struct gcm_counter {
	/** Initialisation vector */
	uint8_t iv[12];
	/** Counter value */
	uint32_t value;
} __attribute__ (( packed ));

/** A GCM length pair */
struct gcm_lengths {
	/** Additional data length */
	uint64_t add;
	/** Data length */
	uint64_t data;
} __attribute__ (( packed ));

/** A GCM block */
union gcm_block {
	/** Raw bytes */
	uint8_t byte[16];
	/** Raw words */
	uint16_t word[8];
	/** Raw dwords */
	uint32_t dword[4];
	/** Counter */
	struct gcm_counter ctr;
	/** Lengths */
	struct gcm_lengths len;
} __attribute__ (( packed ));

/** GCM block size */
#define GCM_BLOCKSIZE sizeof ( union gcm_block )

/** GCM context */
struct gcm_context {
	/** Accumulated hash (X) */
	union gcm_block hash;
	/** Accumulated lengths */
	union gcm_block len;
	/** Counter (Y) */
	union gcm_block ctr;
	/** Hash key (H) */
	union gcm_block key;
	/** Processing flags */
	unsigned int flags;
	/** Underlying cipher context */
	uint8_t raw[0];
};

/** GCM context size (including alignment padding) */
#define GCM_CTX_SIZE ( sizeof ( struct gcm_context ) + GCM_BLOCKSIZE - 1 )

/**
 * Align GCM context
 *
 * @v ctx		Context
 * @ret gcm		GCM context
 */
static inline struct gcm_context * gcm_context ( void *ctx ) {

	return ( ( struct gcm_context * )
		 ( ( ( ( intptr_t ) ctx ) + GCM_BLOCKSIZE - 1 ) &
		   ~( GCM_BLOCKSIZE - 1 ) ) );
}

/** Offset of a field within GCM context */
#define gcm_offset( field ) offsetof ( struct gcm_context, field )

extern void ( * gcm_multiply_key ) ( struct gcm_context *gcm,
				     union gcm_block *poly );
extern void ( * gcm_cache_key ) ( struct gcm_context *gcm );

extern void gcm_cache_accel ( struct gcm_context *gcm );
extern int gcm_setkey ( struct cipher_algorithm *cipher, void *ctx,
			const void *key, size_t keylen );
extern int gcm_setiv ( struct cipher_algorithm *cipher, void *ctx,
		       const void *iv, size_t ivlen );
extern void gcm_encrypt ( struct cipher_algorithm *cipher, void *ctx,
			  const void *src, void *dst, size_t len );
extern void gcm_decrypt ( struct cipher_algorithm *cipher, void *ctx,
			  const void *src, void *dst, size_t len );
extern void gcm_auth ( struct cipher_algorithm *cipher, void *ctx,
		       void *auth );

/**
 * Create a GCM mode of behaviour of an existing cipher
 *
 * @v _gcm_name		Name for the new GCM cipher
 * @v _gcm_cipher	New cipher algorithm
 * @v _raw_cipher	Underlying cipher algorithm
 * @v _raw_ctxsize	Underlying cipher context size
 * @v _blocksize	Cipher block size
 */
#define GCM_CIPHER( _gcm_name, _gcm_cipher, _raw_cipher, _raw_ctxsize,	\
		    _blocksize )					\
static_assert ( _blocksize == GCM_BLOCKSIZE );				\
struct cipher_algorithm _gcm_cipher = {					\
	.name		= #_gcm_name,					\
	.ctxsize	= ( GCM_CTX_SIZE + _raw_ctxsize ),		\
	.blocksize	= 1,						\
	.alignsize	= GCM_BLOCKSIZE,				\
	.authsize	= GCM_BLOCKSIZE,				\
	.confidential	= 1,						\
	.setkey		= gcm_setkey,					\
	.setiv		= gcm_setiv,					\
	.encrypt	= gcm_encrypt,					\
	.decrypt	= gcm_decrypt,					\
	.auth		= gcm_auth,					\
	.priv		= &_raw_cipher,					\
};

/* Allow for architecture-specific hardware acceleration */
#include <bits/gcm.h>

void gcm_accelerate ( void );
extern void gcm_decelerate ( void );
extern int gcm_is_accelerated ( void );

#endif /* _IPXE_GCM_H */
