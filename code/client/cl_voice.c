/*
===========================================================================
Voice chat, the client's part

Talking: the microphone (VoiceIn_*, 48 kHz once resampled) is taken in blocks of 10 ms:
a high-pass, RNNoise's noise suppression (which also says how sure it is that someone
speaks), an automatic gain and a soft limiter. Frames of 20 ms go out as Opus while the
push-to-talk key is held (+voice) or, in voice activation, while speech is heard. They
go to the server in datagrams of their own (qcommon/voice.h), which hands them on.

Listening: each talker's frames wait in a small jitter buffer, as deep as the network's
jitter asks for, and are decoded as the mixer's stream for that talker runs short
(snd_voice.c); a lost frame is made from the next one's redundancy or Opus' concealment.

Nothing is sent before the server said it relays voice (sv_voice in its serverinfo, then
its welcome), nothing is taken from the microphone unless there is a way to talk, and
nothing of it goes into a demo.
===========================================================================
*/

#include "client.h"
#include "voice_local.h"
#include "../libopus/include/opus.h"
#include "../librnnoise/include/rnnoise.h"

#define VOICE_CS_PLAYERS		544		// baseq3's and DeFRaG's CS_PLAYERS: the players' names

#define VOICE_HELLO_MSEC		3000	// a hello this often while on a server that relays voice
#define VOICE_HELLO_MIN_MSEC	400		// and not sooner than this after the last (the server drops those within 250)
#define VOICE_WELCOME_TIMEOUT	10000	// voice is on while the server answered within this
#define VOICE_RETRY_MSEC		5000	// a microphone that failed to open is tried again after this
#define VOICE_BIND_MSEC			1000	// how often the push-to-talk key's binding is looked for

#define VOICE_SLOTS				16		// frames a talker's jitter buffer holds, a power of two
#define VOICE_MAX_WAIT_MSEC		100		// the longest a spurt waits for the network's unevenness
#define VOICE_MAX_LATE_BOOST	6		// steps of VOICE_FRAME_MS / 2 added after frames came too late
#define VOICE_MAX_FRAME_MSEC	50		// client frames longer than this are not planned for
#define VOICE_FREE_MSEC			30000	// a silent talker's decoder is freed after this
#define VOICE_TALKING_MSEC		300		// a talker shows as talking until this long after sound

#define VOICE_BLOCK				480		// 10 ms, RNNoise's frame
#define VOICE_PTT_TAIL_MSEC		150		// the voice still goes out this long after the key is let go
#define VOICE_VA_HANG_MSEC		400		// voice activation stays open this long after speech
#define VOICE_MAX_BACKLOG		( VOICE_RATE / 5 )	// more waiting than this (a long frame) and the oldest goes

typedef struct {
	qboolean	used;
	int			seq;
	int			flags;
	int			len;
	byte		data[ VOICE_MAX_PAYLOAD ];
} voiceSlot_t;

typedef struct {
	OpusDecoder	*dec;
	voiceSlot_t	slot[ VOICE_SLOTS ];
	int			buffered;		// slots used

	qboolean	playing;		// decoding into its stream
	qboolean	written;		// something of this spurt went into the stream
	int			nextSeq;		// the frame to play next
	int			concealed;		// frames in a row made up for lack of one
	int			stretched;		// of those, made up while the frame was still waited for
	qboolean	wasLate;		// a frame came too late in this spurt
	int			firstArrival;	// of the frame that started the buffering
	int			lastArrival;
	int			lastSeq;		// of the newest frame come
	float		jitter;			// milliseconds, as RFC 3550 counts it
	int			lateBoost;		// steps of half a frame more waited after spurts with frames too late

	int			heardTime;		// when a frame last had sound in it
	float		level;			// 0..1 of the last frame
} voiceTalker_t;

static voiceTalker_t	*talkers[ VOICE_STREAMS ];

// the client's frame times: the mixer has to have enough to last until the next frame
static struct {
	int			lastFrame;
	float		avg, dev;		// milliseconds, smoothed
} vframe;

// the connection's state
static struct {
	int			helloTime;
	qboolean	helloNow;		// say hello at once (the mutes changed)
	qboolean	listening;		// the last hello said so
	int			welcomeTime;
	int			maxBitrate;
	qboolean	adminMuted;
	unsigned	muted[2];		// talkers not heard, by client number
	float		volume[ MAX_CLIENTS ];
	qboolean	modOverlay;		// the cgame draws who talks: the engine does not
} vnet;

// the microphone's
static struct {
	qboolean			open;
	int					failTime;
	int					rate;
	voiceResampler_t	*rs;

	float				in[ VOICE_MAX_BACKLOG + VOICE_BLOCK ];	// 48 kHz, waiting for a block
	int					inLen;
	float				frame[ VOICE_FRAME_SAMPLES ];
	int					frameLen;
	float				frameVad;
	float				prev[ VOICE_FRAME_SAMPLES ];		// the frame before, sent first when voice activation opens
	qboolean			havePrev;

	DenoiseState		*denoise;
	float				hpX[2], hpY[2];
	float				speechLevel;	// dBFS of speech, for the gain
	float				agcGain;		// dB
	int					speechBlocks;	// blocks of speech heard since the microphone opened

	OpusEncoder			*enc;
	OpusEncoder			*testEnc;
	OpusDecoder			*testDec;
	int					bitrate;

	qboolean			sending;
	int					seq;
	int					talkUntil;		// push-to-talk's tail, voice activation's hang
	int					level;			// 0..100 for the meter
	float				vad;			// how sure it is that someone speaks, of the last frame
	int					bindTime;
	qboolean			bound;			// a key is bound to +voice
} vmic;

static cvar_t	*cl_voice;
static cvar_t	*cl_voiceMode;
static cvar_t	*cl_voiceBitrate;
static cvar_t	*cl_voiceGain;
static cvar_t	*cl_voiceAGC;
static cvar_t	*cl_voiceNoiseSuppress;
static cvar_t	*cl_voiceThreshold;
static cvar_t	*cl_voiceDevice;
static cvar_t	*cl_voiceOverlay;
static cvar_t	*cl_voiceTest;
static cvar_t	*s_voiceVolume;

// high-pass, 2nd order Butterworth at 90 Hz for 48 kHz: rumble, wind and DC out
static const float hpB[3] = { 0.991704f, -1.983408f, 0.991704f };
static const float hpA[2] = { -1.983339f, 0.983477f };


/*
===============================================================================

THE SERVER

===============================================================================
*/

/*
=================
CL_VoiceServer

The server relays voice: it is in the game and says so in its serverinfo
=================
*/
static qboolean CL_VoiceServer( void ) {
	const char *info;

	if ( cls.state != CA_ACTIVE || clc.demoplaying ) {
		return qfalse;
	}
	info = cl.gameState.stringData + cl.gameState.stringOffsets[ CS_SERVERINFO ];
	return atoi( Info_ValueForKey( info, "sv_voice" ) ) > 0;
}


/*
=================
CL_VoiceOn

The server answered the last hellos: voice goes both ways
=================
*/
static qboolean CL_VoiceOn( void ) {
	return vnet.welcomeTime && Sys_Milliseconds() - vnet.welcomeTime < VOICE_WELCOME_TIMEOUT && CL_VoiceServer();
}


