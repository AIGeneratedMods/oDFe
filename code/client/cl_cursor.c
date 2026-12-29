/*
===========================================================================
The OS cursor for a mod's menus.

A module that has the mouse (the ui with the menus, the cgame with the keys
caught, the demo player) can have the system's own cursor instead of one it
draws: the system moves it, at the speed and with the feel the player knows,
and it shows where the mouse is with no frame of delay. The module asks with
trap_Cursor_Show_ODFE and reads where it is with trap_Cursor_Pos_ODFE; the
picture is the ui's (trap_Cursor_Image_ODFE), or the system's arrow. Until the
ui gave one nothing changes, and a module that does not ask draws its own as
it always did.

trap_Cursor_Show_ODFE( 2 ) hides the cursor for a while, to turn a view with a
button held: the mouse moves as in the game, with no edge to stop at, what is
held stays held, and with 1 the cursor is back where it was, or where
trap_Cursor_Warp_ODFE put it meanwhile. (0 takes it away for good, and lets go
of what is held.)

Each system's input code (win_input.c, sdl_input.c) does the rest: it lets the
mouse go while CL_PointerWanted() says so, shows CL_CursorImage(), and sends
the moves as before, so that the module is told when to look. The console is
the game's too: over it the cursor stays, no larger than con_cursorSize, and
the console takes neither moves nor clicks.
===========================================================================
*/

#include "client.h"

#define CURSOR_MAX		256		// pixels across, at most

static struct {
	qboolean		ready;		// the ui gave a picture, or chose the arrow
	int				want[VM_COUNT];	// CURSOR_NONE, CURSOR_SHOWN or CURSOR_HIDDEN
	cursorImage_t	image;
	cursorImage_t	console;	// over the console: no larger than con_cursorSize

	// what the ui gave, kept to make the console's again when con_cursorSize changes
	byte			*back, *front;
	int				width, height;
	float			tint[4];
	int				size;

	cvar_t			*conSize;
	int				conSizeSeen;
} cursor;


/*
=================
TGA

Uncompressed or run-length, 24 or 32 bits: what an artist's tool writes. Rows
from the top, 4 bytes a pixel.
=================
*/
static byte *CL_CursorTGA( const char *name, int *width, int *height ) {
	byte	*file, *p, *end, *out, *pixel;
	int		type, bits, w, h, x, y, n, count, len;
	qboolean	fromTop, run;
	byte	c[4];

	len = FS_ReadFile( name, (void **)&file );
	if ( !file ) {
		Com_Printf( S_COLOR_YELLOW "cursor: %s not found\n", name );
		return NULL;
	}
	end = file + len;
	type = w = h = bits = 0;
	fromTop = qfalse;
	if ( len >= 18 ) {
		type = file[2];
		w = file[12] | ( file[13] << 8 );
		h = file[14] | ( file[15] << 8 );
		bits = file[16];
		fromTop = ( file[17] & 0x20 ) != 0;
	}
	if ( len < 18 || ( type != 2 && type != 10 ) || ( bits != 24 && bits != 32 ) || file[1]
		|| w <= 0 || h <= 0 || w > 1024 || h > 1024 ) {
		Com_Printf( S_COLOR_YELLOW "cursor: %s is not a 24 or 32 bit TGA\n", name );
		FS_FreeFile( file );
		return NULL;
	}

	p = file + 18 + file[0];
	out = Z_Malloc( w * h * 4 );
	n = 0;
	count = 0;
	run = qfalse;
	c[0] = c[1] = c[2] = 0;
	c[3] = 255;
	while ( n < w * h ) {
		if ( type == 10 && !count ) {
			if ( p >= end ) {
				break;
			}
			run = ( *p & 0x80 ) != 0;
			count = ( *p++ & 0x7f ) + 1;
			if ( run ) {
				if ( p + bits / 8 > end ) {
					break;
				}
				c[2] = p[0]; c[1] = p[1]; c[0] = p[2];
				c[3] = bits == 32 ? p[3] : 255;
				p += bits / 8;
			}
		}
		if ( type == 2 || !run ) {
			if ( p + bits / 8 > end ) {
				break;
			}
			c[2] = p[0]; c[1] = p[1]; c[0] = p[2];
			c[3] = bits == 32 ? p[3] : 255;
			p += bits / 8;
		}
		if ( count ) {
			count--;
		}
		x = n % w;
		y = fromTop ? n / w : h - 1 - n / w;
		pixel = out + ( y * w + x ) * 4;
		pixel[0] = c[0]; pixel[1] = c[1]; pixel[2] = c[2]; pixel[3] = c[3];
		n++;
	}
	FS_FreeFile( file );
	if ( n < w * h ) {
		Com_Printf( S_COLOR_YELLOW "cursor: %s is cut short\n", name );
		Z_Free( out );
		return NULL;
	}
	*width = w;
	*height = h;
	return out;
}


