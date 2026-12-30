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
// cl_demo.c -- the demo player
//
// With df_demo_player 1 (the default) the engine takes a demo that is playing out of
// its own clock's hands and plays it at a time of its own, counted from the real clock
// in parts of a millisecond, for any QVM cgame of DeFRaG and for the cgame of another
// mod that asks for the player's calls (3: for any mod's; DP_Wanted). It plays at any speed, down to a
// standstill and backwards, and goes to any time of the demo ("Saved states and
// seeking"), by commands to bind or by its own keys and a bar ("The controls"). At the
// demo's end the engine reads on as it always did; once someone has sought or paused,
// the player stays at the end instead, so that one can go back from there.
//
// The timescale cvar is the user's and is left alone: the demo goes at the player's
// speed times it.
//
// df_demo_player 2 also says what it does, and at the end prints a count and a sum of
// what the cgame was given; -1 prints the same of a demo the engine plays, to hold
// against it.
//
// The reading. A demo's messages build on the ones before them, so the state of the
// parser is kept every two seconds of the demo (a key), and a snapshot that is not at
// hand is read towards from the key before it.
//
// What a cgame can add (CL_GetValue): trap_Demo_State_ODFE says what the player does in
// the frame being drawn (the time's part of a millisecond, the speed, a catching up);
// trap_Demo_AddMarkRule_ODFE says which bits of a stat mark a run's start, checkpoint
// and end on the bar; trap_Demo_Keep_ODFE names a part of its memory that stays as it is
// when the demo is shown at another time.

#include "client.h"
#include "../qcommon/vm_local.h"
#include "cl_demostates.h"

#define DEMO_KEY_MSEC		2000				// of the demo, between two keys, to begin with
#define DEMO_KEY_BYTES		( 64 * 1024 * 1024 )	// all keys together, at most
#define DEMO_STATE_MSEC		2000				// of the demo, between two of the cgame's states
#define DEMO_FINE_MSEC		200					// the same just behind where a seek back goes
#define DEMO_STATE_BYTES	( 128 * 1024 * 1024 )	// all states together, at most (the first not counted)

#define DP_SEEK_FIRST		100		// ms of the real clock a seek takes in its first frame, at most
#define DP_SEEK_STEP		40		// and in each frame after, while the demo is shown going there

#define DP_MAX_MARKS		1024
#define DP_MAX_KEYS			512
#define DP_MAX_RULES		8

#define DP_COUNT(a)			((int)(sizeof(a) / sizeof((a)[0])))

#define DP_OFF				1
#define DP_PLAY				2
#define DP_RELEASED			3

// playerState_t persistant[] (bg_public.h): a mark is only between two snapshots of one life
#define DP_PERS_TEAM		3
#define DP_PERS_SPAWN_COUNT	4

#define DP_HEAD_BYTES		((int)(size_t)&((snapshot_t *)0)->entities)	// up to numEntities

typedef struct {
	int		sequence;			// the last message read
	int		serverTime;
	int		commandSequence;	// the last server command read
	int		filePos;			// where the next one is
	int		words;
	int		*data;				// packed: runs of zero words left out
} demoKey_t;

typedef struct {
	int		bytes;
	byte	*data;			// dataCount, stringOffsets, stringData up to dataCount
} demoGameState_t;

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

typedef struct {
	int		time;
	int		kind;			// DEMO_MARK_
} dpMark_t;

typedef struct {
	int		stat, mask, kind;
} dpRule_t;

// the reading
static struct {
	qboolean	open;
	int			firstSequence, lastSequence;	// snapshots: the one at hand when opened, the file's last
	int			firstTime, lastTime;
	int			endPos;			// the file after the last message that counts
	qboolean	more;			// another map follows there
	int			*idxNum, *idxTime;	// the snapshots from the cgame's when opened to the last
	int			numIdx, maxIdx;
	demoKey_t	*keys;
	int			numKeys, maxKeys;
	int			keyBytes;
	int			keyMsec;
	byte		*work;			// a key, not packed
	int			workSize;
	qboolean	restarted;		// the cgame that had this demo before was shut down in it

	demoStates_t	states;		// the cgame's memory (cl_demostates.c); info: the game state, the last command
	qboolean		haveStates;
	demoGameState_t	*gameStates;	// the cgame's config strings, as they were for the states
	int			numGameStates, maxGameStates;
	int			gameState;		// the one cl.gameState is, -1: changed since
} demo;

static qboolean demoRestarted;

// the player: everything of it, from the cgame's start to its end
typedef struct {
	int mode;				// DP_OFF and so on, 0: not decided yet
	qboolean asked;			// the cgame asked for the player's calls

	// df_demo_player 2: more is said
	int check;
	int backFrames, backCost, backWorst;
	int planStep, planPausedAt;
	qhandle_t planPic;		// dp_plan's pic:
	int frames;				// drawn since the player has the demo

	// the demo
	int firstNum;
	int firstTime, lastTime;

	// the time
	int ms;
	float frac;
	float speed;
	float scale;			// the timescale cvar
	int lastReal;
	qboolean started;
	int resumeMs;			// after a restart of the cgame: where to go
	float resumeSpeed;
	qboolean resumed;
	int lastFrame;			// cls.framecount of the frame the time was set for

	// the cgame
	int cgFrames;			// drawn since it began
	int cgTime;				// the time it was last run at
	int mute;				// DEMO_MUTE_ of the frame being run
	int catchUp;			// 0, 1: a frame of catching up, 2: the first after a state was put back
	qboolean jumped;		// the frame drawn is the first after a seek
	int frameTime;
	float frameFrac;

	// saved states and seeking
	qboolean haveBase;		// the first state is saved
	int baseTime;
	qboolean seekPending;
	int seekTo;
	qboolean quietSeek;		// one of playing backwards: nothing said, done in the frame
	qboolean interactive;	// someone seeks: the end of the demo is not let go
	qboolean seeking;		// on the way to seekTarget, over more than one frame
	int seekTarget;
	int seekFrom;			// where the cgame went on from
	int seekHow;			// what CL_DemoRestoreState said
	int seekCount;			// snapshots run through
	int seekBegan;			// by the real clock
	qboolean seekRestored;	// the next frame run is the first after a state was put back
	qboolean fine;			// a seek back: states close together just behind seekTarget

	// the marks
	dpMark_t marks[DP_MAX_MARKS];		// where runs start, pass a checkpoint and end
	int numMarks;
	dpRule_t rules[DP_MAX_RULES];		// the cgame's
	int numRules;
	dsPart_t keeps[DS_MAX_SKIPS];		// the cgame's memory that no state has, in order
	int numKeeps;
	clSnapshot_t scan;		// the last snapshot looked at for marks
	qboolean haveScan;
	int scanned;

	// the controls
	qboolean controls;		// the keys and the mouse are the player's
	float cursorX, cursorY;
	qboolean pointer;		// the system's cursor stands for it (cl_cursor.c)
	int ownFrame;			// the last frame that wanted one of our own
	qboolean dragging;
	qhandle_t cursor, cursorBack;
	int barY;				// df_demo_bar_y, within the screen
	int barUntil;			// the bar is drawn until then, by the real clock
	float speedBefore;		// the pause
	qboolean mouseWas;		// the button, the frame before
	byte keyDown[DP_MAX_KEYS];	// to tell a key held from a key pressed
	qboolean keyLeft;		// the last key was not the player's: its bind runs
	qboolean scrub;			// +df_demo_scrub: the mouse moves the demo
	qboolean scrubCatch;	// and has the keys for it alone
	float scrubSpeed;
	float scrubFrac;		// of a millisecond, from the mouse

	// what the cgame was given
	int seen, seenHash, seenCommands, seenCommandHash;
} dpState_t;

static dpState_t dp;

// a restart of the cgame in the middle of a demo: where the demo was shown
static struct {
	qboolean	set;
	int			ms;
	float		speed;
} dpResume;

static cvar_t *df_demo_player;
static cvar_t *df_demo_bar_y;
static cvar_t *df_demo_scrub_ms;

static void DP_BarPlace( void );
static void DP_ShowBar( void );
static void DP_Scrub( qboolean on );
static void DP_Plan( void );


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


static void CL_DemoIndexAdd( int sequence, int serverTime ) {
	if ( demo.numIdx && serverTime - demo.idxTime[ demo.numIdx - 1 ] <= 0 ) {
		return;
	}
	if ( demo.numIdx == demo.maxIdx ) {
		demo.maxIdx = demo.maxIdx ? demo.maxIdx * 2 : 4096;
		demo.idxNum = realloc( demo.idxNum, demo.maxIdx * sizeof( int ) );
		demo.idxTime = realloc( demo.idxTime, demo.maxIdx * sizeof( int ) );
		if ( !demo.idxNum || !demo.idxTime ) {
			Com_Error( ERR_FATAL, "CL_DemoIndexAdd: out of memory" );
		}
	}
	demo.idxNum[ demo.numIdx ] = sequence;
	demo.idxTime[ demo.numIdx ] = serverTime;
	demo.numIdx++;
}


