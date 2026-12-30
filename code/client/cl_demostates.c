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
// cl_demostates.c -- the demo player's states of the cgame's memory
//
// The first state is kept whole. Every later one is kept as the words that are not as
// in another, earlier state (its ref), or the first: a chain of differences, each one
// small, since the memory changes little from one state to the next. A chain is let grow
// while all its differences together are no more than the memory itself, so that
// putting a state back costs no more than copying the memory twice; then a state is told
// from the first again.
//
// The memory of the last state saved or put back is kept at hand (the cache): a state is
// told from it, and a state whose chain runs through it is put back from there.
//
// When there are too many, the state that leaves the smallest gap for how far it is
// from where the demo is shown goes first (DS_Thin): they are dense there and thin far
// away. A state told from one that goes is told from that one's ref instead: the two
// differences are put together, which needs no memory to be made.
//
// Parts of the memory can be left out (DS_Init's skips): they are neither looked at nor
// written, here and in the cgame's memory alike. (The base and the cache have room for them
// all the same, so that a word has one number everywhere; it is not touched.)
//
// Nothing of the engine is used, so that a test can be built of this file alone.

#include <stdlib.h>
#include <string.h>
#include "cl_demostates.h"


// the state of that time; -1 for the first (DS_BASE) or none
static int DS_IndexOf( const demoStates_t *ds, int time ) {
	int lo, hi, mid;

	if ( time == DS_BASE ) {
		return -1;
	}
	lo = 0;
	hi = ds->num - 1;
	while ( lo <= hi ) {
		mid = ( lo + hi ) / 2;
		if ( ds->states[mid].time == time ) {
			return mid;
		}
		if ( ds->states[mid].time < time ) {
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	return -1;
}


int DS_Find( const demoStates_t *ds, int time ) {
	int lo, hi, mid, found;

	found = -1;
	lo = 0;
	hi = ds->num - 1;
	while ( lo <= hi ) {
		mid = ( lo + hi ) / 2;
		if ( ds->states[mid].time <= time ) {
			found = mid;
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	return found;
}


int DS_Time( const demoStates_t *ds, int index ) {
	return index < 0 ? ds->baseTime : ds->states[index].time;
}


const int *DS_Info( const demoStates_t *ds, int index ) {
	return index < 0 ? ds->baseInfo : ds->states[index].info;
}


static void DS_Copy( const demoStates_t *ds, int *to, const int *from ) {
	const dsPart_t *part;

	for ( part = ds->parts; part < ds->parts + ds->numParts; part++ ) {
		memcpy( to + part->first, from + part->first, part->words * 4 );
	}
}


static void DS_AddPart( demoStates_t *ds, int first, int end ) {
	if ( end > first ) {
		ds->parts[ ds->numParts ].first = first;
		ds->parts[ ds->numParts ].words = end - first;
		ds->numParts++;
		ds->kept += end - first;
	}
}


int DS_Init( demoStates_t *ds, const int *mem, int words, const dsPart_t *skips, int numSkips,
		int time, int info0, int info1 ) {
	int i, at;

	memset( ds, 0, sizeof( *ds ) );
	if ( numSkips > DS_MAX_SKIPS ) {
		return 0;
	}
	at = 0;
	for ( i = 0; i < numSkips && skips[i].first < words; i++ ) {
		DS_AddPart( ds, at, skips[i].first );
		at = skips[i].first + skips[i].words;
	}
	DS_AddPart( ds, at, words );
	ds->base = malloc( words * 4 );
	ds->cache = malloc( words * 4 );
	if ( !ds->base || !ds->cache ) {
		DS_Free( ds );
		return 0;
	}
	DS_Copy( ds, ds->base, mem );
	DS_Copy( ds, ds->cache, mem );
	ds->words = words;
	ds->baseTime = time;
	ds->baseInfo[0] = info0;
	ds->baseInfo[1] = info1;
	ds->cacheTime = DS_BASE;
	ds->cacheValid = 1;
	return 1;
}


void DS_Free( demoStates_t *ds ) {
	int i;

	for ( i = 0; i < ds->num; i++ ) {
		free( ds->states[i].data );
	}
	free( ds->states );
	free( ds->base );
	free( ds->cache );
	free( ds->chain );
	free( ds->diff );
	memset( ds, 0, sizeof( *ds ) );
}


#define DS_BLOCK	256		// words

// the words of the memory that are not as in ref, written to ds->diff: how many words
// that takes, -1 if there is no room for them. The memory is gone through once: a save
// is made in a frame that is shown, and little of the memory has changed (a block that
// is all the same is passed at once)
static int DS_Diff( demoStates_t *ds, const int *mem, const int *ref ) {
	int i, n, run, end, part, last, *out;

	n = 0;
	run = -1;
	out = ds->diff;
	part = -1;
	last = 0;
	for ( i = 0; ; ) {
		if ( i == last ) {
			// the next part
			if ( ++part == ds->numParts ) {
				break;
			}
			i = ds->parts[part].first;
			last = i + ds->parts[part].words;
			run = -1;
		}
		end = i + DS_BLOCK < last ? i + DS_BLOCK : last;
		if ( !memcmp( mem + i, ref + i, ( end - i ) * 4 ) ) {
			run = -1;
			i = end;
			continue;
		}
		// (a block takes two words for each of its own at most: first, how many, the word)
		if ( n + 2 * DS_BLOCK > ds->maxDiff ) {
			out = realloc( ds->diff, ( ds->maxDiff * 2 + 2 * DS_BLOCK ) * sizeof( int ) );
			if ( !out ) {
				return -1;
			}
			ds->diff = out;
			ds->maxDiff = ds->maxDiff * 2 + 2 * DS_BLOCK;
		}
		for ( ; i < end; i++ ) {
			if ( mem[i] == ref[i] ) {
				run = -1;
				continue;
			}
			if ( run < 0 ) {
				run = n;
				out[n] = i;
				out[n + 1] = 0;
				n += 2;
			}
			out[n++] = mem[i];
			out[run + 1]++;
		}
	}
	return n;
}


static void DS_Apply( int *mem, const int *data, int words ) {
	const int *p, *end;

	for ( p = data, end = data + words; p < end; p += 2 + p[1] ) {
		memcpy( mem + p[0], p + 2, p[1] * 4 );
	}
}


// all the differences a state is put back with, from the first
static int DS_ChainWords( const demoStates_t *ds, int index ) {
	int words;

	for ( words = 0; index >= 0; index = DS_IndexOf( ds, ds->states[index].refTime ) ) {
		words += ds->states[index].words;
	}
	return words;
}


/*
=================
DS_Save

The memory as it is, for that time; 0 if there is one of that time already, or no room
=================
*/
int DS_Save( demoStates_t *ds, const int *mem, int time, int info0, int info1 ) {
	dsState_t	*state;
	int			refTime, n, at, atHand;

	if ( time <= ds->baseTime || DS_IndexOf( ds, time ) >= 0 ) {
		return 0;
	}
	// from the one at hand, if it is earlier and its chain is not too long yet
	refTime = DS_BASE;
	n = -1;
	if ( ds->cacheValid && ds->cacheTime != DS_BASE && ds->cacheTime < time ) {
		n = DS_Diff( ds, mem, ds->cache );
		if ( n >= 0 && DS_ChainWords( ds, DS_IndexOf( ds, ds->cacheTime ) ) + n <= ds->kept ) {
			refTime = ds->cacheTime;
		} else {
			n = -1;
		}
	}
	// (the memory at hand is the one it is told from: it needs no more than the same words)
	atHand = n >= 0 || ( ds->cacheValid && ds->cacheTime == DS_BASE );
	if ( n < 0 ) {
		n = DS_Diff( ds, mem, ds->base );
		if ( n < 0 ) {
			return 0;
		}
	}

	if ( ds->num == ds->max ) {
		dsState_t *more;

		more = realloc( ds->states, ( ds->max ? ds->max * 2 : 64 ) * sizeof( ds->states[0] ) );
		if ( !more ) {
			return 0;
		}
		ds->states = more;
		ds->max = ds->max ? ds->max * 2 : 64;
	}
	at = DS_Find( ds, time ) + 1;
	memmove( ds->states + at + 1, ds->states + at, ( ds->num - at ) * sizeof( ds->states[0] ) );
	state = &ds->states[at];
	state->data = malloc( n * 4 + 4 );
	if ( !state->data ) {
		memmove( ds->states + at, ds->states + at + 1, ( ds->num - at ) * sizeof( ds->states[0] ) );
		return 0;
	}
	if ( n ) {
		memcpy( state->data, ds->diff, n * 4 );
	}
	state->words = n;
	state->time = time;
	state->refTime = refTime;
	state->info[0] = info0;
	state->info[1] = info1;
	ds->num++;
	ds->bytes += n * 4;

	if ( atHand ) {
		DS_Apply( ds->cache, state->data, n );
	} else {
		DS_Copy( ds, ds->cache, mem );
	}
	ds->cacheTime = time;
	ds->cacheValid = 1;
	return 1;
}


/*
=================
DS_Restore

The memory as that state (-1: the first) had it; 0, and the memory as it was, if that
cannot be done
=================
*/
int DS_Restore( demoStates_t *ds, int index, int *mem ) {
	int depth, i, from;

	// the chain, from that state back to the first
	depth = 0;
	for ( i = index; i >= 0; i = DS_IndexOf( ds, ds->states[i].refTime ) ) {
		if ( depth == ds->maxChain ) {
			int *more;

			more = realloc( ds->chain, ( ds->maxChain ? ds->maxChain * 2 : 64 ) * sizeof( int ) );
			if ( !more ) {
				return 0;	// (cannot be: a chain is short)
			}
			ds->chain = more;
			ds->maxChain = ds->maxChain ? ds->maxChain * 2 : 64;
		}
		ds->chain[depth++] = i;
	}
	// from the one at hand if it is on the chain, else from the first
	from = depth;
	if ( ds->cacheValid ) {
		if ( ds->cacheTime == DS_BASE ) {
			from = depth;
		} else {
			for ( i = 0; i < depth; i++ ) {
				if ( ds->states[ ds->chain[i] ].time == ds->cacheTime ) {
					break;
				}
			}
			if ( i < depth ) {
				from = i;
			} else {
				DS_Copy( ds, ds->cache, ds->base );
			}
		}
	} else {
		DS_Copy( ds, ds->cache, ds->base );
	}
	for ( i = from - 1; i >= 0; i-- ) {
		DS_Apply( ds->cache, ds->states[ ds->chain[i] ].data, ds->states[ ds->chain[i] ].words );
	}
	ds->cacheTime = index < 0 ? DS_BASE : ds->states[index].time;
	ds->cacheValid = 1;
	DS_Copy( ds, mem, ds->cache );
	return 1;
}


// the differences of a state's ref and of the state, put together: the state's win
typedef struct {
	const int	*p, *end;
	const int	*value;
	int			pos, left;
} dsRuns_t;

static void DS_RunsNext( dsRuns_t *r ) {
	if ( r->left > 1 ) {
		r->pos++;
		r->value++;
		r->left--;
		return;
	}
	r->left = 0;
	while ( r->p < r->end && !r->left ) {
		r->pos = r->p[0];
		r->left = r->p[1];
		r->value = r->p + 2;
		r->p += 2 + r->p[1];
	}
}

static void DS_RunsStart( dsRuns_t *r, const int *data, int words ) {
	r->p = data;
	r->end = data + words;
	r->left = 0;
	DS_RunsNext( r );
}

static int *DS_Merge( const int *a, int aWords, const int *b, int bWords, int *words ) {
	dsRuns_t	ra, rb;
	int			*out, n, run, last, pos, value;

	out = malloc( ( aWords + bWords ) * 4 + 4 );
	if ( !out ) {
		return NULL;
	}
	DS_RunsStart( &ra, a, aWords );
	DS_RunsStart( &rb, b, bWords );
	n = 0;
	run = -1;
	last = -2;
	while ( ra.left || rb.left ) {
		if ( rb.left && ( !ra.left || rb.pos <= ra.pos ) ) {
			pos = rb.pos;
			value = *rb.value;
			if ( ra.left && ra.pos == rb.pos ) {
				DS_RunsNext( &ra );
			}
			DS_RunsNext( &rb );
		} else {
			pos = ra.pos;
			value = *ra.value;
			DS_RunsNext( &ra );
		}
		if ( run < 0 || pos != last + 1 ) {
			run = n;
			out[n++] = pos;
			out[n++] = 0;
		}
		out[n++] = value;
		out[run + 1]++;
		last = pos;
	}
	*words = n;
	return out;
}


/*
=================
DS_Remove

A state goes; those told from it are told from its ref
=================
*/
void DS_Remove( demoStates_t *ds, int index ) {
	dsState_t	*gone, *d;
	int			i, *merged, words;

	gone = &ds->states[index];
	for ( i = index + 1; i < ds->num; i++ ) {
		d = &ds->states[i];
		if ( d->refTime != gone->time ) {
			continue;
		}
		merged = DS_Merge( gone->data, gone->words, d->data, d->words, &words );
		if ( !merged ) {
			// no room to put them together: told from the first, from the memory itself
			// (cannot be made here); the state goes too
			DS_Remove( ds, i );
			gone = &ds->states[index];
			i--;
			continue;
		}
		ds->bytes += ( words - d->words ) * 4;
		free( d->data );
		d->data = merged;
		d->words = words;
		d->refTime = gone->refTime;
	}
	if ( ds->cacheValid && ds->cacheTime == gone->time ) {
		ds->cacheValid = 0;
	}
	ds->bytes -= gone->words * 4;
	free( gone->data );
	memmove( ds->states + index, ds->states + index + 1, ( ds->num - index - 1 ) * sizeof( ds->states[0] ) );
	ds->num--;
}


/*
=================
DS_Thin

States go until they take no more than the budget: the one that leaves the smallest gap
for how far it is from the playhead first. fineMsec: the gap that is small next to it.
=================
*/
void DS_Thin( demoStates_t *ds, int budget, int playhead, int fineMsec ) {
	double	score, best, far;
	int		i, worst, prev, next, t;

	while ( ds->bytes > budget && ds->num > 0 ) {
		worst = -1;
		best = 0;
		for ( i = 0; i < ds->num; i++ ) {
			t = ds->states[i].time;
			prev = i > 0 ? ds->states[i - 1].time : ds->baseTime;
			next = i + 1 < ds->num ? ds->states[i + 1].time : t + ( t - prev );
			far = t > playhead ? (double)t - playhead : (double)playhead - t;
			score = (double)( next - prev ) / ( fineMsec + far * 0.2 );
			if ( worst < 0 || score < best ) {
				worst = i;
				best = score;
			}
		}
		DS_Remove( ds, worst );
	}
}
