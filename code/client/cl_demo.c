/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
// cl_demo.c -- a demo read at the cgame's word, in any order
//
// A cgame that asks for it (the trap_Demo_* extensions, see CL_GetValue) takes the
// reading of the demo that is playing out of the engine's hands: the engine no longer
// reads by its clock and no longer ends the demo, and gives the cgame any snapshot of
// the file by its number, and the server commands around it. A demo's messages build
// on the ones before them, so the state of the parser is kept every two seconds of
// the demo (a key), and a snapshot that is not at hand is read towards from the key
// before it. A cgame that does not ask gets the demo as it always did.
//
// To go back in a demo a cgame has to be what it was then, and everything a cgame is
// lies in its memory, which is the engine's to copy: a state is that memory at a time
// of the demo (CL_DemoSaveState), the first one whole and the later ones as the words
// that differ from it. The cgame has one put back (CL_DemoRestoreState) and runs
// through the snapshots from there to the time it wants.

#include "client.h"
#include "../qcommon/vm_local.h"

#define DEMO_KEY_MSEC		2000				// of the demo, between two keys, to begin with
#define DEMO_KEY_BYTES		( 64 * 1024 * 1024 )	// all keys together, at most
#define DEMO_STATE_MSEC		2000				// the same of the cgame's states
#define DEMO_STATE_BYTES	( 128 * 1024 * 1024 )

typedef struct {
	int		sequence;		// the last message read
	int		serverTime;
	int		filePos;		// where the next one is
	int		words;
	int		*data;			// packed: runs of zero words left out
} demoKey_t;

typedef struct {
	int		time;
	int		words;
	int		*data;			// the first word of a run, how many, those words; and again
} demoState_t;

typedef struct {
	int		serverMessageSequence;
	int		serverCommandSequence;
	int		lastExecutedServerCommand;
	int		demoCommandSequence;
	int		parseEntitiesNum;
	int		newSnapshots;
	int		firstEntity;
	int		numEntities;
} demoKeyHead_t;

static struct {
	qboolean	open;
	int			firstSequence, lastSequence;	// snapshots: the one at hand when opened, the file's last
	int			firstTime, lastTime;
	int			endPos;			// the file after the last message that counts
	demoKey_t	*keys;
	int			numKeys, maxKeys;
	int			keyBytes;
	int			keyMsec;
	byte		*work;			// a key, not packed
	int			workSize;
	qboolean	restarted;		// the cgame that had this demo before was shut down in it

	int			*base;			// the cgame's memory at baseTime
	int			baseWords;
	int			baseTime;
	int			keepFirst, keepEnd;	// the words of it the cgame keeps for itself
	demoState_t	*states;
	int			numStates, maxStates;
	int			stateBytes;
	int			stateMsec;
} demo;

static qboolean demoRestarted;


qboolean CL_DemoDriven( void ) {
	return demo.open;
}


/*
=================
CL_DemoReadRaw

The next message of the file as it is, qfalse at the file's end
=================
*/
static qboolean CL_DemoReadRaw( msg_t *buf, byte *data, int *sequence ) {
	int s, len;

	if ( FS_Read( &s, 4, clc.demofile ) != 4 ) {
		return qfalse;
	}
	if ( FS_Read( &len, 4, clc.demofile ) != 4 ) {
		return qfalse;
	}
	len = LittleLong( len );
	if ( len < 0 || len > MAX_MSGLEN ) {
		return qfalse;
	}
	MSG_Init( buf, data, MAX_MSGLEN );
	buf->cursize = len;
	if ( FS_Read( buf->data, len, clc.demofile ) != len ) {
		return qfalse;
	}
	buf->readcount = 0;
	*sequence = LittleLong( s );
	return qtrue;
}