/*
=================
CL_DemoScan

From where the file is to its end, or to the next gamestate (another map: not this
cgame's any more): every snapshot there is. Messages behind the last one (commands
alone) are not the player's: the engine reads them when it has the demo again.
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
			demo.more = qtrue;
			break;
		}
		if ( type == svc_snapshot ) {
			demo.lastSequence = sequence;
			demo.lastTime = serverTime;
			demo.endPos = FS_FTell( clc.demofile );
			CL_DemoIndexAdd( sequence, serverTime );
		}
	}
	FS_Seek( clc.demofile, start, FS_SEEK_SET );
}


// the first snapshot of the index after that time, numIdx if none
static int CL_DemoIdxAfter( int time ) {
	int lo, hi, mid;

	lo = 0;
	hi = demo.numIdx;
	while ( lo < hi ) {
		mid = ( lo + hi ) >> 1;
		if ( demo.idxTime[mid] - time > 0 ) {
			hi = mid;
		} else {
			lo = mid + 1;
		}
	}
	return lo;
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


// (the last command the cgame was given is the cgame's: put back with its states)
static void CL_DemoUnpackKey( void ) {
	const demoKeyHead_t	*head;
	const byte			*p;
	int					i, len;

	head = (const demoKeyHead_t *)demo.work;
	clc.serverMessageSequence = head->serverMessageSequence;
	clc.serverCommandSequence = head->serverCommandSequence;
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
	key->commandSequence = clc.serverCommandSequence;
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


// that snapshot, if the demo has it and it is at hand
static const clSnapshot_t *CL_DemoSnapAt( int sequence ) {
	const clSnapshot_t *snap;

	if ( cl.snap.messageNum - sequence < 0 || cl.snap.messageNum - sequence >= PACKET_BACKUP ) {
		return NULL;
	}
	snap = &cl.snapshots[ sequence & PACKET_MASK ];
	return snap->valid && snap->messageNum == sequence ? snap : NULL;
}


/*
=================
The config strings the cgame was given

The engine's game state is the cgame's (CL_GetServerCommand): a state of the cgame
holds which it was.
=================
*/
static int CL_DemoGameStateNow( void ) {
	demoGameState_t	*gs;
	byte			*p;
	int				bytes, i;

	if ( demo.gameState >= 0 ) {
		return demo.gameState;
	}
	// one that is kept already (after a state was put back, the same strings come again)
	bytes = sizeof( int ) + sizeof( cl.gameState.stringOffsets ) + cl.gameState.dataCount;
	for ( i = demo.numGameStates - 1; i >= 0; i-- ) {
		gs = &demo.gameStates[i];
		p = gs->data + sizeof( int );
		if ( gs->bytes == bytes && !memcmp( p, cl.gameState.stringOffsets, sizeof( cl.gameState.stringOffsets ) )
			&& !memcmp( p + sizeof( cl.gameState.stringOffsets ), cl.gameState.stringData, cl.gameState.dataCount ) ) {
			demo.gameState = i;
			return i;
		}
	}
	if ( demo.numGameStates == demo.maxGameStates ) {
		demo.maxGameStates = demo.maxGameStates ? demo.maxGameStates * 2 : 16;
		demo.gameStates = realloc( demo.gameStates, demo.maxGameStates * sizeof( demo.gameStates[0] ) );
		if ( !demo.gameStates ) {
			Com_Error( ERR_FATAL, "CL_DemoGameStateNow: out of memory" );
		}
	}
	bytes = sizeof( int ) + sizeof( cl.gameState.stringOffsets ) + cl.gameState.dataCount;
	gs = &demo.gameStates[ demo.numGameStates ];
	gs->data = malloc( bytes );
	if ( !gs->data ) {
		Com_Error( ERR_FATAL, "CL_DemoGameStateNow: out of memory" );
	}
	gs->bytes = bytes;
	p = gs->data;
	Com_Memcpy( p, &cl.gameState.dataCount, sizeof( int ) );
	p += sizeof( int );
	Com_Memcpy( p, cl.gameState.stringOffsets, sizeof( cl.gameState.stringOffsets ) );
	p += sizeof( cl.gameState.stringOffsets );
	Com_Memcpy( p, cl.gameState.stringData, cl.gameState.dataCount );
	demo.gameState = demo.numGameStates++;
	return demo.gameState;
}


static void CL_DemoUseGameState( int index ) {
	const byte *p;

	if ( index < 0 || index >= demo.numGameStates || demo.gameState == index ) {
		return;
	}
	p = demo.gameStates[index].data;
	Com_Memset( &cl.gameState, 0, sizeof( cl.gameState ) );
	Com_Memcpy( &cl.gameState.dataCount, p, sizeof( int ) );
	p += sizeof( int );
	Com_Memcpy( cl.gameState.stringOffsets, p, sizeof( cl.gameState.stringOffsets ) );
	p += sizeof( cl.gameState.stringOffsets );
	Com_Memcpy( cl.gameState.stringData, p, cl.gameState.dataCount );
	demo.gameState = index;
}


// a config string the cgame was given changed cl.gameState
void CL_DemoGameStateChanged( void ) {
	demo.gameState = -1;
}


/*
=================
CL_DemoOpen

The player takes the demo over, as it stands. NULL, or why there is nothing to take.
=================
*/
static const char *CL_DemoOpen( void ) {
	const clSnapshot_t *snap;
	int n;

	if ( demo.open ) {
		return NULL;
	}
	if ( clc.demorecording ) {
		return "a demo is being recorded";
	}
	if ( !clc.demoplaying || clc.demofile == FS_INVALID_HANDLE || cls.state != CA_ACTIVE || !cl.snap.valid ) {
		return "the demo is not playing";
	}
	// it has to be a file that can be gone back in (one in a pk3 cannot: FS_Seek
	// says so, and the engine plays that demo itself)
	demo.endPos = FS_FTell( clc.demofile );
	if ( demo.endPos <= 0 || FS_Seek( clc.demofile, demo.endPos, FS_SEEK_SET ) != 0 ) {
		return "the demo is in a pk3, where it cannot be gone back in";
	}
	demo.workSize = ( sizeof( demoKeyHead_t ) + sizeof( cl.snap ) + sizeof( cl.snapshots ) + sizeof( cl.parseEntities )
		+ sizeof( clc.serverCommands ) + MAX_RELIABLE_COMMANDS + 8 ) & ~3;
	demo.work = malloc( demo.workSize * 3 + 16 );
	if ( !demo.work ) {
		return "out of memory";
	}
	demo.firstSequence = cl.snap.messageNum;

	// the snapshots the engine has at hand, from the one the cgame shows
	demo.firstTime = cl.snap.serverTime;
	for ( n = cl.snap.messageNum - PACKET_BACKUP + 1; n <= cl.snap.messageNum; n++ ) {
		snap = CL_DemoSnapAt( n );
		if ( snap && snap->serverTime - dp.cgTime <= 0 ) {
			demo.firstTime = snap->serverTime;
		}
	}
	demo.numIdx = 0;
	for ( n = cl.snap.messageNum - PACKET_BACKUP + 1; n <= cl.snap.messageNum; n++ ) {
		snap = CL_DemoSnapAt( n );
		if ( snap && snap->serverTime - demo.firstTime >= 0 ) {
			CL_DemoIndexAdd( n, snap->serverTime );
		}
	}
	CL_DemoScan();
	if ( !demo.numIdx ) {
		free( demo.work );
		demo.work = NULL;
		return "the demo has no snapshots ahead";
	}
	demo.keyMsec = DEMO_KEY_MSEC;
	demo.numKeys = 0;
	demo.keyBytes = 0;
	CL_DemoAddKey();
	if ( !demo.numKeys ) {
		free( demo.work );
		demo.work = NULL;
		free( demo.idxNum );
		free( demo.idxTime );
		demo.idxNum = demo.idxTime = NULL;
		demo.numIdx = demo.maxIdx = 0;
		return "out of memory";
	}
	demo.gameState = -1;
	demo.restarted = demoRestarted;
	demoRestarted = qfalse;
	demo.open = qtrue;
	return NULL;
}