static void CL_VoiceSend( const byte *data, int size ) {
	NET_SendPacket( NS_CLIENT, size, data, &clc.netchan.remoteAddress );
}


/*
=================
CL_VoiceHello
=================
*/
static void CL_VoiceHello( qboolean listen ) {
	byte out[ VOICE_HELLO_SIZE ];

	Voice_PutHeader( out, VOICE_HELLO );
	Voice_Put32( out + VOICE_HEADER_SIZE, Voice_Key( clc.challenge ) );
	out[ VOICE_HEADER_SIZE + 4 ] = (byte)clc.clientNum;
	out[ VOICE_HEADER_SIZE + 5 ] = VOICE_PROTOCOL;
	out[ VOICE_HEADER_SIZE + 6 ] = listen ? VOICE_HELLO_LISTEN : 0;
	Voice_Put32( out + VOICE_HEADER_SIZE + 7, vnet.muted[0] );
	Voice_Put32( out + VOICE_HEADER_SIZE + 11, vnet.muted[1] );
	CL_VoiceSend( out, sizeof( out ) );

	vnet.helloTime = Sys_Milliseconds();
	vnet.helloNow = qfalse;
	vnet.listening = listen;
}


/*
===============================================================================

LISTENING

===============================================================================
*/

static void CL_VoiceFreeTalker( int n ) {
	voiceTalker_t *t = talkers[ n ];

	if ( !t ) {
		return;
	}
	if ( t->dec ) {
		opus_decoder_destroy( t->dec );
	}
	Z_Free( t );
	talkers[ n ] = NULL;
	S_VoiceStop( n );
}


static voiceTalker_t *CL_VoiceTalker( int n ) {
	voiceTalker_t *t = talkers[ n ];
	int err;

	if ( t ) {
		return t;
	}
	t = Z_Malloc( sizeof( *t ) );
	t->dec = opus_decoder_create( VOICE_RATE, 1, &err );
	if ( err != OPUS_OK || !t->dec ) {
		Z_Free( t );
		return NULL;
	}
	talkers[ n ] = t;
	return t;
}


// what is buffered, dropped (a mute, or the talker started over)
static void CL_VoiceClearTalker( voiceTalker_t *t, int n ) {
	int i;

	for ( i = 0; i < VOICE_SLOTS; i++ ) {
		t->slot[ i ].used = qfalse;
	}
	t->buffered = 0;
	t->playing = qfalse;
	t->concealed = 0;
	t->stretched = 0;
	S_VoiceStop( n );
}


// the oldest frame buffered (there is one)
static int CL_VoiceOldest( const voiceTalker_t *t ) {
	int i, oldest = -1;

	for ( i = 0; i < VOICE_SLOTS; i++ ) {
		if ( t->slot[ i ].used && ( oldest < 0 || (short)( t->slot[ i ].seq - oldest ) < 0 ) ) {
			oldest = t->slot[ i ].seq;
		}
	}
	return oldest;
}


static qboolean CL_VoiceMuted( int n ) {
	return ( vnet.muted[ n >> 5 ] & ( 1u << ( n & 31 ) ) ) != 0;
}


/*
=================
CL_VoiceReceive

A talker's frame from the server: into its jitter buffer
=================
*/
static void CL_VoiceReceive( const byte *p, int size ) {
	const int n = p[ VOICE_HEADER_SIZE + 4 ];
	const int seq = Voice_Get16( p + VOICE_HEADER_SIZE + 5 );
	const int flags = p[ VOICE_HEADER_SIZE + 7 ];
	const int len = Voice_Get16( p + VOICE_HEADER_SIZE + 8 );
	const byte *data = p + VOICE_AUDIO_HEAD;
	const int now = Sys_Milliseconds();
	voiceTalker_t *t;
	voiceSlot_t *s;
	int d;

	if ( len < 1 || len > VOICE_MAX_PAYLOAD || VOICE_AUDIO_HEAD + len != size ) {
		return;
	}
	if ( n >= MAX_CLIENTS || n == clc.clientNum || CL_VoiceMuted( n ) || !cl_voice->integer ) {
		return;
	}
	// only frames of 20 ms: what is decoded always fits
	if ( opus_packet_get_nb_samples( data, len, VOICE_RATE ) != VOICE_FRAME_SAMPLES ) {
		return;
	}

	t = CL_VoiceTalker( n );
	if ( !t ) {
		return;
	}

	if ( t->playing ) {
		d = (short)( seq - t->nextSeq );
		if ( d < 0 ) {
			t->wasLate = qtrue;		// too late: its time was made up already
			return;
		}
		if ( d >= VOICE_SLOTS ) {
			if ( !( flags & VOICE_AUDIO_START ) ) {
				return;
			}
			CL_VoiceClearTalker( t, n );	// the talker started over
		}
	} else if ( t->buffered ) {
		// waiting to play: the frames have to be near the oldest
		d = (short)( seq - CL_VoiceOldest( t ) );
		if ( d >= VOICE_SLOTS || d <= -VOICE_SLOTS ) {
			if ( !( flags & VOICE_AUDIO_START ) ) {
				return;
			}
			CL_VoiceClearTalker( t, n );
		}
	}

	if ( !t->playing && !t->buffered ) {
		t->firstArrival = now;
	}

	s = &t->slot[ seq & ( VOICE_SLOTS - 1 ) ];
	if ( s->used ) {
		if ( s->seq == seq ) {
			return;		// came twice
		}
	} else {
		t->buffered++;
	}
	s->used = qtrue;
	s->seq = seq;
	s->flags = flags;
	s->len = len;
	Com_Memcpy( s->data, data, len );

	// the jitter, from frames that follow each other within a talk spurt
	if ( t->lastArrival && !( flags & VOICE_AUDIO_START ) && now - t->lastArrival < 500 ) {
		d = (short)( seq - t->lastSeq );
		if ( d > 0 && d < VOICE_SLOTS ) {
			const float D = (float)( ( now - t->lastArrival ) - d * VOICE_FRAME_MS );
			t->jitter += ( fabs( D ) - t->jitter ) / 16.0f;
		}
	}
	if ( !t->lastArrival || (short)( seq - t->lastSeq ) > 0 || now - t->lastArrival >= 500 ) {
		t->lastSeq = seq;
	}
	t->lastArrival = now;
}


/*
=================
CL_VoiceCushion

How much decoded voice a stream needs ahead of the mixer, in milliseconds: what is
written in a frame is painted in that frame's sound update, and has to last until the
next one's (one frame time on, plus the frame the play position was read in)
=================
*/
static int CL_VoiceCushion( void ) {
	float frame = vframe.avg + 2.0f * vframe.dev;

	if ( frame < 4.0f ) {
		frame = 4.0f;
	} else if ( frame > VOICE_MAX_FRAME_MSEC ) {
		frame = VOICE_MAX_FRAME_MSEC;
	}
	return (int)( 2.0f * frame ) + 5;
}


static voiceSlot_t *CL_VoiceSlot( voiceTalker_t *t, int seq ) {
	voiceSlot_t *s = &t->slot[ seq & ( VOICE_SLOTS - 1 ) ];
	return ( s->used && s->seq == seq ) ? s : NULL;
}


