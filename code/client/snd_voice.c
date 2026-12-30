/*
===========================================================================
Voice chat: the talkers' streams in the mixer, and a resampler

The mixer paints again, at every update, from where the device plays now to some way
ahead (S_GetSoundtime, S_PaintChannels). So a stream is not used up while painted: it is
a ring of samples at the mixer's rate, kept by the time they play at (like the music's
s_rawsamples), and S_VoicePaint adds what lies in the part being painted. What is
written now is heard from the next update on, not after the whole painted stretch.

Everything here runs in the main thread, as the mixer does.
===========================================================================
*/

#include "snd_local.h"
#include "voice_local.h"

/*
===============================================================================

RESAMPLER

A Kaiser-windowed sinc, read from a table of phases with a straight line between two
of them. Its band ends where the lower rate's ends (its stop band starts there: nothing
folds back), flat to about 85% of it.

===============================================================================
*/

#define RS_ZEROS		32		// zero crossings on each side: a transition of 16% of the band
#define RS_CUTOFF		0.92	// of the lower rate's half, the middle of the transition
#define RS_PHASES		128
#define RS_BETA			8.0		// Kaiser window: about 80 dB down outside the band
#define RS_CHUNK		1024	// input samples taken at once
#define RS_KERNELS		4

typedef struct {
	int		inRate, outRate;
	int		half;				// taps on each side
	int		refs;
	float	*table;				// ( RS_PHASES + 1 ) rows of 2 * half taps
} rsKernel_t;

struct voiceResampler_s {
	rsKernel_t	*kernel;
	double		step;			// input samples for an output sample
	double		pos;			// where the next output is, in hist[]
	int			histLen;
	float		hist[1];		// 2 * half + RS_CHUNK
};

static rsKernel_t rsKernels[ RS_KERNELS ];


static double RS_BesselI0( double x ) {
	double sum = 1.0, term = 1.0;
	int k;

	for ( k = 1; k < 32; k++ ) {
		term *= ( x / ( 2.0 * k ) ) * ( x / ( 2.0 * k ) );
		sum += term;
		if ( term < sum * 1e-12 ) {
			break;
		}
	}
	return sum;
}


static rsKernel_t *RS_Kernel( int inRate, int outRate ) {
	rsKernel_t *k, *freeSlot = NULL;
	double fc, x, w, s, norm;
	int i, p, taps;

	for ( i = 0; i < RS_KERNELS; i++ ) {
		k = &rsKernels[ i ];
		if ( k->refs && k->inRate == inRate && k->outRate == outRate ) {
			k->refs++;
			return k;
		}
		if ( !k->refs && !freeSlot ) {
			freeSlot = k;
		}
	}
	if ( !freeSlot ) {
		return NULL;
	}

	k = freeSlot;
	fc = ( outRate < inRate ? (double)outRate / inRate : 1.0 ) * RS_CUTOFF;	// of the input's half
	k->half = (int)ceil( RS_ZEROS / fc );
	taps = 2 * k->half;
	k->table = Z_Malloc( ( RS_PHASES + 1 ) * taps * sizeof( float ) );
	k->inRate = inRate;
	k->outRate = outRate;
	k->refs = 1;

	norm = RS_BesselI0( RS_BETA );
	for ( p = 0; p <= RS_PHASES; p++ ) {
		const double frac = (double)p / RS_PHASES;
		for ( i = 0; i < taps; i++ ) {
			x = ( i - k->half + 1 ) - frac;		// from the output's place, in input samples
			if ( fabs( x ) >= k->half ) {
				w = 0.0;
			} else {
				w = RS_BesselI0( RS_BETA * sqrt( 1.0 - ( x / k->half ) * ( x / k->half ) ) ) / norm;
			}
			s = ( x == 0.0 ) ? 1.0 : sin( M_PI * fc * x ) / ( M_PI * fc * x );
			k->table[ p * taps + i ] = (float)( fc * s * w );
		}
	}
	return k;
}


voiceResampler_t *VoiceResampler_Create( int inRate, int outRate ) {
	voiceResampler_t *rs;
	rsKernel_t *k;

	if ( inRate <= 0 || outRate <= 0 ) {
		return NULL;
	}
	k = RS_Kernel( inRate, outRate );
	if ( !k ) {
		return NULL;
	}
	rs = Z_Malloc( sizeof( *rs ) + ( 2 * k->half + RS_CHUNK ) * sizeof( float ) );
	rs->kernel = k;
	rs->step = (double)inRate / outRate;
	VoiceResampler_Reset( rs );
	return rs;
}