/*
=================
CL_CursorResample

src, w x h with the color times alpha, to size x size, each pixel the mean of
what it covers
=================
*/
static void CL_CursorResample( const float *src, int w, int h, float *dst, int size ) {
	float	*rows, x0, x1, y0, y1, a, b, weight, sum[4];
	int		x, y, i, k, from, to;

	// across, then down
	rows = Z_Malloc( size * h * 4 * sizeof( float ) );
	for ( y = 0; y < h; y++ ) {
		for ( x = 0; x < size; x++ ) {
			x0 = (float)x * w / size;
			x1 = (float)( x + 1 ) * w / size;
			from = (int)x0;
			to = (int)ceil( x1 );
			sum[0] = sum[1] = sum[2] = sum[3] = 0;
			for ( i = from; i < to && i < w; i++ ) {
				a = i > x0 ? i : x0;
				b = i + 1 < x1 ? i + 1 : x1;
				weight = b - a;
				for ( k = 0; k < 4; k++ ) {
					sum[k] += src[( y * w + i ) * 4 + k] * weight;
				}
			}
			for ( k = 0; k < 4; k++ ) {
				rows[( y * size + x ) * 4 + k] = sum[k] / ( x1 - x0 );
			}
		}
	}
	for ( x = 0; x < size; x++ ) {
		for ( y = 0; y < size; y++ ) {
			y0 = (float)y * h / size;
			y1 = (float)( y + 1 ) * h / size;
			from = (int)y0;
			to = (int)ceil( y1 );
			sum[0] = sum[1] = sum[2] = sum[3] = 0;
			for ( i = from; i < to && i < h; i++ ) {
				a = i > y0 ? i : y0;
				b = i + 1 < y1 ? i + 1 : y1;
				weight = b - a;
				for ( k = 0; k < 4; k++ ) {
					sum[k] += rows[( i * size + x ) * 4 + k] * weight;
				}
			}
			for ( k = 0; k < 4; k++ ) {
				dst[( y * size + x ) * 4 + k] = sum[k] / ( y1 - y0 );
			}
		}
	}
	Z_Free( rows );
}


/*
=================
CL_CursorMake

back tinted, front over it in white, the tint's alpha on both (as the ui draws
them); size pixels across, the hot spot in the middle, what is clear around it
cut away
=================
*/
static qboolean CL_CursorMake( const byte *back, const byte *front, int w, int h, const float *tint, int size,
	cursorImage_t *image ) {
	float	*mix, *scaled, *p, fa, ba, alpha;
	int		i, x, y, left, right, top, bottom, k;
	byte	*out;

	mix = Z_Malloc( w * h * 4 * sizeof( float ) );
	for ( i = 0; i < w * h; i++ ) {
		fa = front[i * 4 + 3] / 255.0f * tint[3];
		ba = back[i * 4 + 3] / 255.0f * tint[3];
		alpha = fa + ba * ( 1 - fa );
		for ( k = 0; k < 3; k++ ) {
			// with the alpha in it, to be resampled
			mix[i * 4 + k] = front[i * 4 + k] / 255.0f * fa + back[i * 4 + k] / 255.0f * tint[k] * ba * ( 1 - fa );
		}
		mix[i * 4 + 3] = alpha;
	}
	scaled = Z_Malloc( size * size * 4 * sizeof( float ) );
	CL_CursorResample( mix, w, h, scaled, size );
	Z_Free( mix );

	left = size;
	right = -1;
	top = size;
	bottom = -1;
	for ( y = 0; y < size; y++ ) {
		for ( x = 0; x < size; x++ ) {
			if ( scaled[( y * size + x ) * 4 + 3] >= 0.5f / 255 ) {
				left = MIN( left, x );
				right = MAX( right, x );
				top = MIN( top, y );
				bottom = MAX( bottom, y );
			}
		}
	}
	if ( right < 0 ) {
		Z_Free( scaled );
		return qfalse;
	}
	// the hot spot stays in
	left = MIN( left, size / 2 );
	top = MIN( top, size / 2 );
	right = MAX( right, size / 2 );
	bottom = MAX( bottom, size / 2 );

	image->width = right - left + 1;
	image->height = bottom - top + 1;
	image->hotX = size / 2 - left;
	image->hotY = size / 2 - top;
	image->rgba = out = Z_Malloc( image->width * image->height * 4 );
	for ( y = top; y <= bottom; y++ ) {
		for ( x = left; x <= right; x++ ) {
			p = scaled + ( y * size + x ) * 4;
			alpha = p[3] > 1 ? 1 : p[3];
			for ( k = 0; k < 3; k++ ) {
				out[k] = alpha > 0 ? (byte)( Com_Clamp( 0, 1, p[k] / alpha ) * 255 + 0.5f ) : 0;
			}
			out[3] = (byte)( alpha * 255 + 0.5f );
			out += 4;
		}
	}
	Z_Free( scaled );
	return qtrue;
}


