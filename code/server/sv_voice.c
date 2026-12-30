/*
===========================================================================
Voice chat, the server's part: it hands a talker's frames on to the listeners

The audio is never decoded here: a frame is bytes of a bounded size that go on as they
came, at once, so nothing waits in a queue and the server's memory does not grow with
the talking. What is not a valid packet of a connected client is dropped without an
answer (no one can make the server send to an address it has no client at).

The packets: qcommon/voice.h. The client's part: client/cl_voice.c.
===========================================================================
*/

#include "server.h"
#include "../qcommon/voice.h"

#define VOICE_HELLO_TIMEOUT		12000	// a listener that has not said hello for this long hears nothing
#define VOICE_HELLO_MSEC		250		// one hello in this time is answered, others are dropped
#define VOICE_TALK_MSEC			400		// a talker is talking until this long after its last frame

#define VOICE_PACKETS_PER_SEC	60		// 50 frames in a second and some room
#define VOICE_PACKET_BURST		12
#define VOICE_BYTE_BURST_MSEC	300		// the bytes a talker may send at once, as time of its rate

typedef struct {
	int			challenge;		// the connection this is for: cleared when the slot gets a new one
	int			connectTime;

	qboolean	listening;		// said hello with VOICE_HELLO_LISTEN
	int			helloTime;		// Sys_Milliseconds of the last hello
	unsigned	muted[2];		// the talkers this listener does not want, by client number
	qboolean	adminMuted;		// what this client says goes nowhere

	int			talkTime;		// of its last frame passed on
	int			lastRefill;		// the rate limit's tokens
	float		packetTokens;
	float		byteTokens;
} voiceClient_t;

static voiceClient_t	voiceClients[ MAX_CLIENTS ];

cvar_t	*sv_voice;
static cvar_t	*sv_voiceMaxBitrate;
static cvar_t	*sv_voiceMaxTalkers;


/*
=================
SV_VoiceClient

The voice state of a slot, for the connection the slot has now
=================
*/
static voiceClient_t *SV_VoiceClient( const client_t *cl ) {
	voiceClient_t *vc = &voiceClients[ cl - svs.clients ];

	if ( vc->challenge != cl->challenge || vc->connectTime != cl->lastConnectTime ) {
		Com_Memset( vc, 0, sizeof( *vc ) );
		vc->challenge = cl->challenge;
		vc->connectTime = cl->lastConnectTime;
	}
	return vc;
}


/*
=================
SV_VoiceSender

The client a voice packet is from, or NULL: the slot it names has to be in the game,
at the address the packet came from, with the key of its connection
=================
*/
static client_t *SV_VoiceSender( const netadr_t *from, const byte *p, int clientNum ) {
	client_t *cl;

	if ( clientNum < 0 || clientNum >= sv.maxclients ) {
		return NULL;
	}
	cl = &svs.clients[ clientNum ];
	if ( cl->state != CS_ACTIVE || cl->netchan.remoteAddress.type == NA_BOT ) {
		return NULL;
	}
	if ( !NET_CompareAdr( from, &cl->netchan.remoteAddress ) ) {
		return NULL;
	}
	if ( Voice_Get32( p + VOICE_HEADER_SIZE ) != Voice_Key( cl->challenge ) ) {
		return NULL;
	}
	return cl;
}


/*
=================
SV_VoiceMaxBitrate
=================
*/
static int SV_VoiceMaxBitrate( void ) {
	int kbps = sv_voiceMaxBitrate->integer;

	if ( kbps < VOICE_MIN_BITRATE ) {
		kbps = VOICE_MIN_BITRATE;
	} else if ( kbps > VOICE_MAX_BITRATE ) {
		kbps = VOICE_MAX_BITRATE;
	}
	return kbps;
}


/*
=================
SV_VoiceHello
=================
*/
static void SV_VoiceHello( client_t *cl, const byte *p ) {
	voiceClient_t *vc = SV_VoiceClient( cl );
	byte out[ VOICE_WELCOME_SIZE ];
	int now = Sys_Milliseconds();
	int flags;

	if ( p[ VOICE_HEADER_SIZE + 5 ] != VOICE_PROTOCOL ) {
		return;
	}
	if ( vc->helloTime && now - vc->helloTime < VOICE_HELLO_MSEC ) {
		return;
	}

	vc->helloTime = now;
	vc->listening = ( p[ VOICE_HEADER_SIZE + 6 ] & VOICE_HELLO_LISTEN ) != 0;
	vc->muted[0] = Voice_Get32( p + VOICE_HEADER_SIZE + 7 );
	vc->muted[1] = Voice_Get32( p + VOICE_HEADER_SIZE + 11 );

	flags = VOICE_WELCOME_ON;
	if ( vc->adminMuted ) {
		flags |= VOICE_WELCOME_MUTED;
	}

	Voice_PutHeader( out, VOICE_WELCOME );
	Voice_Put32( out + VOICE_HEADER_SIZE, Voice_Key( cl->challenge ) );
	out[ VOICE_HEADER_SIZE + 4 ] = VOICE_PROTOCOL;
	out[ VOICE_HEADER_SIZE + 5 ] = flags;
	Voice_Put16( out + VOICE_HEADER_SIZE + 6, SV_VoiceMaxBitrate() );
	NET_SendPacket( NS_SERVER, sizeof( out ), out, &cl->netchan.remoteAddress );
}