/*
=================
CL_VoicePlayout

Decodes a talker's frames while its stream runs short. A frame that has come goes in
as soon as the stream has room for it; one that has not is made up only when the
stream cannot wait for it any longer.
=================
*/
static void CL_VoicePlayout( int n ) {
	voiceTalker_t *t = talkers[ n ];
	float pcm[ VOICE_FRAME_SAMPLES ];
	const int now = Sys_Milliseconds();
	const int cushion = CL_VoiceCushion();
	voiceSlot_t *s, *next;
	int target, excess, i, samples, flags, guard, queued;
	qboolean advance;
	float gain, sum, wait;

	if ( !t ) {
		return;
	}

	// a spurt waits this long after its first frame came (twice the jitter, more after
	// frames came too late), and as many frames as that is are kept buffered
	wait = 2.0f * t->jitter + t->lateBoost * ( VOICE_FRAME_MS / 2 );
	if ( wait > VOICE_MAX_WAIT_MSEC ) {
		wait = VOICE_MAX_WAIT_MSEC;
	}
	target = 1 + (int)ceil( wait / VOICE_FRAME_MS );

	if ( !t->playing ) {
		qboolean ended = qfalse;
		if ( !t->buffered ) {
			if ( now - t->lastArrival > VOICE_FREE_MSEC ) {
				CL_VoiceFreeTalker( n );
			}
			return;
		}
		// whether the spurt is all there
		for ( i = 0; i < VOICE_SLOTS; i++ ) {
			if ( t->slot[ i ].used && ( t->slot[ i ].flags & VOICE_AUDIO_END ) ) {
				ended = qtrue;
			}
		}
		if ( t->buffered < target && now - t->firstArrival < wait && !ended ) {
			return;
		}
		t->playing = qtrue;
		t->written = qfalse;
		t->nextSeq = CL_VoiceOldest( t );
		t->concealed = 0;
		t->stretched = 0;
		// frames late in the last spurt: wait a little longer from now on; none: a
		// little less (a step a spurt)
		if ( t->wasLate ) {
			if ( t->lateBoost < VOICE_MAX_LATE_BOOST ) {
				t->lateBoost++;
			}
		} else if ( t->lateBoost > 0 ) {
			t->lateBoost--;
		}
		t->wasLate = qfalse;
	}

	// a burst came: do not lag behind it for the rest of the spurt; the stream ran dry
	// (the game stalled): the sound broke off already, so what waited too long goes
	excess = ( t->written && S_VoiceQueued( n ) == 0 ) ? target : target + 4;
	for ( guard = 0; t->buffered > excess && guard < 2 * VOICE_SLOTS; guard++ ) {
		s = CL_VoiceSlot( t, t->nextSeq );
		if ( s ) {
			// decoded and not played: the decoder goes on from it
			if ( opus_decode_float( t->dec, s->data, s->len, pcm, VOICE_FRAME_SAMPLES, 0 ) < 0 ) {
				opus_decoder_ctl( t->dec, OPUS_RESET_STATE );
			}
			s->used = qfalse;
			t->buffered--;
		}
		t->nextSeq = ( t->nextSeq + 1 ) & 0xffff;
	}

	gain = s_voiceVolume->value * vnet.volume[ n < MAX_CLIENTS ? n : 0 ];

	for ( guard = 0; t->playing && guard < VOICE_SLOTS + 4; guard++ ) {
		queued = S_VoiceQueued( n );
		if ( queued >= cushion + VOICE_FRAME_MS ) {
			break;
		}
		flags = 0;
		advance = qtrue;
		s = CL_VoiceSlot( t, t->nextSeq );
		if ( !s && t->stretched && t->buffered ) {
			// what was waited for did not come and a later frame did: it is lost, and
			// what was made up while waiting stands for it
			t->nextSeq = ( t->nextSeq + 1 ) & 0xffff;
			t->stretched--;
			continue;
		}
		if ( !s && queued >= cushion ) {
			break;		// not there yet, and not due yet
		}
		if ( s ) {
			if ( s->flags & VOICE_AUDIO_START ) {
				opus_decoder_ctl( t->dec, OPUS_RESET_STATE );
			}
			samples = opus_decode_float( t->dec, s->data, s->len, pcm, VOICE_FRAME_SAMPLES, 0 );
			flags = s->flags;
			s->used = qfalse;
			t->buffered--;
			t->concealed = 0;
			t->stretched = 0;
		} else if ( t->buffered ) {
			// lost, as a later one came: the later one's redundancy, or Opus' guess
			next = CL_VoiceSlot( t, ( t->nextSeq + 1 ) & 0xffff );
			if ( next && !( next->flags & VOICE_AUDIO_START ) ) {
				samples = opus_decode_float( t->dec, next->data, next->len, pcm, VOICE_FRAME_SAMPLES, 1 );
			} else {
				samples = opus_decode_float( t->dec, NULL, 0, pcm, VOICE_FRAME_SAMPLES, 0 );
			}
			t->concealed++;
		} else {
			// nothing more: the network holds it back (the voice gets that much later,
			// the frame is still waited for), or the talker stopped and its last frame
			// was lost; guess a little, then fade out
			if ( t->concealed >= 3 ) {
				t->playing = qfalse;
				break;
			}
			samples = opus_decode_float( t->dec, NULL, 0, pcm, VOICE_FRAME_SAMPLES, 0 );
			t->concealed++;
			t->stretched++;
			t->wasLate = qtrue;
			advance = qfalse;
			if ( t->concealed == 3 ) {
				flags = VOICE_AUDIO_END;
			}
		}
		if ( advance ) {
			t->nextSeq = ( t->nextSeq + 1 ) & 0xffff;
		}

		if ( samples != VOICE_FRAME_SAMPLES ) {
			opus_decoder_ctl( t->dec, OPUS_RESET_STATE );
			CL_VoiceClearTalker( t, n );
			break;
		}

		sum = 0.0f;
		for ( i = 0; i < VOICE_FRAME_SAMPLES; i++ ) {
			sum += pcm[ i ] * pcm[ i ];
			pcm[ i ] *= gain;
		}
		if ( flags & VOICE_AUDIO_END ) {
			for ( i = 0; i < VOICE_FRAME_SAMPLES; i++ ) {
				pcm[ i ] *= 1.0f - (float)i / VOICE_FRAME_SAMPLES;
			}
		}
		t->level = sqrt( sum / VOICE_FRAME_SAMPLES );
		if ( !t->concealed && t->level > 0.003f ) {		// about -50 dBFS
			t->heardTime = now;
		}

		S_VoiceWrite( n, pcm, VOICE_FRAME_SAMPLES, cushion );
		t->written = qtrue;

		if ( flags & VOICE_AUDIO_END ) {
			t->playing = qfalse;
		}
	}
}


static qboolean CL_VoiceTalking( int n ) {
	const voiceTalker_t *t = talkers[ n ];
	return t && t->heardTime && Sys_Milliseconds() - t->heardTime < VOICE_TALKING_MSEC;
}


/*
===============================================================================

TALKING

===============================================================================
*/