/*
=================
CL_DemoPeek

What a message is, without parsing it: svc_snapshot (and its time), svc_gamestate,
or svc_EOF for one of neither
=================
*/
static int CL_DemoPeek( msg_t *buf, int *serverTime ) {
	int cmd;

	MSG_Bitstream( buf );
	MSG_ReadLong( buf );	// the reliable acknowledge
	for ( ;; ) {
		if ( buf->readcount > buf->cursize ) {
			return svc_EOF;
		}
		cmd = MSG_ReadByte( buf );
		if ( cmd == svc_nop ) {
			continue;
		}
		if ( cmd == svc_serverCommand ) {
			MSG_ReadLong( buf );
			MSG_ReadString( buf );
			continue;
		}
		if ( cmd == svc_snapshot ) {
			*serverTime = MSG_ReadLong( buf );
			return svc_snapshot;
		}
		return cmd == svc_gamestate ? svc_gamestate : svc_EOF;
	}
}


/*
=================
CL_DemoScan

From where the file is to its end, or to the next gamestate (another map: not this
cgame's any more): the last snapshot there is. Messages behind it (commands alone)
are not the cgame's to ask for: the engine reads them when it has the demo again.
=================
*/
static void CL_DemoScan( void ) {
	msg_t	buf;
	byte	bufData[ MAX_MSGLEN_BUF ];
	int		start, sequence, type, serverTime;

	start = FS_FTell( clc.demofile );
	demo.endPos = start;
	demo.lastSequence = cl.snap.messageNum;
	demo.lastTime = cl.snap.serverTime;
	while ( CL_DemoReadRaw( &buf, bufData, &sequence ) ) {
		type = CL_DemoPeek( &buf, &serverTime );
		if ( type == svc_gamestate ) {
			break;
		}
		if ( type == svc_snapshot ) {
			demo.lastSequence = sequence;
			demo.lastTime = serverTime;
			demo.endPos = FS_FTell( clc.demofile );
		}
	}
	FS_Seek( clc.demofile, start, FS_SEEK_SET );
}


/*
=================
Keys
=================
*/
static qboolean CL_DemoSnapAtHand( const clSnapshot_t *snap ) {
	return snap->valid && cl.snap.messageNum - snap->messageNum >= 0
		&& cl.snap.messageNum - snap->messageNum < PACKET_BACKUP;
}


static int CL_DemoPackKey( void ) {
	demoKeyHead_t	*head;
	byte			*p;
	int				i, first, len;

	head = (demoKeyHead_t *)demo.work;
	head->serverMessageSequence = clc.serverMessageSequence;
	head->serverCommandSequence = clc.serverCommandSequence;
	head->lastExecutedServerCommand = clc.lastExecutedServerCommand;
	head->demoCommandSequence = clc.demoCommandSequence;
	head->parseEntitiesNum = cl.parseEntitiesNum;
	head->newSnapshots = cl.newSnapshots;

	// the entities of the snapshots that can still be asked for or built on
	first = cl.parseEntitiesNum;
	for ( i = 0; i < PACKET_BACKUP; i++ ) {
		if ( CL_DemoSnapAtHand( &cl.snapshots[i] ) && cl.snapshots[i].parseEntitiesNum - first < 0 ) {
			first = cl.snapshots[i].parseEntitiesNum;
		}
	}
	if ( cl.parseEntitiesNum - first > MAX_PARSE_ENTITIES ) {
		first = cl.parseEntitiesNum - MAX_PARSE_ENTITIES;
	}
	head->firstEntity = first;
	head->numEntities = cl.parseEntitiesNum - first;

	p = (byte *)( head + 1 );
	Com_Memcpy( p, &cl.snap, sizeof( cl.snap ) );
	p += sizeof( cl.snap );
	Com_Memcpy( p, cl.snapshots, sizeof( cl.snapshots ) );
	p += sizeof( cl.snapshots );
	for ( i = 0; i < head->numEntities; i++ ) {
		Com_Memcpy( p, &cl.parseEntities[ ( first + i ) & ( MAX_PARSE_ENTITIES - 1 ) ], sizeof( entityState_t ) );
		p += sizeof( entityState_t );
	}
	for ( i = 0; i < MAX_RELIABLE_COMMANDS; i++ ) {
		*p++ = clc.serverCommandsIgnore[i] ? 1 : 0;
		len = (int)strlen( clc.serverCommands[i] ) + 1;
		Com_Memcpy( p, clc.serverCommands[i], len );
		p += len;
	}
	while ( ( p - demo.work ) & 3 ) {
		*p++ = 0;
	}
	return (int)( p - demo.work ) / 4;
}