void VoiceResampler_Free( voiceResampler_t *rs ) {
	if ( !rs ) {
		return;
	}
	if ( --rs->kernel->refs == 0 ) {
		Z_Free( rs->kernel->table );
		Com_Memset( rs->kernel, 0, sizeof( *rs->kernel ) );
	}
	Z_Free( rs );
}


void VoiceResampler_Reset( voiceResampler_t *rs ) {
	// half a kernel of silence before the first sample: the output is that much late
	rs->histLen = rs->kernel->half;
	Com_Memset( rs->hist, 0, rs->histLen * sizeof( float ) );
	rs->pos = rs->kernel->half - 1;
}


int VoiceResampler_MaxOut( const voiceResampler_t *rs, int inCount ) {
	return (int)( inCount / rs->step ) + 2;
}


int VoiceResampler_Run( voiceResampler_t *rs, const float *in, int inCount, float *out, int outMax ) {
	const rsKernel_t *k = rs->kernel;
	const int half = k->half, taps = 2 * half;
	int n, done = 0, i, i0, p, drop;
	double t, phase;
	float a, b, frac;

	while ( inCount > 0 ) {
		n = inCount < RS_CHUNK ? inCount : RS_CHUNK;
		Com_Memcpy( rs->hist + rs->histLen, in, n * sizeof( float ) );
		rs->histLen += n;
		in += n;
		inCount -= n;

		// every output whose taps are all there
		for ( t = rs->pos; (int)t + half < rs->histLen; t += rs->step ) {
			const float *x, *h0, *h1;
			i0 = (int)t;
			phase = ( t - i0 ) * RS_PHASES;
			p = (int)phase;
			frac = (float)( phase - p );
			x = rs->hist + i0 - half + 1;
			h0 = k->table + p * taps;
			h1 = h0 + taps;
			a = b = 0.0f;
			for ( i = 0; i < taps; i++ ) {
				a += x[i] * h0[i];
				b += x[i] * h1[i];
			}
			if ( done < outMax ) {
				out[ done++ ] = a + ( b - a ) * frac;
			}
		}
		rs->pos = t;

		// keep what the next outputs still need
		drop = (int)rs->pos - half + 1;
		if ( drop > 0 ) {
			if ( drop > rs->histLen ) {
				drop = rs->histLen;
			}
			memmove( rs->hist, rs->hist + drop, ( rs->histLen - drop ) * sizeof( float ) );
			rs->histLen -= drop;
			rs->pos -= drop;
		}
	}
	return done;
}


/*
===============================================================================

STREAMS

===============================================================================
*/

#define VOICE_RING			16384		// samples at the mixer's rate, a power of two

typedef struct {
	qboolean			active;
	int					start, end;		// the samples written, by the time they play at
	voiceResampler_t	*rs;			// from VOICE_RATE to the mixer's, NULL if they are the same
	float				*ring;			// VOICE_RING
} voiceStream_t;

static voiceStream_t	voiceStreams[ VOICE_STREAMS ];
static int				voiceDmaSpeed;	// the rate the streams were made for


static void S_VoiceFreeStream( voiceStream_t *vs ) {
	VoiceResampler_Free( vs->rs );
	if ( vs->ring ) {
		Z_Free( vs->ring );
	}
	Com_Memset( vs, 0, sizeof( *vs ) );
}


/*
=================
S_VoiceShutdown

Frees every stream (the mixer is going, or its rate changes)
=================
*/
void S_VoiceShutdown( void ) {
	int i;

	for ( i = 0; i < VOICE_STREAMS; i++ ) {
		S_VoiceFreeStream( &voiceStreams[ i ] );
	}
	voiceDmaSpeed = 0;
}


/*
=================
S_VoiceStopAll

Every stream stops where it is (the sounds are stopped, or the mixer's clock started over)
=================
*/
void S_VoiceStopAll( void ) {
	int i;

	for ( i = 0; i < VOICE_STREAMS; i++ ) {
		voiceStreams[ i ].active = qfalse;
	}
}


void S_VoiceStop( int stream ) {
	if ( stream >= 0 && stream < VOICE_STREAMS ) {
		voiceStreams[ stream ].active = qfalse;
	}
}