static void CL_VoiceCloseMic( void ) {
	if ( vmic.open ) {
		VoiceIn_Close();
	}
	VoiceResampler_Free( vmic.rs );
	if ( vmic.denoise ) {
		rnnoise_destroy( vmic.denoise );
	}
	if ( vmic.enc ) {
		opus_encoder_destroy( vmic.enc );
	}
	if ( vmic.testEnc ) {
		opus_encoder_destroy( vmic.testEnc );
	}
	if ( vmic.testDec ) {
		opus_decoder_destroy( vmic.testDec );
	}
	vmic.open = qfalse;
	vmic.rs = NULL;
	vmic.denoise = NULL;
	vmic.enc = vmic.testEnc = NULL;
	vmic.testDec = NULL;
	vmic.sending = qfalse;
	vmic.level = 0;
	S_VoiceStop( VOICE_TEST_STREAM );
}


static OpusEncoder *CL_VoiceEncoder( void ) {
	OpusEncoder *enc;
	int err;

	enc = opus_encoder_create( VOICE_RATE, 1, OPUS_APPLICATION_VOIP, &err );
	if ( err != OPUS_OK || !enc ) {
		return NULL;
	}
	opus_encoder_ctl( enc, OPUS_SET_BITRATE( 32000 ) );
	opus_encoder_ctl( enc, OPUS_SET_VBR( 1 ) );
	opus_encoder_ctl( enc, OPUS_SET_VBR_CONSTRAINT( 0 ) );
	opus_encoder_ctl( enc, OPUS_SET_COMPLEXITY( 10 ) );
	opus_encoder_ctl( enc, OPUS_SET_SIGNAL( OPUS_SIGNAL_VOICE ) );
	opus_encoder_ctl( enc, OPUS_SET_MAX_BANDWIDTH( OPUS_BANDWIDTH_FULLBAND ) );
	opus_encoder_ctl( enc, OPUS_SET_INBAND_FEC( 1 ) );
	opus_encoder_ctl( enc, OPUS_SET_PACKET_LOSS_PERC( 10 ) );
	opus_encoder_ctl( enc, OPUS_SET_DTX( 0 ) );
	return enc;
}


static qboolean CL_VoiceOpenMic( void ) {
	int err;

	if ( vmic.failTime && Sys_Milliseconds() - vmic.failTime < VOICE_RETRY_MSEC ) {
		return qfalse;
	}
	if ( !VoiceIn_Open( cl_voiceDevice->string ) ) {
		if ( !vmic.failTime ) {
			Com_Printf( S_COLOR_YELLOW "Voice: no microphone could be opened%s%s\n",
				cl_voiceDevice->string[0] ? " for cl_voiceDevice " : "", cl_voiceDevice->string );
		}
		vmic.failTime = Sys_Milliseconds();
		return qfalse;
	}
	vmic.failTime = 0;
	vmic.open = qtrue;
	vmic.rate = VoiceIn_Rate();
	if ( vmic.rate != VOICE_RATE ) {
		vmic.rs = VoiceResampler_Create( vmic.rate, VOICE_RATE );
	}
	vmic.denoise = rnnoise_create( NULL );
	vmic.enc = CL_VoiceEncoder();
	vmic.testEnc = CL_VoiceEncoder();
	vmic.testDec = opus_decoder_create( VOICE_RATE, 1, &err );
	if ( ( vmic.rate != VOICE_RATE && !vmic.rs ) || !vmic.denoise || !vmic.enc || !vmic.testEnc || err != OPUS_OK || !vmic.testDec ) {
		Com_Printf( S_COLOR_YELLOW "Voice: the microphone's processing could not be set up\n" );
		CL_VoiceCloseMic();
		vmic.failTime = Sys_Milliseconds();
		return qfalse;
	}

	vmic.inLen = vmic.frameLen = 0;
	vmic.frameVad = 0.0f;
	vmic.havePrev = qfalse;
	vmic.hpX[0] = vmic.hpX[1] = vmic.hpY[0] = vmic.hpY[1] = 0.0f;
	vmic.speechLevel = -20.0f;
	vmic.agcGain = 0.0f;
	vmic.speechBlocks = 0;
	vmic.bitrate = 0;
	vmic.sending = qfalse;
	vmic.talkUntil = 0;
	cl_voiceDevice->modified = qfalse;
	return qtrue;
}


/*
=================
CL_VoiceSendFrame
=================
*/
static void CL_VoiceSendFrame( const float *pcm, int flags ) {
	byte out[ VOICE_AUDIO_HEAD + VOICE_MAX_PAYLOAD ];
	int len;

	len = opus_encode_float( vmic.enc, pcm, VOICE_FRAME_SAMPLES, out + VOICE_AUDIO_HEAD, VOICE_MAX_PAYLOAD );
	if ( len <= 0 || len > VOICE_MAX_PAYLOAD ) {
		return;
	}
	Voice_PutHeader( out, VOICE_AUDIO );
	Voice_Put32( out + VOICE_HEADER_SIZE, Voice_Key( clc.challenge ) );
	out[ VOICE_HEADER_SIZE + 4 ] = (byte)clc.clientNum;
	Voice_Put16( out + VOICE_HEADER_SIZE + 5, vmic.seq );
	out[ VOICE_HEADER_SIZE + 7 ] = (byte)flags;
	Voice_Put16( out + VOICE_HEADER_SIZE + 8, len );
	CL_VoiceSend( out, VOICE_AUDIO_HEAD + len );
	vmic.seq = ( vmic.seq + 1 ) & 0xffff;
}


/*
=================
CL_VoiceFrameReady

A frame of 20 ms is processed: whether it goes out, and the microphone test's copy
=================
*/
static void CL_VoiceFrameReady( qboolean network ) {
	const int now = Sys_Milliseconds();
	float pcm[ VOICE_FRAME_SAMPLES ];
	unsigned char packet[ VOICE_MAX_PAYLOAD ];
	qboolean gate, start;
	int kbps, len, i;

	// how much the server allows
	kbps = cl_voiceBitrate->integer;
	if ( network && kbps > vnet.maxBitrate ) {
		kbps = vnet.maxBitrate;
	}
	if ( kbps < VOICE_MIN_BITRATE ) {
		kbps = VOICE_MIN_BITRATE;
	} else if ( kbps > VOICE_MAX_BITRATE ) {
		kbps = VOICE_MAX_BITRATE;
	}
	if ( kbps != vmic.bitrate ) {
		vmic.bitrate = kbps;
		opus_encoder_ctl( vmic.enc, OPUS_SET_BITRATE( kbps * 1000 ) );
		opus_encoder_ctl( vmic.testEnc, OPUS_SET_BITRATE( kbps * 1000 ) );
	}

	vmic.vad = vmic.frameVad;

	// push-to-talk or voice activation
	if ( cl_voiceMode->integer == 1 ) {
		if ( vmic.frameVad >= cl_voiceThreshold->value || IN_VoiceTalk() ) {
			vmic.talkUntil = now + VOICE_VA_HANG_MSEC;
		}
	} else if ( IN_VoiceTalk() ) {
		vmic.talkUntil = now + VOICE_PTT_TAIL_MSEC;
	}
	gate = network && !vnet.adminMuted && vmic.talkUntil && now - vmic.talkUntil < 0;

	if ( gate ) {
		start = !vmic.sending;
		if ( start ) {
			opus_encoder_ctl( vmic.enc, OPUS_RESET_STATE );
			if ( cl_voiceMode->integer == 1 && vmic.havePrev ) {
				// the word's start was in the frame before the gate opened
				CL_VoiceSendFrame( vmic.prev, VOICE_AUDIO_START );
				start = qfalse;
			}
		}
		CL_VoiceSendFrame( vmic.frame, start ? VOICE_AUDIO_START : 0 );
		vmic.sending = qtrue;
	} else if ( vmic.sending ) {
		for ( i = 0; i < VOICE_FRAME_SAMPLES; i++ ) {
			pcm[ i ] = vmic.frame[ i ] * ( 1.0f - (float)i / VOICE_FRAME_SAMPLES );
		}
		CL_VoiceSendFrame( pcm, VOICE_AUDIO_END );
		vmic.sending = qfalse;
	}

	Com_Memcpy( vmic.prev, vmic.frame, sizeof( vmic.prev ) );
	vmic.havePrev = qtrue;

	// the microphone test: everything, through the codec, at once
	if ( cl_voiceTest->integer ) {
		len = opus_encode_float( vmic.testEnc, vmic.frame, VOICE_FRAME_SAMPLES, packet, sizeof( packet ) );
		if ( len > 0 && opus_decode_float( vmic.testDec, packet, len, pcm, VOICE_FRAME_SAMPLES, 0 ) == VOICE_FRAME_SAMPLES ) {
			for ( i = 0; i < VOICE_FRAME_SAMPLES; i++ ) {
				pcm[ i ] *= s_voiceVolume->value;
			}
			// the microphone's frames come by its own clock: room for its unevenness too
			S_VoiceWrite( VOICE_TEST_STREAM, pcm, VOICE_FRAME_SAMPLES, CL_VoiceCushion() + VOICE_FRAME_MS / 2 );
		}
	}
}