static void CL_DemoUnpackKey( void ) {
	const demoKeyHead_t	*head;
	const byte			*p;
	int					i, len;

	head = (const demoKeyHead_t *)demo.work;
	clc.serverMessageSequence = head->serverMessageSequence;
	clc.serverCommandSequence = head->serverCommandSequence;
	clc.lastExecutedServerCommand = head->lastExecutedServerCommand;
	clc.demoCommandSequence = head->demoCommandSequence;
	cl.parseEntitiesNum = head->parseEntitiesNum;
	cl.newSnapshots = head->newSnapshots;

	p = (const byte *)( head + 1 );
	Com_Memcpy( &cl.snap, p, sizeof( cl.snap ) );
	p += sizeof( cl.snap );
	Com_Memcpy( cl.snapshots, p, sizeof( cl.snapshots ) );
	p += sizeof( cl.snapshots );
	for ( i = 0; i < head->numEntities; i++ ) {
		Com_Memcpy( &cl.parseEntities[ ( head->firstEntity + i ) & ( MAX_PARSE_ENTITIES - 1 ) ], p, sizeof( entityState_t ) );
		p += sizeof( entityState_t );
	}
	for ( i = 0; i < MAX_RELIABLE_COMMANDS; i++ ) {
		clc.serverCommandsIgnore[i] = *p++ ? qtrue : qfalse;
		len = (int)strlen( (const char *)p ) + 1;
		Com_Memcpy( clc.serverCommands[i], p, len );
		p += len;
	}
}


// words of zero, words that are not, those words; and again
static int CL_DemoPackWords( const int *in, int words, int *out ) {
	int *start, i, n;

	start = out;
	for ( i = 0; i < words; ) {
		for ( n = 0; i + n < words && in[ i + n ] == 0; n++ ) {
		}
		*out++ = n;
		i += n;
		for ( n = 0; i + n < words && in[ i + n ] != 0; n++ ) {
		}
		*out++ = n;
		Com_Memcpy( out, in + i, n * 4 );
		out += n;
		i += n;
	}
	return (int)( out - start );
}


static void CL_DemoUnpackWords( const int *in, int inWords, int *out ) {
	const int *end;
	int n;

	for ( end = in + inWords; in < end; ) {
		n = *in++;
		Com_Memset( out, 0, n * 4 );
		out += n;
		n = *in++;
		Com_Memcpy( out, in, n * 4 );
		out += n;
		in += n;
	}
}


// every other key goes, and they are made half as often from now on
static void CL_DemoThinKeys( void ) {
	int i, k;

	for ( i = 1, k = 1; i < demo.numKeys; i++ ) {
		if ( i & 1 ) {
			demo.keyBytes -= demo.keys[i].words * 4;
			free( demo.keys[i].data );
		} else {
			demo.keys[k++] = demo.keys[i];
		}
	}
	demo.numKeys = k;
	demo.keyMsec *= 2;
}


