#ifndef _BITS_GCM_H
#define _BITS_GCM_H

/** @file
 *
 * Generic architecture-specific GCM acceleration
 *
 * This file is included only if the architecture does not provide its
 * own version of this file.
 *
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

/**
 * Enable hardware GCM acceleration
 *
 */
static inline __attribute__ (( always_inline )) void gcm_accelerate ( void ) {

	/* Do nothing */
}

#endif /* _BITS_GCM_H */
