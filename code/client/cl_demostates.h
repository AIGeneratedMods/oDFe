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
// cl_demostates.h -- the demo player's states of the cgame's memory (cl_demostates.c)

#ifndef CL_DEMOSTATES_H
#define CL_DEMOSTATES_H

#define DS_BASE		( -0x7fffffff - 1 )		// refTime of a state told from the first one

typedef struct {
	int		time;
	int		refTime;	// the state it is told from: its time, or DS_BASE
	int		words;		// of data
	int		*data;		// what is not as there: first word, how many, those words; and again
	int		info[2];	// the caller's
} dsState_t;

typedef struct {
	int		first, words;
} dsPart_t;

#define DS_MAX_SKIPS	8

typedef struct {
	int			words;			// of the memory
	dsPart_t	parts[DS_MAX_SKIPS + 1];	// what of it is in the states, in order
	int			numParts;
	int			kept;			// words of them together
	int			*base;			// the first state, whole
	int			baseTime;
	int			baseInfo[2];
	dsState_t	*states;		// the later ones, by time
	int			num, max;
	int			bytes;			// of their data
	int			*cache;			// the memory of one of them (or of the first) at hand
	int			cacheTime;		// whose: a time, DS_BASE, or cacheValid is 0
	int			cacheValid;
	int			*chain;			// work: the states one is told from
	int			maxChain;
	int			*diff;			// work: what the state being saved is told with
	int			maxDiff;
} demoStates_t;

// skips: what of the memory no state has, in order and apart
int		DS_Init( demoStates_t *ds, const int *mem, int words, const dsPart_t *skips, int numSkips,
			int time, int info0, int info1 );
void	DS_Free( demoStates_t *ds );
int		DS_Find( const demoStates_t *ds, int time );		// the last at or before the time; -1: the first
int		DS_Time( const demoStates_t *ds, int index );		// -1: the first's
const int *DS_Info( const demoStates_t *ds, int index );
int		DS_Save( demoStates_t *ds, const int *mem, int time, int info0, int info1 );
int		DS_Restore( demoStates_t *ds, int index, int *mem );
void	DS_Remove( demoStates_t *ds, int index );
void	DS_Thin( demoStates_t *ds, int budget, int playhead, int fineMsec );

#endif