static void CL_DemoAddKey( void ) {
	demoKey_t	*key;
	int			words, *packed;

	words = CL_DemoPackKey();
	packed = (int *)( demo.work + demo.workSize );	// behind it: twice as much at the worst
	words = CL_DemoPackWords( (const int *)demo.work, words, packed );
	while ( demo.numKeys > 1 && demo.keyBytes + words * 4 > DEMO_KEY_BYTES ) {
		CL_DemoThinKeys();
	}
	if ( demo.numKeys == demo.maxKeys ) {
		demo.maxKeys = demo.maxKeys ? demo.maxKeys * 2 : 64;
		demo.keys = realloc( demo.keys, demo.maxKeys * sizeof( demo.keys[0] ) );
		if ( !demo.keys ) {
			Com_Error( ERR_FATAL, "CL_DemoAddKey: out of memory" );
		}
	}
	key = &demo.keys[ demo.numKeys ];
	key->data = malloc( words * 4 );
	if ( !key->data ) {
		return;
	}
	Com_Memcpy( key->data, packed, words * 4 );
	key->words = words;
	key->sequence = clc.serverMessageSequence;
	key->serverTime = cl.snap.serverTime;
	key->filePos = FS_FTell( clc.demofile );
	demo.keyBytes += words * 4;
	demo.numKeys++;
}


static void CL_DemoRestoreKey( const demoKey_t *key ) {
	CL_DemoUnpackWords( key->data, key->words, (int *)demo.work );
	CL_DemoUnpackKey();
	FS_Seek( clc.demofile, key->filePos, FS_SEEK_SET );
}


/*
=================
CL_DemoNext

The next message read, as the engine reads one; qfalse at the end
=================
*/
static qboolean CL_DemoNext( void ) {
	msg_t	buf;
	byte	bufData[ MAX_MSGLEN_BUF ];
	int		sequence;
	const demoKey_t *last;

	if ( FS_FTell( clc.demofile ) >= demo.endPos || !CL_DemoReadRaw( &buf, bufData, &sequence ) ) {
		return qfalse;
	}
	clc.serverMessageSequence = sequence;
	clc.lastPacketTime = cls.realtime;
	clc.demoCommandSequence = clc.serverCommandSequence;
	CL_ParseServerMessage( &buf );

	last = &demo.keys[ demo.numKeys - 1 ];
	if ( sequence > last->sequence && cl.snap.valid && cl.snap.messageNum == sequence
		&& cl.snap.serverTime - last->serverTime >= demo.keyMsec ) {
		CL_DemoAddKey();
	}
	return qtrue;
}


/*
=================
CL_DemoSeek

The demo read to that message: the snapshots up to it are at hand then, as many as
the engine keeps. qfalse past the end.
=================
*/
static qboolean CL_DemoSeek( int sequence ) {
	const demoKey_t *key;
	int i;

	if ( sequence - clc.serverMessageSequence <= 0 && cl.snap.messageNum - sequence < PACKET_BACKUP ) {
		return qtrue;
	}
	if ( sequence > demo.lastSequence ) {
		return qfalse;
	}
	key = &demo.keys[0];
	for ( i = 1; i < demo.numKeys && demo.keys[i].sequence <= sequence; i++ ) {
		key = &demo.keys[i];
	}
	// back: from the key. Ahead: from the key if that is nearer than from here
	if ( sequence - clc.serverMessageSequence <= 0 || key->sequence > clc.serverMessageSequence ) {
		CL_DemoRestoreKey( key );
	}
	while ( clc.serverMessageSequence < sequence ) {
		if ( !CL_DemoNext() ) {
			return qfalse;
		}
	}
	return qtrue;
}


