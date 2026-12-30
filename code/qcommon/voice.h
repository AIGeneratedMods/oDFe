/*
===========================================================================
Voice chat: the packets between a client and the server (cl_voice.c, sv_voice.c)

They are datagrams of their own on the game's port, not a part of the netchan's
messages: a snapshot is never held back or split for them, and a demo never sees them.
They start with the connectionless marker, so an engine that does not know them drops
them as an unknown command; neither side sends one before the other has said it knows
them (the server's sv_voice in its serverinfo, the client's hello).

Every packet is checked against the address of the connection and against a key from
its challenge, which only the two ends of the connection have.

All numbers are little-endian.

  header        ff ff ff ff 'v' 'o' 'x' type                     8 bytes
  hello  (c->s) key:4 client:1 version:1 flags:1 muted:8         listening, and to whom not
  welcome(s->c) key:4 version:1 flags:1 maxBitrate:2             the answer to a hello
  audio  (c->s) key:4 client:1 seq:2 flags:1 len:2 data:len      one Opus frame of 20 ms
  audio  (s->c) key:4 talker:1 seq:2 flags:1 len:2 data:len      the same, for a listener
===========================================================================
*/

#ifndef VOICE_H
#define VOICE_H

#define VOICE_PROTOCOL			1

#define VOICE_HEADER_SIZE		8
#define VOICE_HELLO				'h'
#define VOICE_WELCOME			'w'
#define VOICE_AUDIO				'a'		// from a talker to the server
#define VOICE_RELAY				'A'		// from the server to a listener

#define VOICE_HELLO_SIZE		( VOICE_HEADER_SIZE + 4 + 1 + 1 + 1 + 8 )
#define VOICE_WELCOME_SIZE		( VOICE_HEADER_SIZE + 4 + 1 + 1 + 2 )
#define VOICE_AUDIO_HEAD		( VOICE_HEADER_SIZE + 4 + 1 + 2 + 1 + 2 )

#define VOICE_MAX_PAYLOAD		400		// an Opus frame of 20 ms, the most either side takes

#define VOICE_RATE				48000
#define VOICE_FRAME_MS			20
#define VOICE_FRAME_SAMPLES		( VOICE_RATE * VOICE_FRAME_MS / 1000 )

// hello flags
#define VOICE_HELLO_LISTEN		1		// the client wants to hear the others

// welcome flags
#define VOICE_WELCOME_ON		1		// the server relays voice
#define VOICE_WELCOME_MUTED		2		// an admin muted this client: what it says goes nowhere

// audio flags
#define VOICE_AUDIO_START		1		// the first frame of a talk spurt
#define VOICE_AUDIO_END			2		// the last one

#define VOICE_MIN_BITRATE		16		// kbit/s
#define VOICE_MAX_BITRATE		64

static ID_INLINE void Voice_PutHeader( byte *p, int type ) {
	p[0] = p[1] = p[2] = p[3] = 0xff;
	p[4] = 'v'; p[5] = 'o'; p[6] = 'x';
	p[7] = (byte)type;
}

// the type, or 0 when it is no voice packet
static ID_INLINE int Voice_PacketType( const byte *p, int size ) {
	if ( size < VOICE_HEADER_SIZE ) {
		return 0;
	}
	if ( p[0] != 0xff || p[1] != 0xff || p[2] != 0xff || p[3] != 0xff || p[4] != 'v' || p[5] != 'o' || p[6] != 'x' ) {
		return 0;
	}
	return p[7];
}

static ID_INLINE void Voice_Put16( byte *p, unsigned v ) {
	p[0] = v & 0xff; p[1] = ( v >> 8 ) & 0xff;
}

static ID_INLINE void Voice_Put32( byte *p, unsigned v ) {
	p[0] = v & 0xff; p[1] = ( v >> 8 ) & 0xff; p[2] = ( v >> 16 ) & 0xff; p[3] = ( v >> 24 ) & 0xff;
}

static ID_INLINE unsigned Voice_Get16( const byte *p ) {
	return p[0] | ( p[1] << 8 );
}

static ID_INLINE unsigned Voice_Get32( const byte *p ) {
	return p[0] | ( p[1] << 8 ) | ( p[2] << 16 ) | ( (unsigned)p[3] << 24 );
}

// the key of a connection, from its challenge (both ends have it, no one else does)
static ID_INLINE unsigned Voice_Key( int challenge ) {
	unsigned h = (unsigned)challenge ^ 0x766f7831u;
	h ^= h >> 16; h *= 0x7feb352du;
	h ^= h >> 15; h *= 0x846ca68bu;
	h ^= h >> 16;
	return h;
}

#endif // VOICE_H