/*
=================
CL_VoiceBlock

10 ms of the microphone, in place: gain, high-pass, noise suppression, automatic gain,
limiter; returns how sure it is that someone speaks, 0..1
=================
*/
static float CL_VoiceBlock( float *x ) {
	float buf[ VOICE_BLOCK ];
	float vad, sum, peak, rms, db, desired, g;
	int i;

	g = cl_voiceGain->value;
	for ( i = 0; i < VOICE_BLOCK; i++ ) {
		const float in = x[ i ] * g;
		const float out = hpB[0] * in + hpB[1] * vmic.hpX[0] + hpB[2] * vmic.hpX[1] - hpA[0] * vmic.hpY[0] - hpA[1] * vmic.hpY[1];
		vmic.hpX[1] = vmic.hpX[0];
		vmic.hpX[0] = in;
		vmic.hpY[1] = vmic.hpY[0];
		vmic.hpY[0] = out;
		x[ i ] = out;
	}
	// a denormal in the filter's memory costs a lot of time on some CPUs
	if ( fabs( vmic.hpY[0] ) < 1e-20f ) {
		vmic.hpY[0] = vmic.hpY[1] = 0.0f;
	}

	if ( cl_voiceNoiseSuppress->integer ) {
		for ( i = 0; i < VOICE_BLOCK; i++ ) {
			buf[ i ] = x[ i ] * 32768.0f;		// RNNoise works on 16-bit's range
		}
		vad = rnnoise_process_frame( vmic.denoise, buf, buf );
		for ( i = 0; i < VOICE_BLOCK; i++ ) {
			x[ i ] = buf[ i ] * ( 1.0f / 32768.0f );
		}
	} else {
		vad = -1.0f;
	}

	sum = 0.0f;
	for ( i = 0; i < VOICE_BLOCK; i++ ) {
		sum += x[ i ] * x[ i ];
	}
	rms = sqrt( sum / VOICE_BLOCK );
	db = rms > 1e-6f ? 20.0f * log10( rms ) : -120.0f;

	// without RNNoise, loudness has to say it: -55 dBFS nothing, -25 dBFS surely speech
	if ( vad < 0.0f ) {
		vad = ( db + 55.0f ) / 30.0f;
		vad = vad < 0.0f ? 0.0f : vad > 1.0f ? 1.0f : vad;
	}

	if ( cl_voiceAGC->integer ) {
		// follow the level of speech, slowly when it gets quieter; aim at -20 dBFS
		// (the first second of speech it learns the voice quickly, then follows it slowly)
		const qboolean learning = vmic.speechBlocks < 100;
		if ( vad > 0.5f && db > -60.0f ) {
			vmic.speechLevel += ( db - vmic.speechLevel ) * ( db > vmic.speechLevel || learning ? 0.15f : 0.02f );
			vmic.speechBlocks++;
		}
		desired = -20.0f - vmic.speechLevel;
		desired = desired < -10.0f ? -10.0f : desired > 20.0f ? 20.0f : desired;
		if ( desired > vmic.agcGain ) {
			vmic.agcGain += MIN( desired - vmic.agcGain, learning ? 0.4f : 0.12f );	// 40 or 12 dB a second up
		} else {
			vmic.agcGain -= MIN( vmic.agcGain - desired, 0.5f );	// 50 dB a second down
		}
		g = pow( 10.0f, vmic.agcGain / 20.0f );
		for ( i = 0; i < VOICE_BLOCK; i++ ) {
			x[ i ] *= g;
		}
	}

	// a soft knee over 0.8, nothing past 1
	peak = 0.0f;
	for ( i = 0; i < VOICE_BLOCK; i++ ) {
		float a = fabs( x[ i ] );
		if ( a > 0.8f ) {
			a = 0.8f + 0.2f * tanh( ( a - 0.8f ) / 0.2f );
			x[ i ] = x[ i ] < 0.0f ? -a : a;
		}
		if ( a > peak ) {
			peak = a;
		}
	}
	db = peak > 1e-6f ? 20.0f * log10( peak ) : -120.0f;
	i = (int)( ( db + 60.0f ) * 100.0f / 60.0f );
	vmic.level = i < 0 ? 0 : i > 100 ? 100 : i;

	return vad;
}