/*
=================
S_VoicePaintPos

Where the mixer's next paint starts (as S_GetSoundtime puts it): what lies before it
is not heard any more
=================
*/
static int S_VoicePaintPos( void ) {
	if ( dma.submission_chunk < 256 ) {
		return s_soundtime + (int)( Cvar_VariableValue( "s_mixOffset" ) * dma.speed );
	}
	return s_soundtime + dma.submission_chunk;
}


static voiceStream_t *S_VoiceStream( int stream ) {
	voiceStream_t *vs;

	if ( stream < 0 || stream >= VOICE_STREAMS || !dma.speed || !dma.buffer ) {
		return NULL;
	}
	if ( voiceDmaSpeed != dma.speed ) {
		S_VoiceShutdown();
		voiceDmaSpeed = dma.speed;
	}
	vs = &voiceStreams[ stream ];
	// played out
	if ( vs->active && vs->end - S_VoicePaintPos() <= 0 ) {
		vs->active = qfalse;
	}
	return vs;
}


/*
=================
S_VoiceQueued

How many milliseconds of a stream the mixer has still to paint; 0 when it plays nothing
=================
*/
int S_VoiceQueued( int stream ) {
	const voiceStream_t *vs = S_VoiceStream( stream );

	if ( !vs || !vs->active ) {
		return 0;
	}
	return (int)( (int64_t)( vs->end - S_VoicePaintPos() ) * 1000 / dma.speed );
}


/*
=================
S_VoiceWrite

Adds samples of VOICE_RATE to a stream, after what it has; a stream that plays nothing
(or fell behind) starts leadMsec after where the mixer paints next
=================
*/
void S_VoiceWrite( int stream, const float *pcm, int count, int leadMsec ) {
	voiceStream_t *vs = S_VoiceStream( stream );
	float buf[ VOICE_FRAME_SAMPLES * 2 ];
	const float *src;
	int n, i, pos;

	if ( !vs || count <= 0 ) {
		return;
	}

	if ( !vs->ring ) {
		vs->ring = Z_Malloc( VOICE_RING * sizeof( float ) );
		if ( dma.speed != VOICE_RATE ) {
			vs->rs = VoiceResampler_Create( VOICE_RATE, dma.speed );
			if ( !vs->rs ) {
				return;
			}
		}
	}

	pos = S_VoicePaintPos();
	if ( !vs->active || vs->end - pos < 0 ) {
		vs->start = vs->end = pos + leadMsec * dma.speed / 1000;
		vs->active = qtrue;
		if ( vs->rs ) {
			VoiceResampler_Reset( vs->rs );
		}
	}

	while ( count > 0 ) {
		n = count < VOICE_FRAME_SAMPLES ? count : VOICE_FRAME_SAMPLES;
		if ( vs->rs ) {
			src = buf;
			i = VoiceResampler_Run( vs->rs, pcm, n, buf, ARRAY_LEN( buf ) );
		} else {
			src = pcm;
			i = n;
		}
		pcm += n;
		count -= n;

		// never more than the ring holds ahead of the play position
		if ( vs->end + i - s_soundtime > VOICE_RING / 2 ) {
			i = VOICE_RING / 2 - ( vs->end - s_soundtime );
		}
		for ( n = 0; n < i; n++ ) {
			vs->ring[ ( vs->end + n ) & ( VOICE_RING - 1 ) ] = src[ n ];
		}
		if ( i > 0 ) {
			vs->end += i;
		}
	}
}


/*
=================
S_VoicePaint

Adds the streams to the mixer's paint buffer, from the time start to end
=================
*/
void S_VoicePaint( portable_samplepair_t *pb, int start, int end ) {
	int i, t, from, to, v;
	float x;

	if ( voiceDmaSpeed != dma.speed ) {
		return;
	}

	for ( i = 0; i < VOICE_STREAMS; i++ ) {
		const voiceStream_t *vs = &voiceStreams[ i ];
		if ( !vs->active ) {
			continue;
		}
		from = vs->start - start > 0 ? vs->start : start;
		to = vs->end - end < 0 ? vs->end : end;
		// what is older than the ring holds is gone
		if ( to - from > VOICE_RING / 2 ) {
			from = to - VOICE_RING / 2;
		}
		for ( t = from; t - to < 0; t++ ) {
			x = vs->ring[ t & ( VOICE_RING - 1 ) ];
			if ( x > 2.0f ) {
				x = 2.0f;
			} else if ( x < -2.0f ) {
				x = -2.0f;
			}
			v = (int)( x * ( 32767.0f * 256.0f ) );
			pb[ t - start ].left += v;
			pb[ t - start ].right += v;
		}
	}
}
