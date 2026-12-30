/*
 * Not part of RNNoise 0.2's release, though its vec.h and vec_neon.h include it (it
 * comes from Opus there): the one macro of it they use. Added for oDFe.
 */
#ifndef OS_SUPPORT_H
#define OS_SUPPORT_H

#include <string.h>

#define OPUS_CLEAR(dst, n) (memset((dst), 0, (n)*sizeof(*(dst))))

#endif