/*
=================
SV_VoiceAllowed

The rate limit of a talker, and the most talkers at once
=================
*/
static qboolean SV_VoiceAllowed( voiceClient_t *vc, int clientNum, int bytes ) {
	const float byteRate = SV_VoiceMaxBitrate() * 1000.0f / 8.0f * 1.3f;	// bytes a second, with Opus' VBR peaks
	const int now = Sys_Milliseconds();
	int elapsed, i, talkers;

	if ( !vc->lastRefill ) {
		vc->packetTokens = VOICE_PACKET_BURST;
		vc->byteTokens = byteRate * VOICE_BYTE_BURST_MSEC / 1000.0f;
	} else {
		elapsed = now - vc->lastRefill;
		if ( elapsed < 0 ) {
			elapsed = 0;
		} else if ( elapsed > 1000 ) {
			elapsed = 1000;
		}
		vc->packetTokens += elapsed * VOICE_PACKETS_PER_SEC / 1000.0f;
		vc->byteTokens += elapsed * byteRate / 1000.0f;
		if ( vc->packetTokens > VOICE_PACKET_BURST ) {
			vc->packetTokens = VOICE_PACKET_BURST;
		}
		if ( vc->byteTokens > byteRate * VOICE_BYTE_BURST_MSEC / 1000.0f ) {
			vc->byteTokens = byteRate * VOICE_BYTE_BURST_MSEC / 1000.0f;
		}
	}
	vc->lastRefill = now;

	if ( vc->packetTokens < 1.0f || vc->byteTokens < bytes ) {
		return qfalse;
	}
	vc->packetTokens -= 1.0f;
	vc->byteTokens -= bytes;

	// a new talker waits while as many as allowed are talking
	if ( sv_voiceMaxTalkers->integer > 0 && ( !vc->talkTime || now - vc->talkTime > VOICE_TALK_MSEC ) ) {
		talkers = 0;
		for ( i = 0; i < sv.maxclients; i++ ) {
			const voiceClient_t *other = &voiceClients[ i ];
			if ( i == clientNum || svs.clients[ i ].state != CS_ACTIVE ) {
				continue;
			}
			if ( other->challenge != svs.clients[ i ].challenge || other->connectTime != svs.clients[ i ].lastConnectTime ) {
				continue;
			}
			if ( other->talkTime && now - other->talkTime <= VOICE_TALK_MSEC ) {
				talkers++;
			}
		}
		if ( talkers >= sv_voiceMaxTalkers->integer ) {
			return qfalse;
		}
	}

	vc->talkTime = now;
	return qtrue;
}


/*
=================
SV_VoiceAudio

A talker's frame: on to every listener that wants it
=================
*/
static void SV_VoiceAudio( client_t *talker, const byte *p, int size ) {
	voiceClient_t *vc = SV_VoiceClient( talker );
	const int talkerNum = talker - svs.clients;
	byte out[ VOICE_AUDIO_HEAD + VOICE_MAX_PAYLOAD ];
	const int now = Sys_Milliseconds();
	int len, i;
	client_t *cl;

	len = Voice_Get16( p + VOICE_HEADER_SIZE + 8 );
	if ( len < 1 || len > VOICE_MAX_PAYLOAD || VOICE_AUDIO_HEAD + len != size ) {
		return;
	}
	if ( vc->adminMuted ) {
		return;
	}
	if ( !SV_VoiceAllowed( vc, talkerNum, len ) ) {
		return;
	}

	// what the listeners get: the talker's number in place of the key's owner
	Com_Memcpy( out, p, size );
	out[7] = VOICE_RELAY;
	out[ VOICE_HEADER_SIZE + 4 ] = (byte)talkerNum;

	for ( i = 0, cl = svs.clients; i < sv.maxclients; i++, cl++ ) {
		const voiceClient_t *lc;
		if ( i == talkerNum || cl->state != CS_ACTIVE || cl->netchan.remoteAddress.type == NA_BOT ) {
			continue;
		}
		lc = SV_VoiceClient( cl );
		if ( !lc->listening || !lc->helloTime || now - lc->helloTime > VOICE_HELLO_TIMEOUT ) {
			continue;
		}
		if ( lc->muted[ talkerNum >> 5 ] & ( 1u << ( talkerNum & 31 ) ) ) {
			continue;
		}
		Voice_Put32( out + VOICE_HEADER_SIZE, Voice_Key( cl->challenge ) );
		NET_SendPacket( NS_SERVER, size, out, &cl->netchan.remoteAddress );
	}
}