/*
=================
CL_VoiceCapture

Takes what the microphone has; want: it should be open, network: frames may go out
=================
*/
static void CL_VoiceCapture( qboolean want, qboolean network ) {
	float raw[ 2048 ], conv[ 4096 ];
	int n, m, i, rounds, readMax;

	if ( want && cl_voiceDevice->modified && vmic.open ) {
		CL_VoiceCloseMic();		// another device was chosen
		vmic.failTime = 0;
	}
	cl_voiceDevice->modified = qfalse;

	if ( !want ) {
		if ( vmic.open ) {
			CL_VoiceCloseMic();
		}
		return;
	}
	if ( !vmic.open && !CL_VoiceOpenMic() ) {
		return;
	}

	// as much as fits in conv[] once resampled up to 48 kHz
	readMax = (int)( (int64_t)( ARRAY_LEN( conv ) - 8 ) * vmic.rate / VOICE_RATE );
	if ( readMax > ARRAY_LEN( raw ) ) {
		readMax = ARRAY_LEN( raw );
	} else if ( readMax < 1 ) {
		readMax = 1;
	}

	for ( rounds = 0; rounds < 64; rounds++ ) {
		n = VoiceIn_Read( raw, readMax );
		if ( n < 0 ) {
			// the device is gone (unplugged): tried again in a while
			Com_Printf( S_COLOR_YELLOW "Voice: the microphone was lost\n" );
			CL_VoiceCloseMic();
			vmic.failTime = Sys_Milliseconds();
			return;
		}
		if ( n == 0 ) {
			break;
		}
		if ( vmic.rs ) {
			m = VoiceResampler_Run( vmic.rs, raw, n, conv, ARRAY_LEN( conv ) );
		} else {
			Com_Memcpy( conv, raw, n * sizeof( float ) );
			m = n;
		}
		// a long frame left too much: the oldest is dropped, so the voice stays live
		if ( vmic.inLen + m > ARRAY_LEN( vmic.in ) ) {
			i = vmic.inLen + m - ARRAY_LEN( vmic.in );
			if ( i >= vmic.inLen ) {
				vmic.inLen = 0;
			} else {
				memmove( vmic.in, vmic.in + i, ( vmic.inLen - i ) * sizeof( float ) );
				vmic.inLen -= i;
			}
			if ( m > ARRAY_LEN( vmic.in ) ) {
				m = ARRAY_LEN( vmic.in );
			}
		}
		Com_Memcpy( vmic.in + vmic.inLen, conv, m * sizeof( float ) );
		vmic.inLen += m;
	}

	for ( i = 0; i + VOICE_BLOCK <= vmic.inLen; i += VOICE_BLOCK ) {
		const float vad = CL_VoiceBlock( vmic.in + i );
		Com_Memcpy( vmic.frame + vmic.frameLen, vmic.in + i, VOICE_BLOCK * sizeof( float ) );
		if ( vmic.frameLen == 0 || vad > vmic.frameVad ) {
			vmic.frameVad = vad;
		}
		vmic.frameLen += VOICE_BLOCK;
		if ( vmic.frameLen == VOICE_FRAME_SAMPLES ) {
			CL_VoiceFrameReady( network );
			vmic.frameLen = 0;
		}
	}
	if ( i ) {
		memmove( vmic.in, vmic.in + i, ( vmic.inLen - i ) * sizeof( float ) );
		vmic.inLen -= i;
	}
}


/*
===============================================================================

FRAME, PACKETS, CONNECTION

===============================================================================
*/

/*
=================
CL_VoiceFrame
=================
*/
void CL_VoiceFrame( void ) {
	const int now = Sys_Milliseconds();
	const qboolean server = CL_VoiceServer();
	const qboolean on = server && cl_voice->integer;
	qboolean network, want;
	int n;

	if ( !cl_voice ) {
		return;
	}

	// the frame time, as TCP smooths its round trips; a stall (loading, a hitch) is not
	// planned for: no cushion would cover it, and the voice would stay late after it
	n = now - vframe.lastFrame;
	if ( vframe.lastFrame && n > 0 ) {
		const float limit = 2.0f * vframe.avg + 20.0f;
		const float dt = n > limit ? limit : (float)n;
		vframe.dev += ( fabs( dt - vframe.avg ) - vframe.dev ) / 8.0f;
		vframe.avg += ( dt - vframe.avg ) / 16.0f;
	}
	vframe.lastFrame = now;

	// hellos: while on, and once more to say it stopped listening; a change (mutes,
	// listening) at once, unless the last hello was so recent the server would drop it
	if ( on ) {
		if ( now - vnet.helloTime >= VOICE_HELLO_MSEC
			|| ( ( !vnet.listening || vnet.helloNow ) && now - vnet.helloTime >= VOICE_HELLO_MIN_MSEC ) ) {
			CL_VoiceHello( qtrue );
		}
	} else if ( server && vnet.listening && now - vnet.helloTime >= VOICE_HELLO_MIN_MSEC ) {
		CL_VoiceHello( qfalse );
	}

	network = on && CL_VoiceOn();

	// a way to talk: voice activation, or a key bound to +voice
	if ( !vmic.bindTime || now - vmic.bindTime >= VOICE_BIND_MSEC ) {
		vmic.bindTime = now;
		vmic.bound = Key_GetKey( "+voice" ) >= 0;
	}
	want = ( network && !vnet.adminMuted && ( cl_voiceMode->integer == 1 || vmic.bound ) ) || cl_voiceTest->integer;
	CL_VoiceCapture( want, network );

	if ( !cl_voiceTest->integer ) {
		S_VoiceStop( VOICE_TEST_STREAM );
	}

	for ( n = 0; n < MAX_CLIENTS; n++ ) {
		if ( talkers[ n ] ) {
			if ( !on ) {
				CL_VoiceFreeTalker( n );
			} else {
				CL_VoicePlayout( n );
			}
		}
	}
}


/*
=================
CL_VoicePacket

qtrue when the packet was a voice packet (used or dropped here), qfalse when it is not
one and is someone else's
=================
*/
qboolean CL_VoicePacket( const netadr_t *from, const msg_t *msg ) {
	const byte *p = msg->data;
	const int size = msg->cursize;
	const int type = Voice_PacketType( p, size );

	if ( !type ) {
		return qfalse;
	}
	if ( !cl_voice || cls.state != CA_ACTIVE || clc.demoplaying ) {
		return qtrue;
	}
	// only from the server, with this connection's key
	if ( !NET_CompareAdr( from, &clc.netchan.remoteAddress ) || size < VOICE_HEADER_SIZE + 4 ) {
		return qtrue;
	}
	if ( Voice_Get32( p + VOICE_HEADER_SIZE ) != Voice_Key( clc.challenge ) ) {
		return qtrue;
	}

	switch ( type ) {
	case VOICE_WELCOME:
		if ( size != VOICE_WELCOME_SIZE || p[ VOICE_HEADER_SIZE + 4 ] != VOICE_PROTOCOL ) {
			break;
		}
		if ( !( p[ VOICE_HEADER_SIZE + 5 ] & VOICE_WELCOME_ON ) ) {
			vnet.welcomeTime = 0;
			break;
		}
		if ( !vnet.welcomeTime ) {
			Com_DPrintf( "Voice: the server relays voice\n" );
		}
		vnet.welcomeTime = Sys_Milliseconds();
		vnet.adminMuted = ( p[ VOICE_HEADER_SIZE + 5 ] & VOICE_WELCOME_MUTED ) != 0;
		vnet.maxBitrate = Voice_Get16( p + VOICE_HEADER_SIZE + 6 );
		break;

	case VOICE_RELAY:
		if ( size > VOICE_AUDIO_HEAD && CL_VoiceOn() ) {
			CL_VoiceReceive( p, size );
		}
		break;

	default:
		break;
	}
	return qtrue;
}


/*
=================
CL_VoiceDisconnect

The connection is gone: so is everything of it
=================
*/
void CL_VoiceDisconnect( void ) {
	int i;

	for ( i = 0; i < MAX_CLIENTS; i++ ) {
		CL_VoiceFreeTalker( i );
	}
	if ( vmic.open && !cl_voiceTest->integer ) {
		CL_VoiceCloseMic();
	}
	vmic.sending = qfalse;
	Com_Memset( &vnet, 0, sizeof( vnet ) );
	for ( i = 0; i < MAX_CLIENTS; i++ ) {
		vnet.volume[ i ] = 1.0f;
	}
}