static void CL_CursorFreeImage( cursorImage_t *image ) {
	if ( image->rgba ) {
		Z_Free( image->rgba );
	}
	image->rgba = NULL;
	image->width = image->height = 0;
	image->hotX = image->hotY = 0;
}


// a new picture: both go, and the system's input code makes its cursors again
static void CL_CursorFree( void ) {
	CL_CursorFreeImage( &cursor.image );
	CL_CursorFreeImage( &cursor.console );
	if ( cursor.back ) {
		Z_Free( cursor.back );
	}
	if ( cursor.front ) {
		Z_Free( cursor.front );
	}
	cursor.back = cursor.front = NULL;
	cursor.image.changes++;
	cursor.console.changes = cursor.image.changes;
}


static cvar_t *CL_ConCursorSize( void ) {
	if ( !cursor.conSize ) {
		cursor.conSize = Cvar_Get( "con_cursorSize", "40", CVAR_ARCHIVE_ND );
		Cvar_CheckRange( cursor.conSize, "0", va( "%i", CURSOR_MAX ), CV_INTEGER );
		Cvar_SetDescription( cursor.conSize, "The largest the mod's cursor is over the console, in pixels "
			"(the side of its square; the menus' is 32 of their 480 lines high). 0: as large as in the menus." );
	}
	return cursor.conSize;
}


// the console's picture, from what the ui gave: as large, or con_cursorSize
static void CL_CursorMakeConsole( void ) {
	int size;

	CL_CursorFreeImage( &cursor.console );
	cursor.conSizeSeen = CL_ConCursorSize()->modificationCount;
	if ( !cursor.back ) {
		return;
	}
	size = cursor.size;
	if ( cursor.conSize->integer >= 8 && size > cursor.conSize->integer ) {
		size = cursor.conSize->integer;
	}
	CL_CursorMake( cursor.back, cursor.front, cursor.width, cursor.height, cursor.tint, size, &cursor.console );
}


/*
=================
CL_CursorLoad

trap_Cursor_Image_ODFE: back and front, the same size, drawn size pixels across
with the tip of the cursor in their middle; back NULL or "": the system's arrow
=================
*/
qboolean CL_CursorLoad( const char *back, const char *front, const float *tint, int size ) {
	byte	*b, *f;
	int		bw, bh, fw, fh;
	qboolean	made;

	CL_CursorFree();
	cursor.ready = qfalse;
	cursor.conSizeSeen = CL_ConCursorSize()->modificationCount;
	if ( !back || !back[0] ) {
		cursor.ready = qtrue;
		return qtrue;
	}
	if ( !front || !tint || size < 8 || size > CURSOR_MAX ) {
		return qfalse;
	}
	b = CL_CursorTGA( back, &bw, &bh );
	f = b && front[0] ? CL_CursorTGA( front, &fw, &fh ) : NULL;
	made = qfalse;
	if ( b && f && bw == fw && bh == fh ) {
		made = CL_CursorMake( b, f, bw, bh, tint, size, &cursor.image );
	} else if ( b && f ) {
		Com_Printf( S_COLOR_YELLOW "cursor: %s and %s are not the same size\n", back, front );
	}
	if ( made ) {
		cursor.back = b;
		cursor.front = f;
		cursor.width = bw;
		cursor.height = bh;
		Com_Memcpy( cursor.tint, tint, sizeof( cursor.tint ) );
		cursor.size = size;
		CL_CursorMakeConsole();
	} else {
		if ( b ) {
			Z_Free( b );
		}
		if ( f ) {
			Z_Free( f );
		}
	}
	cursor.ready = made;
	return made;
}