/*
=================
SV_VoicePacket

qtrue when the packet was a voice packet (used or dropped here), qfalse when it was
not one and is someone else's
=================
*/
qboolean SV_VoicePacket( const netadr_t *from, const msg_t *msg ) {
	const byte *p = msg->data;
	const int size = msg->cursize;
	const int type = Voice_PacketType( p, size );
	client_t *cl;

	if ( !type ) {
		return qfalse;
	}
	if ( !sv_voice->integer || sv.state != SS_GAME ) {
		return qtrue;
	}

	switch ( type ) {
	case VOICE_HELLO:
		if ( size != VOICE_HELLO_SIZE ) {
			break;
		}
		cl = SV_VoiceSender( from, p, p[ VOICE_HEADER_SIZE + 4 ] );
		if ( cl ) {
			SV_VoiceHello( cl, p );
		}
		break;

	case VOICE_AUDIO:
		if ( size <= VOICE_AUDIO_HEAD || size > VOICE_AUDIO_HEAD + VOICE_MAX_PAYLOAD ) {
			break;
		}
		cl = SV_VoiceSender( from, p, p[ VOICE_HEADER_SIZE + 4 ] );
		if ( cl ) {
			SV_VoiceAudio( cl, p, size );
		}
		break;

	default:
		break;
	}

	return qtrue;
}


/*
=================
SV_VoiceMute_f / SV_VoiceUnmute_f

mutevoice <client number>: what the client says goes nowhere, for as long as it is
connected (it is told so in the next welcome)
=================
*/
static client_t *SV_VoiceClientArg( void ) {
	const char *s = Cmd_Argv( 1 );
	int num;

	if ( !com_sv_running->integer || !svs.clients ) {
		Com_Printf( "Server is not running.\n" );
		return NULL;
	}
	if ( Cmd_Argc() != 2 || !*s || strspn( s, "0123456789" ) != strlen( s ) ) {
		Com_Printf( "Usage: %s <client number>\n", Cmd_Argv( 0 ) );
		return NULL;
	}
	num = atoi( s );
	if ( num < 0 || num >= sv.maxclients || svs.clients[ num ].state < CS_CONNECTED ) {
		Com_Printf( "No client in slot %s.\n", s );
		return NULL;
	}
	return &svs.clients[ num ];
}

static void SV_VoiceMute_f( void ) {
	client_t *cl = SV_VoiceClientArg();
	if ( cl ) {
		SV_VoiceClient( cl )->adminMuted = qtrue;
		Com_Printf( "Voice of %s" S_COLOR_WHITE " muted.\n", cl->name );
	}
}

static void SV_VoiceUnmute_f( void ) {
	client_t *cl = SV_VoiceClientArg();
	if ( cl ) {
		SV_VoiceClient( cl )->adminMuted = qfalse;
		Com_Printf( "Voice of %s" S_COLOR_WHITE " unmuted.\n", cl->name );
	}
}


/*
=================
SV_VoiceStatus_f
=================
*/
static void SV_VoiceStatus_f( void ) {
	const int now = Sys_Milliseconds();
	client_t *cl;
	int i;

	if ( !com_sv_running->integer || !svs.clients ) {
		Com_Printf( "Server is not running.\n" );
		return;
	}
	Com_Printf( "voice %s, up to %i kbit/s, %i talkers at once\n", sv_voice->integer ? "on" : "off",
		SV_VoiceMaxBitrate(), sv_voiceMaxTalkers->integer );
	Com_Printf( "num listening talking muted name\n" );
	for ( i = 0, cl = svs.clients; i < sv.maxclients; i++, cl++ ) {
		const voiceClient_t *vc;
		if ( cl->state < CS_CONNECTED ) {
			continue;
		}
		vc = SV_VoiceClient( cl );
		Com_Printf( "%3i %9s %7s %5s %s\n", i,
			( vc->listening && vc->helloTime && now - vc->helloTime <= VOICE_HELLO_TIMEOUT ) ? "yes" : "no",
			( vc->talkTime && now - vc->talkTime <= VOICE_TALK_MSEC ) ? "yes" : "no",
			vc->adminMuted ? "yes" : "no", cl->name );
	}
}


/*
=================
SV_VoiceInit
=================
*/
void SV_VoiceInit( void ) {
	sv_voice = Cvar_Get( "sv_voice", "1", CVAR_ARCHIVE_ND | CVAR_SERVERINFO );
	Cvar_CheckRange( sv_voice, "0", "1", CV_INTEGER );
	Cvar_SetDescription( sv_voice, "Voice chat: 1 the server passes players' voice on to the others, 0 it does not." );

	sv_voiceMaxBitrate = Cvar_Get( "sv_voiceMaxBitrate", "64", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_voiceMaxBitrate, "16", "64", CV_INTEGER );
	Cvar_SetDescription( sv_voiceMaxBitrate, "Voice chat: the most kbit/s a player's voice may take; clients asking for more send this." );

	sv_voiceMaxTalkers = Cvar_Get( "sv_voiceMaxTalkers", "8", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_voiceMaxTalkers, "0", "64", CV_INTEGER );
	Cvar_SetDescription( sv_voiceMaxTalkers, "Voice chat: how many players may talk at once (0 any number); a new one waits for a free place." );

	Cmd_AddCommand( "mutevoice", SV_VoiceMute_f );
	Cmd_AddCommand( "unmutevoice", SV_VoiceUnmute_f );
	Cmd_AddCommand( "voicestatus", SV_VoiceStatus_f );
}