/*
=================
CL_VoicePlayerChanged

A player's configstring changed: one that left takes its mute and volume along
=================
*/
void CL_VoicePlayerChanged( int index ) {
	const int n = index - VOICE_CS_PLAYERS;
	const char *cs;

	if ( n < 0 || n >= MAX_CLIENTS || !cl_voice ) {
		return;
	}
	cs = cl.gameState.stringData + cl.gameState.stringOffsets[ index ];
	if ( !cs[0] ) {
		if ( CL_VoiceMuted( n ) ) {
			vnet.muted[ n >> 5 ] &= ~( 1u << ( n & 31 ) );
			vnet.helloNow = qtrue;
		}
		vnet.volume[ n ] = 1.0f;
		CL_VoiceFreeTalker( n );
	}
}


/*
===============================================================================

PLAYERS, COMMANDS, WHAT THE VMS ASK

===============================================================================
*/

static const char *CL_VoicePlayerName( int n ) {
	static char name[ MAX_NAME_LENGTH * 2 ];
	const char *cs;

	cs = cl.gameState.stringData + cl.gameState.stringOffsets[ VOICE_CS_PLAYERS + n ];
	Q_strncpyz( name, Info_ValueForKey( cs, "n" ), sizeof( name ) );
	if ( !name[0] ) {
		Com_sprintf( name, sizeof( name ), "client %i", n );
	}
	return name;
}


static qboolean CL_VoicePlayerHere( int n ) {
	return cls.state == CA_ACTIVE && cl.gameState.stringData[ cl.gameState.stringOffsets[ VOICE_CS_PLAYERS + n ] ] != '\0';
}


// a client number, or a name (colours left out, a unique start of one will do); -1 if none
static int CL_VoicePlayerArg( const char *s ) {
	char want[ MAX_NAME_LENGTH * 2 ], have[ MAX_NAME_LENGTH * 2 ];
	int n, found = -1, count = 0;

	if ( *s && strspn( s, "0123456789" ) == strlen( s ) ) {
		n = atoi( s );
		return ( n < MAX_CLIENTS && CL_VoicePlayerHere( n ) ) ? n : -1;
	}
	Q_strncpyz( want, s, sizeof( want ) );
	Q_CleanStr( want );
	if ( !want[0] ) {
		return -1;
	}
	for ( n = 0; n < MAX_CLIENTS; n++ ) {
		if ( !CL_VoicePlayerHere( n ) ) {
			continue;
		}
		Q_strncpyz( have, CL_VoicePlayerName( n ), sizeof( have ) );
		Q_CleanStr( have );
		if ( !Q_stricmp( have, want ) ) {
			return n;
		}
		if ( !Q_stricmpn( have, want, strlen( want ) ) ) {
			found = n;
			count++;
		}
	}
	return count == 1 ? found : -1;
}


static void CL_VoiceSetMute( int n, qboolean mute ) {
	if ( mute ) {
		vnet.muted[ n >> 5 ] |= 1u << ( n & 31 );
		if ( talkers[ n ] ) {
			CL_VoiceClearTalker( talkers[ n ], n );
		}
	} else {
		vnet.muted[ n >> 5 ] &= ~( 1u << ( n & 31 ) );
	}
	vnet.helloNow = qtrue;		// the server stops or starts sending it
}


static void CL_VoiceMute_f( void ) {
	const qboolean mute = !Q_stricmp( Cmd_Argv( 0 ), "voice_mute" );
	int n;

	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "Usage: %s <client number or name>%s\n", Cmd_Argv( 0 ), mute ? "" : " | all" );
		return;
	}
	if ( !mute && !Q_stricmp( Cmd_Argv( 1 ), "all" ) ) {
		vnet.muted[0] = vnet.muted[1] = 0;
		vnet.helloNow = qtrue;
		Com_Printf( "Voice: nobody is muted.\n" );
		return;
	}
	n = CL_VoicePlayerArg( Cmd_Argv( 1 ) );
	if ( n < 0 ) {
		Com_Printf( "Voice: no single player \"%s\"" S_COLOR_WHITE ".\n", Cmd_Argv( 1 ) );
		return;
	}
	if ( n == clc.clientNum ) {
		Com_Printf( "Voice: that is you.\n" );
		return;
	}
	CL_VoiceSetMute( n, mute );
	Com_Printf( "Voice: %s" S_COLOR_WHITE " %s.\n", CL_VoicePlayerName( n ), mute ? "muted" : "unmuted" );
}


static void CL_VoiceVolume_f( void ) {
	float v;
	int n;

	if ( Cmd_Argc() != 3 ) {
		Com_Printf( "Usage: voice_volume <client number or name> <0..2>\n" );
		return;
	}
	n = CL_VoicePlayerArg( Cmd_Argv( 1 ) );
	if ( n < 0 ) {
		Com_Printf( "Voice: no single player \"%s\"" S_COLOR_WHITE ".\n", Cmd_Argv( 1 ) );
		return;
	}
	v = atof( Cmd_Argv( 2 ) );
	vnet.volume[ n ] = v < 0.0f ? 0.0f : v > 2.0f ? 2.0f : v;
	Com_Printf( "Voice: %s" S_COLOR_WHITE " at %.2f.\n", CL_VoicePlayerName( n ), vnet.volume[ n ] );
}


static void CL_VoiceList_f( void ) {
	int n;

	if ( !CL_VoiceServer() ) {
		Com_Printf( "Voice: this server has no voice chat (or you are not in a game).\n" );
		return;
	}
	Com_Printf( "Voice is %s%s.\n", CL_VoiceOn() ? "on" : "not answered yet",
		vnet.adminMuted ? ", and the server muted you" : "" );
	Com_Printf( "num talking muted volume name\n" );
	for ( n = 0; n < MAX_CLIENTS; n++ ) {
		if ( !CL_VoicePlayerHere( n ) ) {
			continue;
		}
		// (your own voice is not sent back to you: your row says whether it goes out)
		Com_Printf( "%3i %7s %5s %6.2f %s\n", n, n == clc.clientNum ? ( vmic.sending ? "sending" : "" ) : CL_VoiceTalking( n ) ? "yes" : "",
			CL_VoiceMuted( n ) ? "yes" : "", vnet.volume[ n ], CL_VoicePlayerName( n ) );
	}
}


static void CL_VoiceDevices_f( void ) {
	char list[ 4096 ], *s, *e;
	const int n = VoiceIn_Devices( list, sizeof( list ) );

	if ( n < 0 ) {
		Com_Printf( "This build has no microphone input.\n" );
		return;
	}
	Com_Printf( "Microphones (set cl_voiceDevice to a part of a name, \"\" for the default):\n" );
	for ( s = list; ( e = strchr( s, '\n' ) ) != NULL; s = e + 1 ) {
		*e = '\0';
		Com_Printf( "  %s\n", s );
	}
	if ( !n ) {
		Com_Printf( "  none\n" );
	}
}


/*
=================
CL_VoiceDevices

What the ui asks (UI_VOICE_DEVICES): the microphones' names, one a line; their count,
-1 when this build takes no microphone
=================
*/
int CL_VoiceDevices( char *out, int size ) {
	if ( size <= 0 ) {
		return 0;
	}
	return VoiceIn_Devices( out, size );
}