/*
=================
CL_DemoOpen

The cgame takes the demo over, as it stands. qfalse if there is nothing to take, or
the cgame was written for other calls than these (version).
=================
*/
qboolean CL_DemoOpen( int version ) {
	if ( version != DEMO_API_VERSION ) {
		return qfalse;
	}
	if ( demo.open ) {
		return qtrue;
	}
	if ( !clc.demoplaying || clc.demofile == FS_INVALID_HANDLE || cls.state != CA_ACTIVE || !cl.snap.valid
		|| clc.demorecording || com_timedemo->integer ) {
		return qfalse;
	}
	// it has to be a file that can be gone back in (one in a pk3 cannot: FS_Seek
	// says so, and the engine plays that demo itself)
	demo.endPos = FS_FTell( clc.demofile );
	if ( demo.endPos <= 0 || FS_Seek( clc.demofile, demo.endPos, FS_SEEK_SET ) != 0 ) {
		return qfalse;
	}
	demo.workSize = ( sizeof( demoKeyHead_t ) + sizeof( cl.snap ) + sizeof( cl.snapshots ) + sizeof( cl.parseEntities )
		+ sizeof( clc.serverCommands ) + MAX_RELIABLE_COMMANDS + 8 ) & ~3;
	demo.work = malloc( demo.workSize * 3 + 16 );
	if ( !demo.work ) {
		return qfalse;
	}
	demo.firstSequence = cl.snap.messageNum;
	demo.firstTime = cl.snap.serverTime;
	CL_DemoScan();
	demo.keyMsec = DEMO_KEY_MSEC;
	demo.numKeys = 0;
	demo.keyBytes = 0;
	CL_DemoAddKey();
	if ( !demo.numKeys ) {
		free( demo.work );
		demo.work = NULL;
		return qfalse;
	}
	demo.restarted = demoRestarted;
	demoRestarted = qfalse;
	demo.open = qtrue;
	return qtrue;
}


/*
=================
CL_DemoClose

The engine has the demo again. finish (the cgame gives it back): behind its last
snapshot, where the engine reads on: the file's end, or another map's gamestate.
A cgame cannot give a demo back in its middle: the engine's game state has not had
the config strings since it was opened (CL_GetServerCommand).
=================
*/
void CL_DemoClose( qboolean finish ) {
	int i, endPos;

	demoRestarted = qfalse;
	if ( !demo.open ) {
		return;
	}
	if ( finish && clc.demofile != FS_INVALID_HANDLE ) {
		// its last snapshots are at hand then, for a cgame that has not had them yet
		CL_DemoSeek( demo.lastSequence );
	}
	for ( i = 0; i < demo.numKeys; i++ ) {
		free( demo.keys[i].data );
	}
	free( demo.keys );
	free( demo.work );
	for ( i = 0; i < demo.numStates; i++ ) {
		free( demo.states[i].data );
	}
	free( demo.states );
	free( demo.base );
	endPos = demo.endPos;
	Com_Memset( &demo, 0, sizeof( demo ) );

	if ( clc.demofile != FS_INVALID_HANDLE ) {
		if ( finish ) {
			FS_Seek( clc.demofile, endPos, FS_SEEK_SET );
		}
		// the engine's clock goes on from the snapshot at hand
		cl.serverTime = cl.oldServerTime = cl.snap.serverTime;
		cl.serverTimeDelta = cl.snap.serverTime - cls.realtime;
		cl.oldFrameServerTime = cl.snap.serverTime;
	}
}


/*
=================
CL_DemoCGameShutdown

The cgame goes while it has the demo (vid_restart, snd_restart, or the demo's end):
the demo is put back to where that cgame took it, so that the next one begins as
that one did, and is told so (CL_DemoInfo).
=================
*/
void CL_DemoCGameShutdown( void ) {
	qboolean again;

	if ( !demo.open ) {
		return;
	}
	again = clc.demoplaying && clc.demofile != FS_INVALID_HANDLE;
	if ( again ) {
		CL_DemoRestoreKey( &demo.keys[0] );
	}
	CL_DemoClose( qfalse );
	demoRestarted = again;
}


/*
=================
States of the cgame
=================
*/
static qboolean CL_DemoStateRange( int keep, int keepBytes, int *words, int *keepFirst, int *keepEnd ) {
	unsigned int end;

	// (a cgame that is not a QVM has its memory where the engine does not know)
	if ( !demo.open || !cgvm || cgvm->dllHandle || !cgvm->dataBase ) {
		return qfalse;
	}
	end = cgvm->exactDataLength;
	if ( end > (unsigned int)cgvm->stackBottom ) {
		end = cgvm->stackBottom;	// what is being run now is not part of it
	}
	if ( keep < 0 || keepBytes < 0 || (unsigned int)keep > end || (unsigned int)keepBytes > end - keep ) {
		return qfalse;
	}
	*words = end / 4;
	*keepFirst = keep / 4;
	*keepEnd = ( keep + keepBytes + 3 ) / 4;
	return qtrue;
}