/*
=================
CL_DemoClose

The engine has the demo again. finish (the player lets it go at its end): behind its
last snapshot, where the engine reads on: the file's end, or another map's gamestate.
=================
*/
void CL_DemoClose( qboolean finish ) {
	int i, endPos;

	demoRestarted = qfalse;
	// (also when an error ended a frame of catching up: the cgame's shutdown is heard)
	dp.mute = DEMO_MUTE_NONE;
	dp.catchUp = 0;
	if ( !demo.open ) {
		return;
	}
	if ( dp.mode == DP_PLAY ) {
		dp.mode = DP_OFF;	// (DP_Release says otherwise)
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
	DS_Free( &demo.states );
	for ( i = 0; i < demo.numGameStates; i++ ) {
		free( demo.gameStates[i].data );
	}
	free( demo.gameStates );
	free( demo.idxNum );
	free( demo.idxTime );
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
States of the cgame
=================
*/
static qboolean CL_DemoStateRange( int *words ) {
	unsigned int end;

	// (a cgame that is not a QVM has its memory where the engine does not know)
	if ( !demo.open || !cgvm || cgvm->dllHandle || !cgvm->dataBase ) {
		return qfalse;
	}
	end = cgvm->exactDataLength;
	if ( end > (unsigned int)cgvm->stackBottom ) {
		end = cgvm->stackBottom;	// what is being run now is not part of it
	}
	*words = end / 4;
	return qtrue;
}


/*
=================
CL_DemoSaveState

The cgame's memory as it is, for that time of the demo, if one is due: none is closer
to it than spacing (ms). The first call sets the earliest time that can be gone back to.
playhead: where the demo is shown, where states are kept close together when there are
too many. 1: saved, 0: none was due, -1: the engine cannot keep states of this cgame.
=================
*/
static int CL_DemoSaveState( int time, int spacing, int playhead ) {
	demoStates_t	*ds;
	int				words, i;

	if ( !CL_DemoStateRange( &words ) ) {
		return -1;
	}
	ds = &demo.states;
	if ( !demo.haveStates ) {
		demo.gameState = -1;
		if ( !DS_Init( ds, (const int *)cgvm->dataBase, words, dp.keeps, dp.numKeeps, time, CL_DemoGameStateNow(),
				clc.lastExecutedServerCommand ) ) {
			return -1;
		}
		demo.haveStates = qtrue;
		return 1;
	}
	if ( words != ds->words ) {
		return -1;
	}
	i = DS_Find( ds, time );
	if ( time - DS_Time( ds, i ) < spacing || ( i + 1 < ds->num && ds->states[ i + 1 ].time - time < spacing ) ) {
		return 0;
	}
	if ( !DS_Save( ds, (const int *)cgvm->dataBase, time, CL_DemoGameStateNow(), clc.lastExecutedServerCommand ) ) {
		return 0;	// the ones there are go on being of use
	}
	DS_Thin( ds, DEMO_STATE_BYTES, playhead, DEMO_FINE_MSEC );
	return 1;
}


/*
=================
CL_DemoRestoreState

The cgame's memory as it was last saved at or before that time, unless from where it
is now (from) it is as near: 0 then, else 1 for the first state and 2 and up for the
later ones; *at is the time of the one put back. -1: there is none to put back, and
the cgame cannot go back in the demo.
=================
*/
static int CL_DemoRestoreState( int time, int from, int *at ) {
	demoStates_t	*ds;
	const int		*info;
	int				words, state;

	ds = &demo.states;
	if ( !demo.haveStates || !CL_DemoStateRange( &words ) || words != ds->words ) {
		return -1;
	}
	state = DS_Find( ds, time );
	if ( time >= from && DS_Time( ds, state ) <= from ) {
		return 0;
	}
	if ( !DS_Restore( ds, state, (int *)cgvm->dataBase ) ) {
		return -1;
	}
	info = DS_Info( ds, state );
	CL_DemoUseGameState( info[0] );
	clc.lastExecutedServerCommand = info[1];
	*at = DS_Time( ds, state );
	return state + 2;
}


// a part of the cgame's memory that the states are to be without; not once there are some
qboolean CL_DemoKeep( int version, intptr_t address, int bytes ) {
	int i, first, words;

	if ( version != DEMO_API_VERSION || demo.haveStates || dp.numKeeps == DS_MAX_SKIPS
		|| !cgvm || cgvm->dllHandle ) {
		return qfalse;
	}
	if ( address < 0 || bytes <= 0 || ( ( address | bytes ) & 3 )
		|| address > cgvm->exactDataLength || bytes > cgvm->exactDataLength - address ) {
		return qfalse;
	}
	first = address / 4;
	words = bytes / 4;
	for ( i = 0; i < dp.numKeeps && dp.keeps[i].first < first; i++ ) {
	}
	if ( ( i > 0 && dp.keeps[ i - 1 ].first + dp.keeps[ i - 1 ].words > first )
		|| ( i < dp.numKeeps && first + words > dp.keeps[i].first ) ) {
		return qfalse;
	}
	memmove( &dp.keeps[ i + 1 ], &dp.keeps[i], ( dp.numKeeps - i ) * sizeof( dp.keeps[0] ) );
	dp.keeps[i].first = first;
	dp.keeps[i].words = words;
	dp.numKeeps++;
	return qtrue;
}


/*
=================
What the cgame is given while the player has the demo

Its snapshots come from the reader, up to the time of the frame being run: the
latest it is told of is the first after that time.
=================
*/
void CL_DemoCurrentSnapshot( int *snapshotNumber, int *serverTime ) {
	int pos;

	pos = CL_DemoIdxAfter( dp.frameTime );
	if ( pos >= demo.numIdx ) {
		pos = demo.numIdx - 1;
	}
	*snapshotNumber = demo.idxNum[pos];
	*serverTime = demo.idxTime[pos];
}


static void DP_ScanMark( int number, const clSnapshot_t *snap );

// any snapshot of the demo; qfalse if the message of that number has none
qboolean CL_DemoSnapshot( int sequence ) {
	qboolean found;

	if ( !demo.open ) {
		return qfalse;
	}
	found = CL_DemoSeek( sequence ) && cl.snap.messageNum - sequence >= 0;
	DP_ScanMark( sequence, found ? CL_DemoSnapAt( sequence ) : NULL );
	return found;
}


// a server command at hand; qfalse if the demo has it no more
qboolean CL_DemoServerCommand( int sequence ) {
	int i;

	if ( !demo.open ) {
		return qfalse;
	}
	if ( clc.serverCommandSequence - sequence >= MAX_RELIABLE_COMMANDS ) {
		// read past it (a state was put back): from the last key not past it
		for ( i = demo.numKeys - 1; i > 0 && demo.keys[i].commandSequence - sequence >= MAX_RELIABLE_COMMANDS; i-- ) {
		}
		CL_DemoRestoreKey( &demo.keys[i] );
	}
	while ( clc.serverCommandSequence - sequence < 0 ) {
		if ( !CL_DemoNext() ) {
			return qfalse;
		}
	}
	return clc.serverCommandSequence - sequence < MAX_RELIABLE_COMMANDS;
}


// what the cgame's calls may do now: DEMO_MUTE_
int CL_DemoMute( void ) {
	return dp.mute;
}


/*
=================
The marks of the bar: as the cgame's rules say, where a run starts, passes a checkpoint
and ends; from as much of the demo as is read in a moment when it is opened, and from
the rest as it is played (CL_DemoSnapshot)
=================
*/
static void DP_Mark( const clSnapshot_t *snap, const clSnapshot_t *old ) {
	int i;

	if ( dp.numMarks >= DP_MAX_MARKS || snap->ps.clientNum != old->ps.clientNum
		|| ( ( snap->snapFlags ^ old->snapFlags ) & SNAPFLAG_SERVERCOUNT )
		|| snap->ps.persistant[DP_PERS_TEAM] != old->ps.persistant[DP_PERS_TEAM]
		|| snap->ps.persistant[DP_PERS_SPAWN_COUNT] != old->ps.persistant[DP_PERS_SPAWN_COUNT] ) {
		return;
	}
	for ( i = 0; i < dp.numRules; i++ ) {
		if ( ( snap->ps.stats[ dp.rules[i].stat ] ^ old->ps.stats[ dp.rules[i].stat ] ) & dp.rules[i].mask ) {
			dp.marks[dp.numMarks].time = snap->serverTime;
			dp.marks[dp.numMarks].kind = dp.rules[i].kind;
			dp.numMarks++;
			return;
		}
	}
}


// the next snapshot looked at for a mark, if it is the one given
static void DP_ScanMark( int number, const clSnapshot_t *snap ) {
	if ( dp.mode != DP_PLAY || number != dp.scanned + 1 ) {
		return;
	}
	dp.scanned = number;
	if ( !snap ) {
		return;		// that number has none
	}
	if ( dp.haveScan ) {
		DP_Mark( snap, &dp.scan );
	}
	dp.scan = *snap;
	dp.haveScan = qtrue;
}


qboolean CL_DemoAddMarkRule( int version, int stat, int mask, int kind ) {
	int i;

	if ( version != DEMO_API_VERSION || stat < 0 || stat >= MAX_STATS || !mask
		|| kind < 0 || kind > DEMO_MARK_STOP ) {
		return qfalse;
	}
	for ( i = 0; i < dp.numRules; i++ ) {
		if ( dp.rules[i].stat == stat && dp.rules[i].mask == mask ) {
			dp.rules[i].kind = kind;
			return qtrue;
		}
	}
	if ( dp.numRules == DP_MAX_RULES ) {
		return qfalse;
	}
	dp.rules[ dp.numRules ].stat = stat;
	dp.rules[ dp.numRules ].mask = mask;
	dp.rules[ dp.numRules ].kind = kind;
	dp.numRules++;
	return qtrue;
}


/*
=================
What the cgame was given: the same numbers from two runs of a demo say that both showed
the same snapshots and commands
=================
*/
static int DP_Hash( int hash, const void *data, int bytes ) {
	const byte *p;
	unsigned int h;
	int i;

	p = (const byte *)data;
	h = (unsigned int)hash;
	for ( i = 0; i < bytes; i++ ) {
		h = h * 31 + p[i];
	}
	return (int)h;
}


static qboolean DP_Counting( void ) {
	return clc.demoplaying && ( df_demo_player->integer == 2 || df_demo_player->integer < 0 );
}


void CL_DemoSeen( const snapshot_t *snap ) {
	if ( !DP_Counting() ) {
		return;
	}
	dp.seen++;
	// not the ping: the engine makes it of the real clock
	dp.seenHash = DP_Hash( dp.seenHash, &snap->snapFlags, 4 );
	dp.seenHash = DP_Hash( dp.seenHash, &snap->serverTime, DP_HEAD_BYTES - 8 );
	dp.seenHash = DP_Hash( dp.seenHash, &snap->numServerCommands, 8 );
	dp.seenHash = DP_Hash( dp.seenHash, snap->entities, snap->numEntities * sizeof( entityState_t ) );
}


void CL_DemoSeenCommand( void ) {
	const char *arg;
	int i, argc;

	if ( !DP_Counting() ) {
		return;
	}
	dp.seenCommands++;
	argc = Cmd_Argc();
	for ( i = 0; i < argc; i++ ) {
		arg = Cmd_Argv( i );
		dp.seenCommandHash = DP_Hash( dp.seenCommandHash, arg, strlen( arg ) + 1 );
	}
}


/*
=================
The start and the end
=================
*/

// the engine has the demo again, behind its last snapshot
static void DP_Release( void ) {
	if ( dp.check ) {
		Com_Printf( "demo player: the engine has the demo again at %i (snapshot %i of %i to %i)\n",
			dp.ms, demo.idxNum[ CL_DemoIdxAfter( dp.ms ) > 0 ? CL_DemoIdxAfter( dp.ms ) - 1 : 0 ],
			dp.firstNum, demo.lastSequence );
	}
	CL_DemoClose( qtrue );
	dp.controls = qfalse;
	dp.mode = DP_RELEASED;
	dp.frac = 0;
}


// NULL, or why the player cannot have the demo
static const char *DP_EngineOpen( void ) {
	const clSnapshot_t *snap;
	const char *why;
	int start, n, pos;

	why = CL_DemoOpen();
	if ( why ) {
		return why;
	}
	// a restart of the cgame in the middle of the demo: to where the demo was shown
	if ( demo.restarted && dpResume.set ) {
		dp.resumeMs = dpResume.ms;
		dp.resumeSpeed = dpResume.speed;
	}
	dpResume.set = qfalse;
	dp.firstTime = demo.firstTime;
	dp.lastTime = demo.lastTime;
	pos = CL_DemoIdxAfter( dp.firstTime );
	dp.firstNum = demo.idxNum[ pos < demo.numIdx ? pos : demo.numIdx - 1 ];

	// the marks of the bar: from as much of the demo as is read in a moment, and from
	// the rest as it is played (CL_DemoSnapshot)
	start = Sys_Milliseconds();
	dp.scanned = demo.firstSequence - 1;
	for ( n = demo.firstSequence; n <= demo.lastSequence && Sys_Milliseconds() - start < 300; n++ ) {
		snap = CL_DemoSeek( n ) ? CL_DemoSnapAt( n ) : NULL;
		DP_ScanMark( n, snap );
	}
	if ( dp.check ) {
		Com_Printf( "demo player: the engine reads: snapshots %i to %i, %i ms, %i marks from %i snapshots in %i ms, "
			"%i keys of %i KB\n", dp.firstNum, demo.lastSequence, dp.lastTime - dp.firstTime, dp.numMarks,
			dp.scanned - demo.firstSequence + 1, Sys_Milliseconds() - start, demo.numKeys, demo.keyBytes / 1024 );
	}
	return NULL;
}


// The player is for this demo, as far as the cvars say. df_demo_player 1 (the default)
// is for DeFRaG and for a cgame that asked for the player's calls: another mod's demos
// play as they always did, and its keys are its own, unless someone sets 2 or 3.
static qboolean DP_Wanted( void ) {
	if ( !clc.demoplaying || df_demo_player->integer <= 0 || com_timedemo->integer ) {
		return qfalse;
	}
	return df_demo_player->integer > 1 || dp.asked || !Q_stricmp( FS_GetCurrentGameDir(), "defrag" );
}


// the player has not taken this demo yet, and may: the engine's clock waits for it
// (CL_SetCGameTime)
qboolean CL_DemoWaiting( void ) {
	return dp.mode == 0 && DP_Wanted();
}


// the cgame asked for one of the player's calls (CL_GetValue)
void CL_DemoAsked( void ) {
	dp.asked = qtrue;
}


static void DP_Start( void ) {
	const char *why;

	dp.mode = DP_OFF;
	if ( clc.demoplaying && df_demo_player->integer > 0 && com_timedemo->integer ) {
		Com_Printf( "demo player: off while timedemo is on\n" );
	}
	if ( !DP_Wanted() ) {	// (-1: off, but CL_DemoSeen counts)
		return;
	}
	if ( cls.state != CA_ACTIVE || dp.cgFrames < 1 ) {
		dp.mode = 0;	// still loading
		return;
	}
	dp.check = df_demo_player->integer == 2;
	dp.mode = DP_PLAY;		// (for the marks read when it is opened)
	why = DP_EngineOpen();
	if ( why ) {
		dp.mode = DP_OFF;
		Com_Printf( "demo player: not for this demo (%s): it plays as it always did\n", why );
		return;
	}
	dp.lastReal = Sys_Milliseconds();
}


void CL_DemoCGameInit( void ) {
	Com_Memset( &dp, 0, sizeof( dp ) );
	DP_BarPlace();
	dp.speed = 1;
}


/*
=================
CL_DemoCGameShutdown

The cgame goes while the player has the demo (vid_restart, snd_restart, or the demo's
end): the demo is put back to where the player took it, so that the next cgame begins
as that one did, and the player goes back to where it was.
=================
*/
void CL_DemoCGameShutdown( void ) {
	qboolean again;

	if ( dp.mode == DP_PLAY ) {
		if ( dp.check ) {
			Com_Printf( "demo player: ended at %i of %i ms, frame %i, %i states of %i KB besides the first\n",
				dp.ms - dp.firstTime, dp.lastTime - dp.firstTime, dp.frames, demo.states.num,
				demo.states.bytes / 1024 );
			Com_Printf( "demo player: %i of the cgame's %i KB are in the states\n",
				demo.states.kept / 256, demo.states.words / 256 );
		}
		if ( dp.started ) {
			// should this be a restart of the cgame and not the demo's end
			dpResume.set = qtrue;
			dpResume.ms = dp.seeking ? dp.seekTarget : dp.ms;
			dpResume.speed = dp.speed;
		}
	}
	if ( dp.check ) {
		Com_Printf( "demo player: backwards: %i frames, %i ms spent going back, %i ms in the slowest\n",
			dp.backFrames, dp.backCost, dp.backWorst );
	}
	if ( dp.seen && ( dp.check || df_demo_player->integer < 0 ) ) {
		Com_Printf( "demo player: the cgame was given %i snapshots (%i) and %i commands (%i)\n",
			dp.seen, dp.seenHash, dp.seenCommands, dp.seenCommandHash );
	}
	Com_Memset( &dp, 0, sizeof( dp ) );
	dp.speed = 1;

	if ( !demo.open ) {
		return;
	}
	// (without states of the cgame the player went ahead alone, and the engine's game
	// state is of where the demo is: it goes on from there)
	again = clc.demoplaying && clc.demofile != FS_INVALID_HANDLE && demo.haveStates;
	if ( again ) {
		CL_DemoRestoreKey( &demo.keys[0] );
		CL_DemoUseGameState( demo.states.baseInfo[0] );
		clc.lastExecutedServerCommand = demo.states.baseInfo[1];
	}
	CL_DemoClose( qfalse );
	demoRestarted = again;
}


/*
=================
Saved states and seeking

Everything the cgame knows is in its own memory, so a copy of that memory is the cgame as
it was. The engine keeps such copies, one every few seconds of the demo as it is played or
run through (DP_CheckState), and closer together just behind where a seek back goes, so
that playing backwards from there runs through little (cl_demostates.c keeps them small
and, when there are too many, thins them out away from where the demo is shown). To go
to a time, the engine puts the last one before it back and runs the cgame through the
snapshots from there to the time, at their own times, without it being heard or seen
(DP_CatchUp). That takes a moment at most in each frame (DP_SeekStep): a long way the
demo is shown going there, not heard, and the bar says how far it has got.

What a state does not hold is what the engine holds for the cgame: a file the cgame has
open across a seek. And what the cgame asked to keep (CL_DemoKeep), which stays as it is.
=================
*/

// how close together the states are made there: close just behind where a seek back goes,
// for playing backwards from there on. Played backwards, every frame is such a seek and
// makes only the one or two nearest behind it: the next frames need those, and all of two
// seconds made in one frame are a frame the eye sees. (Twice the spacing, not once: a state
// has to be that far from the one just passed too, which leaves a frame at slow speed no
// snapshot to make it at, and the frames after it run the same long way again.)
static int DP_Spacing( int time ) {
	int behind;

	behind = dp.quietSeek ? 2 * DEMO_FINE_MSEC : DEMO_STATE_MSEC;
	if ( dp.seeking && dp.fine && time <= dp.seekTarget && dp.seekTarget - time < behind ) {
		return DEMO_FINE_MSEC;
	}
	return DEMO_STATE_MSEC;
}


// is it time for one?
static void DP_CheckState( int time ) {
	int saved;

	saved = CL_DemoSaveState( time, DP_Spacing( time ), dp.seeking ? dp.seekTarget : dp.ms );
	if ( !dp.haveBase ) {
		dp.haveBase = saved > 0;	// the first
		dp.baseTime = time;
	}
}


// a frame of the cgame at that time, neither heard nor seen
static void DP_RunCatchUp( int time, qboolean restored ) {
	dp.mute = DEMO_MUTE_CATCHUP;
	dp.catchUp = restored ? 2 : 1;
	dp.frameTime = time;
	dp.frameFrac = 0;
	cl.serverTime = time;
	VM_Call( cgvm, 3, CG_DRAW_ACTIVE_FRAME, time, STEREO_CENTER, qtrue );
	dp.mute = DEMO_MUTE_NONE;
	dp.catchUp = 0;
	dp.cgTime = time;
}


// the snapshots up to the time, one by one at their own times, and nothing heard; until
// the deadline (by the real clock, 0: none) if there is more to do. qtrue: there
static qboolean DP_CatchUp( int target, int deadline ) {
	int pos;

	for ( pos = CL_DemoIdxAfter( dp.cgTime ); pos < demo.numIdx && demo.idxTime[pos] <= target; pos++ ) {
		DP_RunCatchUp( demo.idxTime[pos], dp.seekRestored );
		dp.seekRestored = qfalse;
		DP_CheckState( dp.cgTime );
		dp.seekCount++;
		if ( deadline && Sys_Milliseconds() - deadline >= 0
			&& pos + 1 < demo.numIdx && demo.idxTime[ pos + 1 ] <= target ) {
			return qfalse;
		}
	}
	return qtrue;
}


// to seekTo: back, or ahead past a state, from the state; else on from here
static void DP_SeekBegin( void ) {
	int target, restored, at;
	qboolean back;

	dp.seekPending = qfalse;
	target = dp.seekTo;
	if ( target > dp.lastTime - 1 ) {
		target = dp.lastTime - 1;
	}
	if ( target < dp.baseTime ) {
		target = dp.baseTime;
	}
	back = target < dp.cgTime;
	restored = CL_DemoRestoreState( target, dp.cgTime, &at );
	if ( restored < 0 ) {		// the engine has no states of this cgame: ahead alone
		if ( back ) {
			return;
		}
		restored = 0;
	}
	if ( !dp.seeking ) {
		dp.seekBegan = Sys_Milliseconds();
		dp.seekCount = 0;
	}
	if ( restored ) {
		dp.cgTime = at;
		dp.seekRestored = qtrue;
	}
	if ( !dp.quietSeek ) {
		S_ClearSoundBuffer();	// what was begun before is not heard there
	}
	dp.seeking = qtrue;
	dp.seekTarget = target;
	dp.seekFrom = dp.cgTime;
	dp.seekHow = restored;
	dp.fine = back;
}


// on the way, for so many milliseconds of the real clock (0: all the way); while it is not
// there, the demo is shown where it has got to
static void DP_SeekStep( int budget ) {
	if ( !DP_CatchUp( dp.seekTarget, budget ? Sys_Milliseconds() + budget : 0 ) ) {
		dp.ms = dp.cgTime;
		dp.frac = 0;
		DP_ShowBar();
		return;
	}
	dp.seeking = qfalse;
	dp.fine = qfalse;
	dp.ms = dp.seekTarget;
	dp.frac = 0;
	dp.jumped = qtrue;
	S_ClearLoopingSounds( qtrue );
	if ( dp.check && !dp.quietSeek ) {
		Com_Printf( "demo player: to %i ms: %s, %i snapshots, %i ms\n", dp.seekTarget - dp.firstTime,
			!dp.seekHow ? "on from here" : dp.seekHow == 1 ? "from the first state" : va( "from state %i", dp.seekHow - 2 ),
			dp.seekCount, Sys_Milliseconds() - dp.seekBegan );
	}
}


// where the demo is, or is going
static int DP_Where( void ) {
	return dp.seekPending ? dp.seekTo : dp.seeking ? dp.seekTarget : dp.ms;
}


/*
=================
The controls: commands to bind, and a mode (df_demo_controls, on when a demo begins) in
which the keys and the mouse are the player's and a bar shows where the demo is. Escape
leaves the mode, and a click of the mouse brings it back. The bar goes when nothing is
done for a while; the keys stay the player's. A key that is not one of the player's runs
its bind.
=================
*/

#define DP_BAR_X		48
#define DP_BAR_W		544
#define DP_BAR_H		6
#define DP_BAR_SHOWN	6000	// milliseconds after the last thing done

static const float dp_speeds[] = { 0.05f, 0.1f, 0.25f, 0.5f, 1, 2, 4, 8, 16 };

// the cgame has the keys (its HUD editor): the player stands aside
static qboolean DP_CgameKeys( void ) {
	return ( Key_GetCatcher() & KEYCATCH_CGAME ) != 0;
}


static void DP_BarPlace( void ) {
	if ( !df_demo_bar_y ) {
		return;
	}
	dp.barY = df_demo_bar_y->integer;
	if ( dp.barY < 24 ) {
		dp.barY = 24;
	} else if ( dp.barY > SCREEN_HEIGHT - 22 ) {
		dp.barY = SCREEN_HEIGHT - 22;
	}
}


static void DP_ShowBar( void ) {
	dp.barUntil = Sys_Milliseconds() + DP_BAR_SHOWN;
}


static void DP_SeekMs( int time ) {
	dp.seekTo = time;
	dp.seekPending = qtrue;
	dp.interactive = qtrue;
	DP_ShowBar();
}


static void DP_SeekBy( int ms ) {
	DP_SeekMs( DP_Where() + ms );
}


// a time as df_demo_seek takes it, in ms: seconds, m:ss or h:mm:ss (the seconds may have a
// fraction), or a percent of the demo; qfalse if it is none of those
static qboolean DP_ParseTime( const char *s, int *ms ) {
	double parts[3], v;
	char *end;
	int n, i, len;

	len = (int)strlen( s );
	if ( !len || !( ( s[0] >= '0' && s[0] <= '9' ) || s[0] == '.' ) ) {
		return qfalse;
	}
	if ( s[ len - 1 ] == '%' ) {
		v = strtod( s, &end );
		if ( end != s + len - 1 ) {
			return qfalse;
		}
		*ms = (int)floor( v / 100.0 * ( dp.lastTime - dp.firstTime ) + 0.5 );
		return qtrue;
	}
	for ( n = 0; ; ) {
		if ( n == 3 || !( ( *s >= '0' && *s <= '9' ) || *s == '.' ) ) {
			return qfalse;
		}
		v = strtod( s, &end );
		if ( end == s ) {
			return qfalse;
		}
		parts[n++] = v;
		s = end;
		if ( *s == ':' ) {
			if ( v != floor( v ) ) {
				return qfalse;		// a fraction only of the seconds
			}
			s++;
			continue;
		}
		if ( *s ) {
			return qfalse;
		}
		break;
	}
	v = 0;
	for ( i = 0; i < n; i++ ) {
		if ( i > 0 && parts[i] >= 60 ) {
			return qfalse;
		}
		v = v * 60 + parts[i];
	}
	*ms = (int)floor( v * 1000 + 0.5 );
	return qtrue;
}


// [+|-]time: from the start, or on, or back; qfalse if it is no time
static qboolean DP_SeekTo( const char *arg ) {
	int ms, sign;

	sign = arg[0] == '+' ? 1 : arg[0] == '-' ? -1 : 0;
	if ( !DP_ParseTime( sign ? arg + 1 : arg, &ms ) ) {
		return qfalse;
	}
	if ( sign ) {
		DP_SeekBy( sign * ms );
	} else {
		DP_SeekMs( dp.firstTime + ms );
	}
	return qtrue;
}


// under 0: backwards
static void DP_SetSpeed( float speed ) {
	dp.speed = speed;
	DP_ShowBar();
}


static void DP_Pause( void ) {
	if ( dp.speed != 0 ) {
		dp.speedBefore = dp.speed;
		DP_SetSpeed( 0 );
	} else {
		DP_SetSpeed( dp.speedBefore != 0 ? dp.speedBefore : 1 );
	}
	dp.interactive = qtrue;
}


static void DP_Reverse( void ) {
	if ( dp.speed != 0 ) {
		DP_SetSpeed( -dp.speed );
	} else {
		dp.speedBefore = dp.speedBefore != 0 ? -dp.speedBefore : -1;
		DP_ShowBar();
	}
	dp.interactive = qtrue;
}


// the next speed of the list, up or down
static void DP_SpeedStep( int dir ) {
	float now, sign;
	int i;

	now = dp.speed != 0 ? dp.speed : dp.speedBefore != 0 ? dp.speedBefore : 1;
	sign = now < 0 ? -1 : 1;
	now *= sign;
	if ( dir > 0 ) {
		for ( i = 0; i < DP_COUNT( dp_speeds ) - 1 && dp_speeds[i] <= now * 1.01f; i++ ) {
		}
	} else {
		for ( i = DP_COUNT( dp_speeds ) - 1; i > 0 && dp_speeds[i] >= now * 0.99f; i-- ) {
		}
	}
	if ( dp.speed != 0 ) {
		DP_SetSpeed( sign * dp_speeds[i] );
	} else {
		dp.speedBefore = sign * dp_speeds[i];	// still paused
		DP_ShowBar();
	}
}


// one snapshot on or back, and the demo stands
static void DP_Step( int dir ) {
	int n, time, snapAt, where;

	if ( !demo.numIdx ) {
		return;
	}
	if ( dp.speed != 0 ) {
		DP_Pause();
	}
	where = DP_Where();
	time = where;
	n = CL_DemoIdxAfter( where );		// the cgame's next snapshot
	snapAt = n - 1;						// and the one it shows
	if ( dir > 0 ) {
		if ( n < demo.numIdx ) {
			time = demo.idxTime[n];
		}
	} else if ( snapAt >= 0 && ( where > demo.idxTime[snapAt] || ( where == dp.ms && dp.frac > 0 ) ) ) {
		time = demo.idxTime[snapAt];
	} else {
		for ( n = snapAt - 1; n >= 0; n-- ) {
			if ( demo.idxTime[n] < where ) {
				time = demo.idxTime[n];
				break;
			}
		}
	}
	DP_SeekMs( time );
}


// to the next start, checkpoint or end of a run, or the one before
static void DP_JumpMark( int dir ) {
	int i, time, where;

	where = DP_Where();
	time = dir > 0 ? where : dp.baseTime;
	if ( dir > 0 ) {
		for ( i = 0; i < dp.numMarks; i++ ) {
			if ( dp.marks[i].time > where ) {
				time = dp.marks[i].time;
				break;
			}
		}
	} else {
		// the one a moment ago is the one this was pressed for: on to the one before
		for ( i = dp.numMarks - 1; i >= 0; i-- ) {
			if ( dp.marks[i].time < where - (int)( 500 * fabs( dp.speed ) ) ) {
				time = dp.marks[i].time;
				break;
			}
		}
	}
	DP_SeekMs( time );
}


static void DP_Controls( qboolean on ) {
	if ( on && !dp.cursor ) {
		dp.cursor = re.RegisterShaderNoMip( "df_gfx/menu/cursor_front" );
		dp.cursorBack = re.RegisterShaderNoMip( "df_gfx/menu/cursor_back" );
		dp.cursorX = SCREEN_WIDTH / 2;
		dp.cursorY = dp.barY - 30;
	}
	dp.controls = on;
	dp.dragging = qfalse;
	Com_Memset( dp.keyDown, 0, sizeof( dp.keyDown ) );
	if ( on ) {
		DP_ShowBar();
	}
}


static qboolean DP_Ready( void ) {
	if ( dp.mode == DP_PLAY && dp.haveBase ) {
		return qtrue;
	}
	Com_Printf( "%s: only in a demo the demo player plays (df_demo_player)\n", Cmd_Argv( 0 ) );
	return qfalse;
}


static void DP_TimeText( char *text, int size, int ms, qboolean parts );

// df_demo_seek <time from the start> | +<time on> | -<time back>
static void DP_Seek_f( void ) {
	char now[32], end[32];

	if ( !DP_Ready() ) {
		return;
	}
	if ( !Cmd_Argv( 1 )[0] || !DP_SeekTo( Cmd_Argv( 1 ) ) ) {
		DP_TimeText( now, sizeof( now ), DP_Where() - dp.firstTime, qtrue );
		DP_TimeText( end, sizeof( end ), dp.lastTime - dp.firstTime, qtrue );
		Com_Printf( "df_demo_seek <time> | +<time> | -<time>, a time being seconds, m:ss or h:mm:ss "
			"(the seconds may have a fraction) or a percent of the demo (50%%): at %s of %s\n", now, end );
	}
}


static void DP_Pause_f( void ) {
	if ( DP_Ready() ) {
		DP_Pause();
	}
}


// df_demo_speed <speed> | up | down
static void DP_Speed_f( void ) {
	const char *arg;

	if ( !DP_Ready() ) {
		return;
	}
	arg = Cmd_Argv( 1 );
	if ( !Q_stricmp( arg, "up" ) ) {
		DP_SpeedStep( 1 );
	} else if ( !Q_stricmp( arg, "down" ) ) {
		DP_SpeedStep( -1 );
	} else if ( arg[0] ) {
		DP_SetSpeed( atof( arg ) );
	} else {
		Com_Printf( "df_demo_speed <speed> | up | down: at %.3f\n", dp.speed );
	}
}


// df_demo_step [-1]: a snapshot on, or back
static void DP_Step_f( void ) {
	if ( DP_Ready() ) {
		DP_Step( atoi( Cmd_Argv( 1 ) ) < 0 ? -1 : 1 );
	}
}


// df_demo_mark next | prev
static void DP_Mark_f( void ) {
	if ( DP_Ready() ) {
		DP_JumpMark( Q_stricmp( Cmd_Argv( 1 ), "prev" ) ? 1 : -1 );
	}
}


static void DP_Controls_f( void ) {
	if ( DP_Ready() ) {
		DP_Controls( !dp.controls );
	}
}


static void DP_ScrubDown_f( void ) {
	if ( DP_Ready() ) {
		DP_Scrub( qtrue );
	}
}


static void DP_ScrubUp_f( void ) {
	DP_Scrub( qfalse );
}


static float DP_BarAt( int time ) {
	int end;

	end = dp.lastTime;
	if ( end <= dp.firstTime || time <= dp.firstTime ) {
		return DP_BAR_X;
	}
	if ( time >= end ) {
		return DP_BAR_X + DP_BAR_W;
	}
	return DP_BAR_X + (float)( time - dp.firstTime ) / ( end - dp.firstTime ) * DP_BAR_W;
}


// the time the cursor is at
static int DP_BarTime( void ) {
	float f;

	f = ( dp.cursorX - DP_BAR_X ) / DP_BAR_W;
	if ( f < 0 ) {
		f = 0;
	} else if ( f > 1 ) {
		f = 1;
	}
	return dp.firstTime + (int)( f * ( dp.lastTime - dp.firstTime ) );
}


static qboolean DP_OverBar( void ) {
	return dp.cursorY >= dp.barY - 8 && dp.cursorY <= dp.barY + DP_BAR_H + 8;
}


// +df_demo_scrub: while it is held the demo stands and goes where the mouse is moved
static void DP_Scrub( qboolean on ) {
	if ( on == dp.scrub ) {
		return;
	}
	dp.scrub = on;
	if ( on ) {
		dp.scrubSpeed = dp.speed != 0 ? dp.speed : dp.speedBefore;
		dp.speed = 0;
		dp.interactive = qtrue;
		dp.scrubCatch = !dp.controls;	// the keys and the mouse are taken for it
	} else {
		if ( dp.speed == 0 ) {
			dp.speed = dp.scrubSpeed;
		}
		dp.scrubCatch = qfalse;
	}
	DP_ShowBar();
}


// the keys and the mouse go to the player
qboolean CL_DemoCatching( void ) {
	return dp.mode == DP_PLAY && ( dp.controls || ( dp.scrub && dp.scrubCatch ) );
}


static qboolean DP_KeyEvent( int key, qboolean down ) {
	int big;
	qboolean held;

	if ( dp.mode != DP_PLAY || DP_CgameKeys() ) {
		return qfalse;
	}
	if ( dp.scrub && ( key == K_LEFTARROW || key == K_RIGHTARROW ) ) {
		if ( down ) {
			DP_Step( key == K_LEFTARROW ? -1 : 1 );
		}
		return qtrue;
	}
	if ( key == K_MOUSE2 && ( dp.controls || dp.scrub ) ) {
		DP_Scrub( down );
		return qtrue;
	}
	if ( !dp.controls ) {
		dp.keyLeft = dp.scrubCatch;		// the keys are here for the mouse alone
		return dp.scrubCatch;
	}
	if ( key == K_MOUSE1 ) {
		dp.dragging = down && DP_OverBar();
		if ( dp.dragging ) {
			DP_SeekMs( DP_BarTime() );
		}
		return qtrue;
	}
	held = qfalse;
	if ( key >= 0 && key < DP_MAX_KEYS ) {
		held = down && dp.keyDown[key];
		dp.keyDown[key] = down;
	}
	if ( !down ) {
		return qtrue;
	}
	// a key held down comes again and again: that seeks and steps on, and no more
	if ( held && key != K_LEFTARROW && key != K_RIGHTARROW && key != 'a' && key != 'd' && key != ',' && key != '.' ) {
		return qtrue;
	}
	big = Key_IsDown( K_SHIFT ) ? 30000 : Key_IsDown( K_CTRL ) ? 1000 : 5000;
	switch ( key ) {
	case K_SPACE:
		DP_Pause();
		break;
	case K_LEFTARROW:
	case 'a':
		DP_SeekBy( -big );
		break;
	case K_RIGHTARROW:
	case 'd':
		DP_SeekBy( big );
		break;
	case K_MWHEELDOWN:
		DP_SeekBy( -1000 );
		break;
	case K_MWHEELUP:
		DP_SeekBy( 1000 );
		break;
	case K_UPARROW:
	case 'w':
		DP_SpeedStep( 1 );
		break;
	case K_DOWNARROW:
	case 's':
		DP_SpeedStep( -1 );
		break;
	case K_BACKSPACE:
		DP_SetSpeed( 1 );
		break;
	case 'r':
		DP_Reverse();
		break;
	case ',':
		DP_Step( -1 );
		break;
	case '.':
		DP_Step( 1 );
		break;
	case K_HOME:
		DP_SeekMs( dp.baseTime );
		break;
	case K_END:
		DP_SeekMs( dp.lastTime );
		break;
	default:
		dp.keyLeft = qtrue;
		break;
	}
	return qtrue;
}


// a key pressed while the player has the keys; qtrue: its bind is not run
qboolean CL_DemoKeyDown( int key ) {
	qboolean taken;

	dp.keyLeft = qfalse;
	taken = DP_KeyEvent( key, qtrue );
	return taken && !dp.keyLeft;
}


void CL_DemoKeyUp( int key ) {
	DP_KeyEvent( key, qfalse );
	dp.keyLeft = qfalse;
}


// the system's cursor in place of the player's own (cl_cursor.c), while the controls
// are shown; hidden while the right button scrubs (that takes the moves themselves)
int CL_DemoPointer( void ) {
	if ( dp.mode != DP_PLAY || !dp.controls || DP_CgameKeys() ) {
		return CURSOR_NONE;
	}
	return dp.scrub ? CURSOR_HIDDEN : CURSOR_SHOWN;
}


// the system's cursor to where the player's is
static void DP_PointerPut( void ) {
	CL_CursorWarp( dp.cursorX * cls.glconfig.vidWidth / 640.0f + 0.5f, dp.cursorY * cls.glconfig.vidHeight / 480.0f + 0.5f );
}


// qtrue while the system's cursor is the player's: then the cursor is where it is. On
// the first frame it shows, it is put where the player's cursor was
static qboolean DP_Pointer( void ) {
	const float xScale = cls.glconfig.vidWidth / 640.0f;
	const float yScale = cls.glconfig.vidHeight / 480.0f;
	int xy[2];

	// (over the console too: the cursor stays the system's there)
	if ( ( Key_GetCatcher() & ( KEYCATCH_UI | KEYCATCH_CGAME ) ) || CL_DemoPointer() != CURSOR_SHOWN || !CL_CursorPos( xy ) ) {
		dp.pointer = qfalse;
		return qfalse;
	}
	if ( !dp.pointer ) {
		dp.pointer = qtrue;
		DP_PointerPut();
		return qtrue;
	}
	dp.cursorX = xy[0] / xScale;
	dp.cursorY = xy[1] / yScale;
	return qtrue;
}


// qtrue: the player had the mouse
qboolean CL_DemoMouseEvent( int dx, int dy ) {
	const float xScale = cls.glconfig.vidWidth / 640.0f;
	const float yScale = cls.glconfig.vidHeight / 480.0f;
	int whole;

	if ( dp.mode != DP_PLAY || DP_CgameKeys() ) {
		return qfalse;
	}
	if ( dp.scrub ) {
		// df_demo_scrub_ms of the demo for one count of the mouse (under 0: the other way)
		dp.scrubFrac += dx * df_demo_scrub_ms->value;
		whole = (int)dp.scrubFrac;
		dp.scrubFrac -= whole;
		if ( whole ) {
			DP_SeekBy( whole );
		}
		return qtrue;
	}
	if ( !dp.controls ) {
		return qfalse;
	}
	if ( !DP_Pointer() ) {
		dp.cursorX += dx / xScale;
		dp.cursorY += dy / yScale;
	}
	if ( dp.cursorX < 0 ) {
		dp.cursorX = 0;
	} else if ( dp.cursorX > SCREEN_WIDTH ) {
		dp.cursorX = SCREEN_WIDTH;
	}
	if ( dp.cursorY < 0 ) {
		dp.cursorY = 0;
	} else if ( dp.cursorY > SCREEN_HEIGHT ) {
		dp.cursorY = SCREEN_HEIGHT;
	}
	if ( dp.dragging ) {
		DP_SeekMs( DP_BarTime() );
	}
	DP_ShowBar();
	return qtrue;
}


// the keys are taken away from the player (Escape)
void CL_DemoEventHandling( void ) {
	if ( dp.scrub ) {
		dp.scrubCatch = qfalse;
		DP_Scrub( qfalse );
	}
	dp.controls = qfalse;
	dp.pointer = qfalse;
	dp.dragging = qfalse;
	dp.barUntil = 0;
	Com_Memset( dp.keyDown, 0, sizeof( dp.keyDown ) );
}


// Escape: qtrue if it was the player's
qboolean CL_DemoEscape( void ) {
	if ( !CL_DemoCatching() ) {
		return qfalse;
	}
	CL_DemoEventHandling();
	return qtrue;
}


// Without the keys the player is told of none, but it can ask: a click of the mouse
// brings the controls back (and, the engine having had it first, runs its bind once)
static void DP_Click( void ) {
	qboolean down;

	if ( dp.controls || dp.scrub ) {
		if ( Key_GetCatcher() & KEYCATCH_UI ) {
			CL_DemoEventHandling();		// taken away without a word
		} else if ( DP_CgameKeys() ) {
			dp.controls = qfalse;		// the keys are the cgame's now
		}
		return;
	}
	down = Key_IsDown( K_MOUSE1 );
	if ( down && !dp.mouseWas && !Key_GetCatcher() ) {
		DP_Controls( qtrue );
	}
	dp.mouseWas = down;
}


/*
=================
The bar, after everything else of the frame is drawn, as the cgame draws (640x480)
=================
*/
static void DP_DrawChar( int x, int y, int width, int height, int ch ) {
	float ax, ay, aw, ah, frow, fcol, size;

	ch &= 255;
	if ( ch == ' ' ) {
		return;
	}
	ax = x;
	ay = y;
	aw = width;
	ah = height;
	SCR_AdjustFrom640( &ax, &ay, &aw, &ah );
	frow = ( ch >> 4 ) * 0.0625f;
	fcol = ( ch & 15 ) * 0.0625f;
	size = 0.0625f;
	re.DrawStretchPic( ax, ay, aw, ah, fcol, frow, fcol + size, frow + size, cls.charSetShader );
}


// with a drop shadow, colours of the string kept
static void DP_DrawString( int x, int y, const char *string, const float *setColor, int charWidth, int charHeight ) {
	vec4_t		color;
	const char	*s;
	int			xx;

	color[0] = color[1] = color[2] = 0;
	color[3] = setColor[3];
	re.SetColor( color );
	for ( s = string, xx = x; *s; ) {
		if ( Q_IsColorString( s ) ) {
			s += 2;
			continue;
		}
		DP_DrawChar( xx + 2, y + 2, charWidth, charHeight, *s );
		xx += charWidth;
		s++;
	}
	re.SetColor( setColor );
	for ( s = string, xx = x; *s; ) {
		if ( Q_IsColorString( s ) ) {
			Com_Memcpy( color, g_color_table[ ColorIndex( *( s + 1 ) ) ], sizeof( color ) );
			color[3] = setColor[3];
			re.SetColor( color );
			s += 2;
			continue;
		}
		DP_DrawChar( xx, y, charWidth, charHeight, *s );
		xx += charWidth;
		s++;
	}
	re.SetColor( NULL );
}


static void DP_TimeText( char *text, int size, int ms, qboolean parts ) {
	if ( ms < 0 ) {
		ms = 0;
	}
	if ( parts ) {
		Com_sprintf( text, size, "%i:%02i.%03i", ms / 60000, ms / 1000 % 60, ms % 1000 );
	} else {
		Com_sprintf( text, size, "%i:%02i", ms / 60000, ms / 1000 % 60 );
	}
}


// turning, while the demo is on its way to where it was sent
static void DP_DrawSpinner( float x, float y ) {
	vec4_t	color;
	float	a;
	int		i, phase;

	phase = ( Sys_Milliseconds() / 80 ) & 7;
	color[0] = color[1] = color[2] = 1;
	for ( i = 0; i < 8; i++ ) {
		a = i * ( M_PI / 4 );
		color[3] = 1.0f - ( ( phase - i ) & 7 ) * 0.11f;
		SCR_FillRect( x + cos( a ) * 4 - 1, y + sin( a ) * 4 - 1, 2, 2, color );
	}
}


void CL_DemoDraw( void ) {
	static const vec4_t back = { 0, 0, 0, 0.55f };
	static const vec4_t rail = { 0.3f, 0.3f, 0.3f, 0.8f };
	static const vec4_t read = { 0.55f, 0.55f, 0.55f, 0.8f };
	static const vec4_t played = { 1, 0.6f, 0.1f, 1 };
	static const vec4_t markColors[3] = { { 0.2f, 1, 0.2f, 1 }, { 1, 1, 0.2f, 1 }, { 1, 0.25f, 0.25f, 1 } };
	char now[32], end[32], text[64];
	float x, f;
	int i;
	qboolean pointer;

	if ( dp.mode != DP_PLAY || !dp.haveBase ) {
		return;
	}
	if ( dp.planPic ) {
		SCR_DrawPic( 0, 200, 160, 120, dp.planPic );
	}
	DP_Click();
	DP_BarPlace();
	if ( Sys_Milliseconds() > dp.barUntil && !dp.dragging && !dp.seeking && dp.ms < dp.lastTime - 1 ) {
		return;
	}
	// a plane behind it all, the line of keys too when that is shown: the HUD may be there
	i = dp.controls && !DP_CgameKeys() ? 26 : 9;
	SCR_FillRect( DP_BAR_X - 10, dp.barY - i, DP_BAR_W + 20, i + 25, back );
	SCR_FillRect( DP_BAR_X, dp.barY, DP_BAR_W, DP_BAR_H, rail );
	SCR_FillRect( DP_BAR_X, dp.barY, DP_BarAt( dp.lastTime ) - DP_BAR_X, DP_BAR_H, read );
	x = DP_BarAt( dp.ms );
	SCR_FillRect( DP_BAR_X, dp.barY, x - DP_BAR_X, DP_BAR_H, played );
	for ( i = 0; i < dp.numMarks; i++ ) {
		SCR_FillRect( DP_BarAt( dp.marks[i].time ) - 0.5f, dp.barY - 3, 1, DP_BAR_H + 6, markColors[ dp.marks[i].kind ] );
	}
	SCR_FillRect( x - 1, dp.barY - 4, 2, DP_BAR_H + 8, colorWhite );
	if ( dp.seeking ) {
		SCR_FillRect( DP_BarAt( dp.seekTarget ) - 1, dp.barY - 4, 2, DP_BAR_H + 8, colorYellow );	// where it goes
	}

	DP_TimeText( now, sizeof( now ), dp.ms - dp.firstTime, qtrue );
	DP_TimeText( end, sizeof( end ), dp.lastTime - dp.firstTime, qfalse );
	Com_sprintf( text, sizeof( text ), "%s / %s", now, end );
	DP_DrawString( DP_BAR_X, dp.barY + 12, text, colorWhite, 8, 8 );
	if ( dp.seeking ) {
		f = dp.seekTarget > dp.seekFrom ? (float)( dp.ms - dp.seekFrom ) / ( dp.seekTarget - dp.seekFrom ) : 0;
		Com_sprintf( text, sizeof( text ), "seeking %i%%", (int)( ( f < 0 ? 0 : f > 1 ? 1 : f ) * 100 ) );
		DP_DrawSpinner( DP_BAR_X + DP_BAR_W - 8 * (int)strlen( text ) - 9, dp.barY + 16 );
	} else if ( dp.speed != 0 ) {
		Com_sprintf( text, sizeof( text ), "%sx%.2f", dp.speed < 0 ? "back " : "", fabs( dp.speed ) );
	} else {
		Com_sprintf( text, sizeof( text ), "paused (%sx%.2f)", dp.speedBefore < 0 ? "back " : "",
			dp.speedBefore != 0 ? fabs( dp.speedBefore ) : 1.0 );
	}
	DP_DrawString( DP_BAR_X + DP_BAR_W - 8 * (int)strlen( text ), dp.barY + 12, text, colorWhite, 8, 8 );

	if ( !dp.controls || DP_CgameKeys() ) {
		return;
	}
	DP_DrawString( 77, dp.barY - 21,
		"SPACE pause  R reverse  A D 5 s (SHIFT 30, CTRL 1)  W S speed  , . step  ESC hide",
		colorWhite, 6, 8 );
	if ( Key_GetCatcher() & KEYCATCH_UI ) {
		return;
	}
	pointer = DP_Pointer();
	if ( DP_OverBar() ) {
		DP_TimeText( text, sizeof( text ), DP_BarTime() - dp.firstTime, qtrue );
		x = dp.cursorX - 4 * strlen( text );
		DP_DrawString( x < 0 ? 0 : (int)x, dp.barY - 11, text, colorYellow, 8, 8 );
	}
	if ( pointer || dp.scrub ) {
		return;
	}
	// the system's comes a frame after it is wanted, and to there: none is drawn until then
	DP_PointerPut();
	i = dp.ownFrame;
	dp.ownFrame = cls.framecount;
	if ( i < cls.framecount - 1 ) {
		return;
	}
	re.SetColor( NULL );
	SCR_DrawPic( dp.cursorX - 12, dp.cursorY - 16, 24, 32, dp.cursorBack );
	SCR_DrawPic( dp.cursorX - 12, dp.cursorY - 16, 24, 32, dp.cursor );
}


/*
=================
For tests (df_demo_player 2): dp_plan "ms what ms what ..." does, once the demo is that
many milliseconds in, one thing a frame: a number sets the timescale as a user would (0
lasts two seconds), "seek:" and what df_demo_seek takes seeks, "shot" takes a screenshot,
"probe" prints where the demo is read, "pic:" and a shader's name draws it flat on the
left from then on
=================
*/
static void DP_Probe( void ) {
	int pos;

	pos = CL_DemoIdxAfter( dp.ms );
	Com_Printf( "demo player: probe at %i ms: snapshot %i of time %i, next %i, command %i, strings %i\n",
		dp.ms - dp.firstTime, pos > 0 ? demo.idxNum[ pos - 1 ] : 0, pos > 0 ? demo.idxTime[ pos - 1 ] : 0,
		pos < demo.numIdx ? demo.idxTime[pos] : 0, clc.lastExecutedServerCommand,
		DP_Hash( 0, &cl.gameState, sizeof( cl.gameState ) ) );
}


static void DP_Plan( void ) {
	char plan[512];
	const char *p, *token;
	int i, at;

	Cvar_VariableStringBuffer( "dp_plan", plan, sizeof( plan ) );
	p = plan;
	for ( i = 0; ; i++ ) {
		token = COM_Parse( &p );
		if ( !token[0] ) {
			return;
		}
		at = atoi( token );
		token = COM_Parse( &p );
		if ( i == dp.planStep ) {
			break;
		}
	}
	// (under 0: once the demo is back at that many milliseconds)
	if ( dp.planPausedAt ? Sys_Milliseconds() - dp.planPausedAt < 2000
		: at < 0 ? dp.ms - dp.firstTime > -at : dp.ms - dp.firstTime < at ) {
		return;
	}
	dp.planStep++;
	dp.planPausedAt = 0;
	if ( !strcmp( token, "shot" ) ) {
		Cbuf_AddText( "screenshotJPEG\n" );
	} else if ( !strcmp( token, "end" ) ) {
		dp.interactive = qfalse;
	} else if ( !strcmp( token, "probe" ) ) {
		DP_Probe();
	} else if ( !Q_strncmp( token, "speed:", 6 ) ) {
		DP_SetSpeed( atof( token + 6 ) );
	} else if ( !Q_strncmp( token, "key:", 4 ) ) {
		DP_KeyEvent( atoi( token + 4 ), qtrue );
		DP_KeyEvent( atoi( token + 4 ), qfalse );
	} else if ( !Q_strncmp( token, "cmd:", 4 ) ) {	// once: not again after the restart it may be
		if ( !dp.resumed ) {
			Cbuf_AddText( va( "%s\n", token + 4 ) );
		}
	} else if ( !Q_strncmp( token, "click:", 6 ) ) {	// at so many thousandths of the bar
		dp.cursorX = DP_BAR_X + atoi( token + 6 ) * 0.001f * DP_BAR_W;
		dp.cursorY = dp.barY;
		DP_KeyEvent( K_MOUSE1, qtrue );
		DP_KeyEvent( K_MOUSE1, qfalse );
	} else if ( !Q_strncmp( token, "scrub:", 6 ) ) {	// held and the mouse moved so far, let go
		DP_Scrub( qtrue );
		CL_DemoMouseEvent( atoi( token + 6 ), 0 );
		DP_Scrub( qfalse );
	} else if ( !Q_strncmp( token, "pic:", 4 ) ) {
		dp.planPic = re.RegisterShaderNoMip( token + 4 );
	} else if ( !Q_strncmp( token, "seek:", 5 ) ) {
		DP_SeekTo( token + 5 );
	} else {
		Com_Printf( "demo player: at %i ms the timescale is set to %s\n", dp.ms - dp.firstTime, token );
		Cvar_Set( "timescale", token );
		if ( atof( token ) == 0 ) {
			dp.planPausedAt = Sys_Milliseconds();
		}
	}
}


/*
=================
The time
=================
*/

// backwards there is no way but from a saved state on, every frame
static void DP_Back( int ms ) {
	float frac;
	int start;

	frac = dp.frac;
	dp.seekTo = dp.ms - ms;
	dp.quietSeek = qtrue;
	start = Sys_Milliseconds();
	DP_SeekBegin();
	if ( dp.seeking ) {
		DP_SeekStep( 0 );
	}
	start = Sys_Milliseconds() - start;
	dp.backCost += start;
	if ( start > dp.backWorst ) {
		dp.backWorst = start;
	}
	dp.backFrames++;
	dp.quietSeek = qfalse;
	dp.frac = frac;
	if ( dp.ms <= dp.baseTime ) {
		dp.speedBefore = -dp.speed;		// at the beginning: it stands, and goes on forwards
		dp.speed = 0;
		dp.frac = 0;
		DP_ShowBar();
	}
}


static void DP_RunFrame( void ) {
	int now, whole;
	float step;
	qboolean begun;

	if ( !dp.mode ) {
		DP_Start();
	}
	if ( dp.mode != DP_PLAY ) {
		return;
	}

	dp.scale = Cvar_VariableValue( "timescale" );
	if ( dp.scale < 0 ) {
		dp.scale = 0;
	}
	now = Sys_Milliseconds();
	if ( !dp.started ) {
		dp.started = qtrue;
		dp.ms = cl.serverTime > dp.firstTime ? cl.serverTime : dp.firstTime;
		dp.lastReal = now;
		DP_CheckState( dp.ms );
		if ( !dp.haveBase ) {
			Com_Printf( "demo player: the engine keeps no states of this cgame: no seeking\n" );
		}
		if ( dp.haveBase ) {
			DP_Controls( qtrue );
		}
	}
	if ( dp.resumeMs ) {
		if ( !dp.haveBase ) {
			dp.resumeMs = 0;
		} else {
			dp.seekTo = dp.resumeMs;
			dp.seekPending = qtrue;
			dp.speed = dp.resumeSpeed;
			dp.resumeMs = 0;
			dp.resumed = qtrue;
		}
	}
	if ( dp.check ) {
		DP_Plan();
		if ( dp.frames % 500 == 0 ) {
			Com_Printf( "demo player: frame %i, %i ms in, speed %f, timescale %s\n",
				dp.frames, dp.ms - dp.firstTime, dp.speed, Cvar_VariableString( "timescale" ) );
		}
	}
	// the cgame is now as the frame before left it, at dp.ms
	begun = qfalse;
	if ( dp.seekPending && dp.haveBase ) {
		DP_SeekBegin();
		begun = qtrue;
	}
	if ( dp.seeking ) {
		DP_SeekStep( begun ? DP_SEEK_FIRST : DP_SEEK_STEP );
		now = Sys_Milliseconds();
		dp.lastReal = now;
		if ( dp.seeking ) {
			return;		// the clock stands while the demo is shown on its way
		}
	} else {
		DP_CheckState( dp.ms );
	}
	step = now - dp.lastReal;
	dp.lastReal = now;
	if ( step < 0 ) {
		step = 0;
	} else if ( step > 250 ) {
		step = 250;
	}
	// a video being recorded has its own time: so long is the frame to it, the
	// timescale counted in
	if ( CL_VideoRecording() ) {
		step = cls.frametime;
	} else {
		step *= dp.scale;
	}
	dp.frac += step * dp.speed;
	whole = (int)floor( dp.frac );
	dp.frac -= whole;
	if ( whole >= 0 || !dp.haveBase ) {
		dp.ms += whole;
	} else {
		DP_Back( -whole );
	}

	if ( dp.ms >= dp.lastTime ) {
		// at the end the engine ends the demo; not once someone seeks, who may want
		// to go back from here
		dp.ms = dp.lastTime > dp.firstTime ? dp.lastTime - 1 : dp.lastTime;
		dp.frac = 0;
		// (unless another map follows, which there is no other way to)
		if ( dp.speed > 0 && ( !dp.interactive || demo.more ) ) {
			DP_Release();
		}
	}
}


/*
=================
Around the frame the cgame draws (CL_CGameRendering): the player's time for it
=================
*/
void CL_DemoBeforeRender( void ) {
	if ( dp.lastFrame == cls.framecount && dp.mode == DP_PLAY ) {
		cl.serverTime = dp.ms;		// the other eye
		dp.mute = dp.seeking ? DEMO_MUTE_SEEKING : DEMO_MUTE_NONE;
		return;
	}
	dp.lastFrame = cls.framecount;
	if ( dp.mode == DP_RELEASED || dp.mode == DP_OFF ) {
		return;
	}
	DP_RunFrame();
	if ( dp.mode == DP_PLAY || dp.mode == DP_RELEASED ) {
		cl.serverTime = cl.oldServerTime = dp.ms;
		dp.frameTime = dp.ms;
		dp.frameFrac = dp.mode == DP_PLAY ? dp.frac : 0;
	}
	// on the way somewhere: seen, but not heard
	dp.mute = dp.mode == DP_PLAY && dp.seeking ? DEMO_MUTE_SEEKING : DEMO_MUTE_NONE;
}


void CL_DemoAfterRender( void ) {
	dp.mute = DEMO_MUTE_NONE;
	if ( cls.state != CA_ACTIVE ) {
		return;		// the loading screen
	}
	dp.cgFrames++;
	if ( dp.mode == DP_PLAY ) {
		dp.frames++;
	}
	dp.cgTime = cl.serverTime;
	dp.jumped = qfalse;
}


// what the player does in the frame the cgame is running (cg_public.h DEMO_STATE_)
int CL_DemoCgState( int version, int *out, int count ) {
	int values[DEMO_STATE_COUNT], i;
	floatint_t f;

	if ( version != DEMO_API_VERSION ) {
		return 0;
	}
	Com_Memset( values, 0, sizeof( values ) );
	if ( dp.mode == DP_PLAY ) {
		values[DEMO_STATE_ACTIVE] = 1;
		values[DEMO_STATE_TIME] = dp.catchUp ? dp.frameTime : dp.ms;
		f.f = dp.catchUp ? 0.0f : dp.frac;
		values[DEMO_STATE_FRACTION] = f.i;
		f.f = dp.speed;
		values[DEMO_STATE_SPEED] = f.i;
		values[DEMO_STATE_CATCHUP] = dp.catchUp;
		values[DEMO_STATE_JUMPED] = !dp.catchUp && dp.jumped;
	}
	for ( i = 0; i < count && i < DEMO_STATE_COUNT; i++ ) {
		out[i] = values[i];
	}
	return i;
}


void CL_DemoInit( void ) {
	df_demo_player = Cvar_Get( "df_demo_player", "1", CVAR_ARCHIVE );
	Cvar_SetDescription( df_demo_player, "The demo player (pause, seek, speed, backwards, a bar):\n 0 - off\n 1 - in DeFRaG, and in a mod that asks for it\n 2 - in any mod, and it says what it does\n 3 - in any mod" );
	df_demo_bar_y = Cvar_Get( "df_demo_bar_y", "412", CVAR_ARCHIVE );
	df_demo_scrub_ms = Cvar_Get( "df_demo_scrub_ms", "8", CVAR_ARCHIVE );
	Cvar_SetDescription( df_demo_scrub_ms, "Milliseconds of the demo that one count of the mouse moves it while scrubbing (+df_demo_scrub); under 0 the other way." );
	Cmd_AddCommand( "df_demo_seek", DP_Seek_f );
	Cmd_AddCommand( "df_demo_pause", DP_Pause_f );
	Cmd_AddCommand( "df_demo_speed", DP_Speed_f );
	Cmd_AddCommand( "df_demo_step", DP_Step_f );
	Cmd_AddCommand( "df_demo_mark", DP_Mark_f );
	Cmd_AddCommand( "df_demo_controls", DP_Controls_f );
	Cmd_AddCommand( "+df_demo_scrub", DP_ScrubDown_f );
	Cmd_AddCommand( "-df_demo_scrub", DP_ScrubUp_f );
	CL_DemoCGameInit();
}


void CL_DemoShutdown( void ) {
	Cmd_RemoveCommand( "df_demo_seek" );
	Cmd_RemoveCommand( "df_demo_pause" );
	Cmd_RemoveCommand( "df_demo_speed" );
	Cmd_RemoveCommand( "df_demo_step" );
	Cmd_RemoveCommand( "df_demo_mark" );
	Cmd_RemoveCommand( "df_demo_controls" );
	Cmd_RemoveCommand( "+df_demo_scrub" );
	Cmd_RemoveCommand( "-df_demo_scrub" );
}