// the picture to show; console: over the console, maybe smaller
const cursorImage_t *CL_CursorImage( qboolean console ) {
	if ( cursor.back && cursor.conSizeSeen != CL_ConCursorSize()->modificationCount ) {
		CL_CursorMakeConsole();
		cursor.image.changes++;
		cursor.console.changes = cursor.image.changes;
	}
	return console ? &cursor.console : &cursor.image;
}


// trap_Cursor_Show_ODFE: the module wants the system's cursor while it has the mouse
void CL_CursorShow( vmIndex_t vm, int show ) {
	if ( vm >= 0 && vm < VM_COUNT ) {
		cursor.want[vm] = show == 2 ? CURSOR_HIDDEN : show ? CURSOR_SHOWN : CURSOR_NONE;
	}
}


// the module is gone: what it asked for goes with it, and with the ui the picture
void CL_CursorShutdown( vmIndex_t vm ) {
	CL_CursorShow( vm, 0 );
	if ( vm == VM_UI ) {
		CL_CursorFree();
		cursor.ready = qfalse;
	}
}


/*
=================
CL_PointerWanted

CURSOR_SHOWN: whoever has the mouse now (as CL_MouseEvent sends it) asked for
the system's cursor. CURSOR_CONSOLE: the console is open where the cursor was,
or where the mouse is let go for it (consoleFrees: a window, two screens): the
cursor stays the game's, but the console takes neither moves nor clicks.
CURSOR_HIDDEN: it asked for the cursor to be hidden for a while
=================
*/
int CL_PointerWanted( qboolean consoleFrees ) {
	int			catcher, wanted;

	if ( !cursor.ready ) {
		return CURSOR_NONE;
	}
	catcher = Key_GetCatcher();
	if ( catcher & KEYCATCH_UI ) {
		wanted = cursor.want[VM_UI];
	} else if ( catcher & KEYCATCH_CGAME ) {
		wanted = cursor.want[VM_CGAME];
	} else {
		wanted = CL_DemoPointer();
	}
	if ( catcher & KEYCATCH_CONSOLE ) {
		return wanted || consoleFrees ? CURSOR_CONSOLE : CURSOR_NONE;
	}
	return wanted;
}


/*
=================
CL_CursorScale

For the system's input code: from the inside of its window (width x height, in the
units the system has the mouse in) to glconfig's pixels: ( x - biasX ) * scaleX. The
two differ with r_renderScale, r_ext_supersample and on a high DPI screen; with
r_renderScale 2 and 4 the picture keeps its shape, between black bars.
=================
*/
void CL_CursorScale( int width, int height, float *scaleX, float *scaleY, float *biasX, float *biasY ) {
	int mode;

	*scaleX = *scaleY = 1;
	*biasX = *biasY = 0;
	if ( width <= 0 || height <= 0 || cls.glconfig.vidWidth <= 0 || cls.glconfig.vidHeight <= 0 ) {
		return;
	}
	*scaleX = (float)cls.glconfig.vidWidth / width;
	*scaleY = (float)cls.glconfig.vidHeight / height;
	mode = Cvar_VariableIntegerValue( "r_renderScale" );
	if ( mode == 2 || mode == 4 ) {
		// (as the renderers place it)
		if ( *scaleX < *scaleY ) {
			*scaleX = *scaleY;
			*biasX = ( width - cls.glconfig.vidWidth / *scaleX ) / 2;
		} else {
			*scaleY = *scaleX;
			*biasY = ( height - cls.glconfig.vidHeight / *scaleY ) / 2;
		}
	}
}


/*
=================
CL_CursorPos

trap_Cursor_Pos_ODFE: where the system's cursor is, in the screen's pixels
(glconfig's vidWidth x vidHeight), and 1; 0 while the module draws its own
=================
*/
int CL_CursorPos( int *xy ) {
	if ( !IN_PointerActive() ) {
		return 0;
	}
	IN_PointerPos( &xy[0], &xy[1] );
	return 1;
}


// trap_Cursor_Warp_ODFE: the system's cursor to there, in the screen's pixels. If it does
// not show: there it comes, if that is with the next frame or it is hidden for a while
void CL_CursorWarp( int x, int y ) {
	IN_PointerWarp( x, y );
}