// the words that are not the base's: counted (out is NULL), or written
static int CL_DemoStateDiff( const int *mem, int *out ) {
	int i, n, *run;

	n = 0;
	run = NULL;
	for ( i = 0; i < demo.baseWords; i++ ) {
		if ( i == demo.keepFirst ) {
			i = demo.keepEnd;
			run = NULL;
			if ( i >= demo.baseWords ) {
				break;
			}
		}
		if ( mem[i] == demo.base[i] ) {
			run = NULL;
			continue;
		}
		if ( !run ) {
			if ( out ) {
				out[n] = i;
				out[n + 1] = 0;
			}
			run = out ? out + n : (int *)demo.base;
			n += 2;
		}
		if ( out ) {
			out[n] = mem[i];
			run[1]++;
		}
		n++;
	}
	return n;
}


// every other state goes, and they are saved half as often from now on
static void CL_DemoThinStates( void ) {
	int i, k;

	for ( i = 0, k = 0; i < demo.numStates; i++ ) {
		if ( i & 1 ) {
			demo.stateBytes -= demo.states[i].words * 4;
			free( demo.states[i].data );
		} else {
			demo.states[k++] = demo.states[i];
		}
	}
	demo.numStates = k;
	demo.stateMsec *= 2;
}


/*
=================
CL_DemoSaveState

The cgame's memory as it is, for that time of the demo, if one is due. keep is what
of it the cgame keeps for itself across a restore: the same every time. The first
call sets the earliest time that can be gone back to. 1: saved, 0: none was due,
DEMO_STATE_CANNOT.
=================
*/
int CL_DemoSaveState( int time, int keep, int keepBytes ) {
	const int	*mem;
	demoState_t	*state;
	int			words, keepFirst, keepEnd;

	if ( !CL_DemoStateRange( keep, keepBytes, &words, &keepFirst, &keepEnd ) ) {
		return DEMO_STATE_CANNOT;
	}
	mem = (const int *)cgvm->dataBase;
	if ( !demo.base ) {
		demo.base = malloc( words * 4 );
		if ( !demo.base ) {
			return DEMO_STATE_CANNOT;
		}
		Com_Memcpy( demo.base, mem, words * 4 );
		demo.baseWords = words;
		demo.baseTime = time;
		demo.keepFirst = keepFirst;
		demo.keepEnd = keepEnd;
		demo.stateMsec = DEMO_STATE_MSEC;
		demo.stateBytes = words * 4;
		return 1;
	}
	if ( words != demo.baseWords || keepFirst != demo.keepFirst || keepEnd != demo.keepEnd ) {
		return DEMO_STATE_CANNOT;
	}
	if ( time - ( demo.numStates ? demo.states[ demo.numStates - 1 ].time : demo.baseTime ) < demo.stateMsec ) {
		return 0;
	}
	words = CL_DemoStateDiff( mem, NULL );
	while ( demo.numStates > 1 && demo.stateBytes + words * 4 > DEMO_STATE_BYTES ) {
		CL_DemoThinStates();
	}
	if ( demo.numStates && time - demo.states[ demo.numStates - 1 ].time < demo.stateMsec ) {
		return 0;
	}
	if ( demo.numStates == demo.maxStates ) {
		demo.maxStates = demo.maxStates ? demo.maxStates * 2 : 64;
		demo.states = realloc( demo.states, demo.maxStates * sizeof( demo.states[0] ) );
		if ( !demo.states ) {
			Com_Error( ERR_FATAL, "CL_DemoSaveState: out of memory" );
		}
	}
	state = &demo.states[ demo.numStates ];
	state->data = malloc( words * 4 + 4 );
	if ( !state->data ) {
		return 0;	// the ones there are go on being of use
	}
	CL_DemoStateDiff( mem, state->data );
	state->words = words;
	state->time = time;
	demo.stateBytes += words * 4;
	demo.numStates++;
	return 1;
}