/*
=================
CL_VoiceState

What a VM asks (CG_VOICE_STATE, UI_VOICE_STATE): fills out[] (VOICE_STATE_*), returns
how many were filled
=================
*/
int CL_VoiceState( int version, int *out, int count ) {
	int v[ VOICE_STATE_COUNT ], n;

	if ( version != VOICE_API_VERSION || count <= 0 ) {
		return 0;
	}
	Com_Memset( v, 0, sizeof( v ) );
	if ( cl_voice ) {
		v[ VOICE_STATE_ON ] = CL_VoiceOn();
		v[ VOICE_STATE_SENDING ] = vmic.sending;
		v[ VOICE_STATE_MIC ] = vmic.open ? 1 : vmic.failTime ? -1 : 0;
		v[ VOICE_STATE_LEVEL ] = vmic.open ? vmic.level : 0;
		v[ VOICE_STATE_ADMIN_MUTED ] = vnet.adminMuted;
		for ( n = 0; n < MAX_CLIENTS; n++ ) {
			if ( CL_VoiceTalking( n ) ) {
				v[ VOICE_STATE_TALKING + ( n >> 5 ) ] |= (int)( 1u << ( n & 31 ) );
			}
		}
		v[ VOICE_STATE_MUTED ] = (int)vnet.muted[0];
		v[ VOICE_STATE_MUTED + 1 ] = (int)vnet.muted[1];
		v[ VOICE_STATE_SPEECH ] = vmic.open ? (int)( vmic.vad * 100.0f + 0.5f ) : 0;
	}
	if ( count > VOICE_STATE_COUNT ) {
		count = VOICE_STATE_COUNT;
	}
	Com_Memcpy( out, v, count * sizeof( int ) );
	return count;
}


/*
=================
CL_VoiceOverlay

A cgame that draws who talks itself turns the engine's list off (CG_VOICE_OVERLAY);
the engine's comes back with the next cgame
=================
*/
void CL_VoiceOverlay( qboolean engine ) {
	vnet.modOverlay = !engine;
}


/*
=================
CL_VoiceDraw

The engine's list of who talks, at the left of the screen
=================
*/
void CL_VoiceDraw( void ) {
	static const float talkColor[4] = { 0.35f, 0.9f, 0.45f, 1.0f };
	static const float textColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	int n, x, y, size;

	if ( !cl_voice || !cl_voiceOverlay->integer || vnet.modOverlay || !CL_VoiceOn() ) {
		return;
	}

	x = smallchar_width;
	y = cls.glconfig.vidHeight * 3 / 10;
	size = smallchar_height / 2;

	for ( n = -1; n < MAX_CLIENTS; n++ ) {
		if ( n < 0 ? !vmic.sending : !CL_VoiceTalking( n ) ) {
			continue;
		}
		re.SetColor( talkColor );
		re.DrawStretchPic( x, y + ( smallchar_height - size ) / 2, size, size, 0, 0, 0, 0, cls.whiteShader );
		SCR_DrawSmallStringExt( x + size + smallchar_width / 2, y, n < 0 ? CL_VoicePlayerName( clc.clientNum ) : CL_VoicePlayerName( n ),
			textColor, qfalse, qfalse );
		y += smallchar_height + 2;
	}
	re.SetColor( NULL );
}


/*
=================
CL_VoiceInit
=================
*/
void CL_VoiceInit( void ) {
	int i;

	cl_voice = Cvar_Get( "cl_voice", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voice, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voice, "Voice chat: 1 you hear the others and can talk on servers that have it, 0 off." );
	cl_voiceMode = Cvar_Get( "cl_voiceMode", "0", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceMode, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voiceMode, "Voice chat: 0 you talk while holding the key bound to +voice, 1 your voice goes out when you speak (cl_voiceThreshold)." );
	cl_voiceBitrate = Cvar_Get( "cl_voiceBitrate", "32", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceBitrate, "16", "64", CV_INTEGER );
	Cvar_SetDescription( cl_voiceBitrate, "Voice chat: the quality your voice is sent at, in kbit/s (16 low, 32 very good, 64 best). The server may allow less." );
	cl_voiceGain = Cvar_Get( "cl_voiceGain", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceGain, "0", "4", CV_FLOAT );
	Cvar_SetDescription( cl_voiceGain, "Voice chat: the microphone's gain before anything else, 1 as it comes." );
	cl_voiceAGC = Cvar_Get( "cl_voiceAGC", "0", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceAGC, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voiceAGC, "Voice chat: 1 your voice is brought to an even loudness." );
	cl_voiceNoiseSuppress = Cvar_Get( "cl_voiceNoiseSuppress", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceNoiseSuppress, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voiceNoiseSuppress, "Voice chat: 1 noise (keyboard, fans, the room) is taken out of your voice." );
	cl_voiceThreshold = Cvar_Get( "cl_voiceThreshold", "0.6", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceThreshold, "0", "1", CV_FLOAT );
	Cvar_SetDescription( cl_voiceThreshold, "Voice chat: for voice activation, how sure it has to be that you speak (0..1); higher lets less through." );
	cl_voiceDevice = Cvar_Get( "cl_voiceDevice", "", CVAR_ARCHIVE );
	Cvar_SetDescription( cl_voiceDevice, "Voice chat: the microphone (a part of its name, see voice_devices); empty the system's default." );
	cl_voiceOverlay = Cvar_Get( "cl_voiceOverlay", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_voiceOverlay, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voiceOverlay, "Voice chat: 1 the names of who talks are shown at the left (when the mod does not show them itself)." );
	cl_voiceTest = Cvar_Get( "cl_voiceTest", "0", CVAR_TEMP );
	Cvar_CheckRange( cl_voiceTest, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_voiceTest, "Voice chat: 1 you hear your microphone as the others would." );
	s_voiceVolume = Cvar_Get( "s_voiceVolume", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( s_voiceVolume, "0", "2", CV_FLOAT );
	Cvar_SetDescription( s_voiceVolume, "Voice chat: how loud the others' voices are, on their own (s_volume does not change it)." );

	Cmd_AddCommand( "voice_mute", CL_VoiceMute_f );
	Cmd_AddCommand( "voice_unmute", CL_VoiceMute_f );
	Cmd_AddCommand( "voice_volume", CL_VoiceVolume_f );
	Cmd_AddCommand( "voice_list", CL_VoiceList_f );
	Cmd_AddCommand( "voice_devices", CL_VoiceDevices_f );

	for ( i = 0; i < MAX_CLIENTS; i++ ) {
		vnet.volume[ i ] = 1.0f;
	}
}


/*
=================
CL_VoiceShutdown
=================
*/
void CL_VoiceShutdown( void ) {
	int i;

	if ( !cl_voice ) {
		return;
	}
	for ( i = 0; i < MAX_CLIENTS; i++ ) {
		CL_VoiceFreeTalker( i );
	}
	CL_VoiceCloseMic();

	Cmd_RemoveCommand( "voice_mute" );
	Cmd_RemoveCommand( "voice_unmute" );
	Cmd_RemoveCommand( "voice_volume" );
	Cmd_RemoveCommand( "voice_list" );
	Cmd_RemoveCommand( "voice_devices" );
	cl_voice = NULL;
}