/*
=================
CL_DemoRestoreState

The cgame's memory as it was last saved at or before that time, but for what it
keeps, unless from where it is now (from) it is as near: 0 then, else 1 for the
first state and 2 and up for the later ones. DEMO_STATE_CANNOT: there is none to
put back, and the cgame cannot go back in the demo.
=================
*/
int CL_DemoRestoreState( int time, int from, int keep, int keepBytes ) {
	const int	*p, *end;
	int			*mem;
	int			words, keepFirst, keepEnd, i, state;

	if ( !demo.base || !CL_DemoStateRange( keep, keepBytes, &words, &keepFirst, &keepEnd )
		|| words != demo.baseWords || keepFirst != demo.keepFirst || keepEnd != demo.keepEnd ) {
		return DEMO_STATE_CANNOT;
	}
	state = -1;
	for ( i = 0; i < demo.numStates && demo.states[i].time <= time; i++ ) {
		state = i;
	}
	if ( time >= from && ( state < 0 ? demo.baseTime : demo.states[state].time ) <= from ) {
		return 0;
	}
	mem = (int *)cgvm->dataBase;
	Com_Memcpy( mem, demo.base, keepFirst * 4 );
	if ( keepEnd < words ) {
		Com_Memcpy( mem + keepEnd, demo.base + keepEnd, ( words - keepEnd ) * 4 );
	}
	if ( state >= 0 ) {
		p = demo.states[state].data;
		for ( end = p + demo.states[state].words; p < end; p += 2 + p[1] ) {
			Com_Memcpy( mem + p[0], p + 2, p[1] * 4 );
		}
	}
	return state + 2;
}


/*
=================
CL_DemoInfo

The first count of the DEMO_INFO_ values (cg_public.h). Without a demo they are 0,
but for the two of the video.
=================
*/
void CL_DemoInfo( int *info, int count ) {
	int values[DEMO_INFO_COUNT], i;

	Com_Memset( values, 0, sizeof( values ) );
	if ( demo.open ) {
		values[DEMO_INFO_FIRST_SNAPSHOT] = demo.firstSequence;
		values[DEMO_INFO_LAST_SNAPSHOT] = demo.lastSequence;
		values[DEMO_INFO_FIRST_TIME] = demo.firstTime;
		values[DEMO_INFO_LAST_TIME] = demo.lastTime;
		values[DEMO_INFO_KEYS] = demo.numKeys;
		values[DEMO_INFO_KEY_BYTES] = demo.keyBytes;
		values[DEMO_INFO_RESTARTED] = demo.restarted;
		values[DEMO_INFO_STATES] = demo.numStates;
		values[DEMO_INFO_STATE_BYTES] = demo.stateBytes;
		values[DEMO_INFO_STATE_MSEC] = demo.stateMsec;
	}
	values[DEMO_INFO_VIDEO] = CL_VideoRecording();
	values[DEMO_INFO_FRAME_MSEC] = cls.frametime;
	for ( i = 0; i < count && i < ARRAY_LEN( values ); i++ ) {
		info[i] = values[i];
	}
}


/*
=================
CL_DemoSnapshot

Any snapshot of the demo; qfalse if the message of that number has none
=================
*/
qboolean CL_DemoSnapshot( int sequence ) {
	if ( !demo.open || !CL_DemoSeek( sequence ) ) {
		return qfalse;
	}
	return cl.snap.messageNum - sequence >= 0;
}


/*
=================
CL_DemoServerCommand

A server command of around where the demo was last read to; qfalse if it is not
among those the engine has there
=================
*/
qboolean CL_DemoServerCommand( int sequence ) {
	if ( !demo.open ) {
		return qfalse;
	}
	while ( clc.serverCommandSequence - sequence < 0 ) {
		if ( !CL_DemoNext() ) {
			return qfalse;
		}
	}
	return clc.serverCommandSequence - sequence < MAX_RELIABLE_COMMANDS;
}
