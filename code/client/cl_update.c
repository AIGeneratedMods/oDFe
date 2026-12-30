/*
Updates of the engine and of the running mod from their GitHub releases. Two jobs with the same code, driven by console
commands and read only cvars that a mod's menu shows:

	odfe_checkupdate [auto]		mod_checkupdate [auto]		look for a newer release ([auto]: only when PREFIX_check is 1)
	odfe_update					mod_update					download it (the engine: installed now, the mod: at the next start)
	odfe_restart											quit and start the game again, with the same arguments

	PREFIX_state		"" | checking | uptodate | available | downloading | ready | error | checkfailed | unsupported
	PREFIX_latest		the newest release, "1.2.0"
	PREFIX_progress		0..100 while downloading
	PREFIX_error		why, for error, checkfailed and unsupported
	PREFIX_repo			owner/name on GitHub (the mod's: empty = the one the mod names)
	PREFIX_check		0: the [auto] checks do nothing
	odfe_version, mod_update_version	what is installed

PREFIX is odfe_update for the engine and mod_update for the mod. What these cvars show is kept here too and only that
decides what the commands do: a VM may set a cvar, not what the updater knows. The newest release is the highest tag
vX.Y.Z (any number of parts) of the releases that are neither drafts nor pre-releases. Download URLs are built from the
repository, that tag and a fixed file name: nothing GitHub answers decides where a file comes from or where it goes.

A download is used only if <asset>.sig of the release (128 hex digits) is an Ed25519 signature of
"<asset> <version> <sha512 of the asset, lower case hex>" by one of the job's keys, and only if that version is newer
than the installed one. So a repository cvar pointed somewhere else cannot get anything installed that the key's owner
did not sign, and an old signed release cannot be passed off as a new one.

Engine: the keys are ODFE_UPDATE_KEY and ODFE_RECOVERY_KEY (odfe_version.h). The files of the release's zip for this
build (UPD_ENGINE_ZIP, at its top or in the folder UPD_ENGINE_DIR: the executables, and a library they need) replace
those of their names next to the running one, or are added, all or none, see Upd_InstallEngine().

Mod: a mod that wants updates ships <mod folder>/.meta/release.txt, a loose file (not in a pk3: a pk3 can come from
anywhere, and the file functions of the engine refuse to write below .meta, see FS_META_DIR):
	version 1.93.00
	repo AIGeneratedMods/DefragSource
	asset defrag_%s.zip			(%s: the release's version)
	key <64 hex digits>
	recovery_key <64 hex digits>	(may be left out: a second key, kept offline, to sign a release that brings a new key)
The asset is a zip that goes in as a player would unpack it: its files in <mod folder>/ (or all of them, when it has no
such folder) to the same places below the mod's folder. It has to hold .meta/release.txt of its own version, and no
program or library. It waits in <home path>/<mod>/.meta/staging/ and goes in at the next start, before any pk3
is opened, once its signature and version are checked again against the installed release.txt, see
CL_Update_ApplyStaged().
*/

#include "client.h"
#include "../qcommon/monocypher.h"
#include "../qcommon/monocypher-ed25519.h"
#include "../qcommon/odfe_version.h"
#include "../qcommon/unzip.h"

#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#define Upd_RemoveDir( dir )	_rmdir( dir )
#else
#include <sys/stat.h>
#include <unistd.h>
#define Upd_RemoveDir( dir )	rmdir( dir )
#endif

#define UPD_META_FILE		FS_META_DIR "/release.txt"	// below the mod's folder
#define UPD_STAGING			"staging"					// below <home path>/<mod>/FS_META_DIR
#define UPD_STAGED_ZIP		"update.zip"
#define UPD_STAGED_INFO		"update.txt"				// asset, version and signature of UPD_STAGED_ZIP, written last
#define UPD_TEXT_MAX		4096
#define UPD_FILE_MAX		( 128 * 1024 * 1024 )
#define UPD_MAX_PARTS		4
#define UPD_MAX_KEYS		2
#define UPD_MAX_MOD_FILES	4096

static void Upd_Restart_f( void )
{
	Sys_Relaunch();
	Com_Quit_f();
}


/*
=======================================================================

SMALL THINGS

=======================================================================
*/

static int Upd_HexDecode( uint8_t *out, int size, const char *in )
{
	int i, hi, lo;

	for ( i = 0; i < size; i++ ) {
		hi = in[0] >= '0' && in[0] <= '9' ? in[0] - '0' : ( in[0] | 32 ) >= 'a' && ( in[0] | 32 ) <= 'f' ? ( in[0] | 32 ) - 'a' + 10 : -1;
		lo = in[1] >= '0' && in[1] <= '9' ? in[1] - '0' : ( in[1] | 32 ) >= 'a' && ( in[1] | 32 ) <= 'f' ? ( in[1] | 32 ) - 'a' + 10 : -1;
		if ( hi < 0 || lo < 0 ) {
			return -1;
		}
		out[i] = hi * 16 + lo;
		in += 2;
	}
	return ( *in == '\0' || *in == ' ' || *in == '\r' || *in == '\n' || *in == '\t' ) ? 0 : -1;
}


static void Upd_HexEncode( char *out, const uint8_t *in, int size )
{
	static const char digits[] = "0123456789abcdef";
	int i;

	for ( i = 0; i < size; i++ ) {
		*out++ = digits[in[i] >> 4];
		*out++ = digits[in[i] & 15];
	}
	*out = '\0';
}


// a key of 64 hex digits, not all zeros (the placeholder of a build without one)
static qboolean Upd_KeyFromHex( uint8_t *key, const char *hex )
{
	static const uint8_t zero[32];

	return Upd_HexDecode( key, 32, hex ) == 0 && memcmp( key, zero, sizeof( zero ) );
}


static unsigned long Upd_Crc32( unsigned long crc, const byte *data, size_t len )
{
	size_t i;
	int k;

	crc = ~crc & 0xFFFFFFFFul;
	for ( i = 0; i < len; i++ ) {
		crc ^= data[i];
		for ( k = 0; k < 8; k++ ) {
			crc = ( crc >> 1 ) ^ ( 0xEDB88320ul & ( 0ul - ( crc & 1 ) ) );
		}
	}
	return ~crc & 0xFFFFFFFFul;
}


// "v1.93.01" or "1.93.01" -> its numbers; the count, 0 if it is not a version
static int Upd_ParseVersion( const char *s, int *parts )
{
	int n = 0, digits;

	if ( *s == 'v' || *s == 'V' ) {
		s++;
	}
	while ( n < UPD_MAX_PARTS ) {
		parts[n] = 0;
		for ( digits = 0; *s >= '0' && *s <= '9'; s++, digits++ ) {
			if ( digits == 5 ) {
				return 0;
			}
			parts[n] = parts[n] * 10 + ( *s - '0' );
		}
		if ( !digits ) {
			return 0;
		}
		n++;
		if ( *s == '\0' ) {
			return n;
		}
		if ( *s++ != '.' ) {
			return 0;
		}
	}
	return 0;
}


// > 0 when version a is newer than b, 0 when they are the same; a broken one is older than any
static int Upd_CompareVersions( const char *a, const char *b )
{
	int pa[UPD_MAX_PARTS], pb[UPD_MAX_PARTS], na, nb, i;

	na = Upd_ParseVersion( a, pa );
	nb = Upd_ParseVersion( b, pb );
	if ( !na || !nb ) {
		return na - nb;
	}
	for ( i = 0; i < UPD_MAX_PARTS; i++ ) {
		int x = i < na ? pa[i] : 0, y = i < nb ? pb[i] : 0;
		if ( x != y ) {
			return x > y ? 1 : -1;
		}
	}
	return 0;
}


// the signature (64 bytes) is one of keys' over "<asset> <version> <sha512 hex>"
static qboolean Upd_SignedBy( const uint8_t *sig, const uint8_t keys[][32], int numKeys, const char *asset, const char *version, const uint8_t *sha512 )
{
	char hex[129], msg[256];
	int i;

	Upd_HexEncode( hex, sha512, 64 );
	Com_sprintf( msg, sizeof( msg ), "%s %s %s", asset, version, hex );
	for ( i = 0; i < numKeys; i++ ) {
		if ( !crypto_ed25519_check( sig, keys[i], ( const uint8_t * )msg, strlen( msg ) ) ) {
			return qtrue;
		}
	}
	return qfalse;
}


// a whole small file as a string; its length, -1 if it is not there or larger than size - 1
static int Upd_ReadSmall( const char *path, char *buf, int size )
{
	FILE *f = Sys_FOpen( path, "rb" );
	int n;

	if ( !f ) {
		return -1;
	}
	n = (int)fread( buf, 1, size, f );
	fclose( f );
	if ( n < 0 || n >= size ) {
		return -1;
	}
	buf[n] = '\0';
	return n;
}


// the folder of a file's path
static void Upd_Folder( char *out, int size, const char *path )
{
	char *a, *b;

	Q_strncpyz( out, path, size );
	a = strrchr( out, '/' );
	b = strrchr( out, '\\' );
	if ( b > a ) {
		a = b;
	}
	if ( a ) {
		*a = '\0';
	}
}


static qboolean Upd_Exists( const char *path )
{
	FILE *f = Sys_FOpen( path, "rb" );

	if ( f ) {
		fclose( f );
		return qtrue;
	}
	return qfalse;
}


// writes path.tmp and renames it to path, so that no half file ever has the name; path is kept when the write fails
static qboolean Upd_WriteFile( const char *path, const void *data, size_t len )
{
	char tmp[MAX_OSPATH];
	FILE *f;
	qboolean ok;

	Com_sprintf( tmp, sizeof( tmp ), "%s.tmp", path );
	f = Sys_FOpen( tmp, "wb" );
	if ( !f ) {
		return qfalse;
	}
	ok = fwrite( data, 1, len, f ) == len;
	if ( fclose( f ) ) {
		ok = qfalse;
	}
	if ( !ok ) {
		remove( tmp );
		return qfalse;
	}
	if ( rename( tmp, path ) ) {
		remove( path );		// Windows does not rename onto a file
		if ( rename( tmp, path ) ) {
			remove( tmp );
			return qfalse;
		}
	}
	return qtrue;
}


// <dir>/<rel> with the separators of the system, its folders made if asked; room is left for ".new" / ".old"
static qboolean Upd_PathIn( char *out, int size, const char *dir, const char *rel, qboolean makeFolders )
{
	char *s;

	if ( strlen( dir ) + 1 + strlen( rel ) + 5 >= ( size_t )size ) {
		return qfalse;
	}
	Com_sprintf( out, size, "%s%c%s", dir, PATH_SEP, rel );
	for ( s = out + strlen( dir ) + 1; *s; s++ ) {
		if ( *s == '/' || *s == '\\' ) {
			if ( makeFolders ) {
				*s = '\0';
				Sys_Mkdir( out );
			}
			*s = PATH_SEP;
		}
	}
	return qtrue;
}


/*
=======================================================================

A MOD'S RELEASE DESCRIPTION

=======================================================================
*/

typedef struct {
	char		version[32];
	char		repo[128];
	char		assetPattern[64];	// %s: the version
	uint8_t		keys[UPD_MAX_KEYS][32];
	int			numKeys;
} updRelease_t;

// key value lines, // comments; NULL, or what is wrong
static const char *Upd_ParseRelease( const char *text, updRelease_t *r )
{
	char key[16], value[256];
	const char *p, *token;
	qboolean haveVersion = qfalse;

	Com_Memset( r, 0, sizeof( *r ) );
	COM_BeginParseSession( UPD_META_FILE );
	for ( p = text; ; ) {
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] ) {
			break;
		}
		Q_strncpyz( key, token, sizeof( key ) );
		token = COM_ParseExt( &p, qfalse );
		Q_strncpyz( value, token, sizeof( value ) );
		SkipRestOfLine( &p );
		if ( !Q_stricmp( key, "version" ) ) {
			int parts[UPD_MAX_PARTS];
			haveVersion = strlen( value ) < sizeof( r->version ) && Upd_ParseVersion( value, parts );
			Q_strncpyz( r->version, value, sizeof( r->version ) );
		} else if ( !Q_stricmp( key, "repo" ) ) {
			Q_strncpyz( r->repo, value, sizeof( r->repo ) );
		} else if ( !Q_stricmp( key, "asset" ) ) {
			Q_strncpyz( r->assetPattern, value, sizeof( r->assetPattern ) );
		} else if ( !Q_stricmp( key, "key" ) || !Q_stricmp( key, "recovery_key" ) ) {
			if ( r->numKeys < UPD_MAX_KEYS && Upd_KeyFromHex( r->keys[r->numKeys], value ) ) {
				r->numKeys++;
			}
		}
	}

	if ( !haveVersion ) {
		return "it has no version";
	}
	if ( !r->assetPattern[0] || Q_stricmp( COM_GetExtension( r->assetPattern ), "zip" ) ) {
		return "its asset is not a zip";
	}
	if ( strchr( r->assetPattern, '%' ) && ( !( p = strstr( r->assetPattern, "%s" ) ) || strchr( p + 2, '%' ) ) ) {
		return "its asset may only have %s";
	}
	if ( !r->numKeys ) {
		return "it has no key";
	}
	return NULL;
}


/*
The folder of a mod that takes updates: <base or home path>/<game>, where <game>/.meta/release.txt is. Its text goes in
text. A mod in both places is taken from the home path (it comes first in the search path) when both files are the
same, and not at all when they differ: which one would the release be for?
*/
static const char *Upd_FindMod( const char *base, const char *home, const char *game, char *dir, int dirSize, char *text, int textSize )
{
	static char err[MAX_OSPATH * 2 + 64];
	char baseDir[MAX_OSPATH], homeDir[MAX_OSPATH], path[MAX_OSPATH];
	char *other;
	int nb = -1, nh = -1;

	other = Z_Malloc( textSize );
	Com_sprintf( baseDir, sizeof( baseDir ), "%s%c%s", base, PATH_SEP, game );
	if ( Upd_PathIn( path, sizeof( path ), baseDir, UPD_META_FILE, qfalse ) ) {
		nb = Upd_ReadSmall( path, text, textSize );
	}
	if ( home[0] && Q_stricmp( home, base ) ) {
		Com_sprintf( homeDir, sizeof( homeDir ), "%s%c%s", home, PATH_SEP, game );
		if ( Upd_PathIn( path, sizeof( path ), homeDir, UPD_META_FILE, qfalse ) ) {
			nh = Upd_ReadSmall( path, other, textSize );
		}
	}

	if ( nb < 0 && nh < 0 ) {
		Z_Free( other );
		return "this mod does not take updates (no " UPD_META_FILE " in its folder)";
	}
	if ( nb >= 0 && nh >= 0 && ( nb != nh || memcmp( text, other, nb ) ) ) {
		Z_Free( other );
		Com_sprintf( err, sizeof( err ), "the mod is in two folders with different " UPD_META_FILE " (%s and %s)", baseDir, homeDir );
		return err;
	}
	if ( nh >= 0 ) {
		Q_strncpyz( text, other, textSize );
		Q_strncpyz( dir, homeDir, dirSize );
	} else {
		Q_strncpyz( dir, baseDir, dirSize );
	}
	Z_Free( other );
	return NULL;
}


/*
=======================================================================

A MOD'S RELEASE ZIP

=======================================================================
*/

// one file of the zip (its path below the mod's folder, with '/'), the current file of zip
typedef const char *( *updVisit_t )( void *ctx, const char *rel, unzFile zip, const unz_file_info *info );

// some file of the zip is below folder (a prefix ending in '/')
static qboolean Upd_ZipHasFolder( unzFile zip, const char *folder )
{
	int rc, len = (int)strlen( folder );

	for ( rc = unzGoToFirstFile( zip ); rc == UNZ_OK; rc = unzGoToNextFile( zip ) ) {
		char path[256], *s;
		unz_file_info info;

		if ( unzGetCurrentFileInfo( zip, &info, path, sizeof( path ), NULL, 0, NULL, 0 ) != UNZ_OK || info.size_filename >= sizeof( path ) ) {
			continue;
		}
		for ( s = path; *s; s++ ) {
			if ( *s == '\\' ) {
				*s = '/';
			}
		}
		if ( !Q_stricmpn( path, folder, len ) && path[len] ) {
			return qtrue;
		}
	}
	return qfalse;
}


/*
Every file of a mod's release: those in <game>/ when the zip has that folder, all of them when not, with their paths
below the mod's folder. A name that would leave the folder, or a program or a library (a release brings no native code,
so that even a stolen key gets nothing past the VMs), refuses the whole release.
*/
static const char *Upd_EachModFile( unzFile zip, const char *game, updVisit_t visit, void *ctx, int *count )
{
	char folder[MAX_OSPATH + 1];
	const char *prefix, *err = NULL;
	int rc, prefixLen, skipped = 0;

	Com_sprintf( folder, sizeof( folder ), "%s/", game );
	prefix = Upd_ZipHasFolder( zip, folder ) ? folder : "";
	prefixLen = (int)strlen( prefix );
	*count = 0;

	for ( rc = unzGoToFirstFile( zip ); rc == UNZ_OK && !err; rc = unzGoToNextFile( zip ) ) {
		unz_file_info info;
		char path[256], *rel, *s;

		if ( unzGetCurrentFileInfo( zip, &info, path, sizeof( path ), NULL, 0, NULL, 0 ) != UNZ_OK || info.size_filename >= sizeof( path ) ) {
			return "damaged zip";
		}
		for ( s = path; *s; s++ ) {
			if ( *s == '\\' ) {
				*s = '/';
			}
		}
		if ( Q_stricmpn( path, prefix, prefixLen ) ) {
			skipped++;		// outside the mod's folder
			continue;
		}
		rel = path + prefixLen;
		if ( !*rel || rel[strlen( rel ) - 1] == '/' ) {
			continue;		// a folder
		}
		if ( !FS_UpdatePathOK( rel ) ) {
			return "the release has a file with a name that cannot be installed";
		}
		if ( !FS_AllowedExtension( rel, qtrue, NULL ) && Q_stricmp( COM_GetExtension( rel ), "qvm" ) ) {
			return va( "the release holds a program or library (%s), refused", rel );
		}
		if ( info.uncompressed_size > UPD_FILE_MAX ) {
			return "the release has too large a file";
		}
		if ( ++*count > UPD_MAX_MOD_FILES ) {
			return "the release has too many files";
		}
		err = visit( ctx, rel, zip, &info );
	}
	if ( skipped && !err ) {
		Com_Printf( "mod update: %i files of the release are not for the mod's folder, left out\n", skipped );
	}
	return err;
}


// the current file of the zip in memory (freed by the caller), its CRC checked (the zip reader does not)
static const char *Upd_ReadZipFile( unzFile zip, const unz_file_info *info, byte **data )
{
	int n = -1;

	*data = malloc( info->uncompressed_size + 1 );
	if ( !*data ) {
		return "out of memory";
	}
	if ( unzOpenCurrentFile( zip ) == UNZ_OK ) {
		n = info->uncompressed_size ? unzReadCurrentFile( zip, *data, info->uncompressed_size ) : 0;
		unzCloseCurrentFile( zip );
	}
	if ( n != ( int )info->uncompressed_size || Upd_Crc32( 0, *data, n ) != ( info->crc & 0xFFFFFFFFul ) ) {
		free( *data );
		*data = NULL;
		return "damaged zip";
	}
	( *data )[n] = '\0';
	return NULL;
}


// .meta/release.txt of the release: it describes the release's own version
typedef struct {
	const char	*version;
	qboolean	found;
} updDescCheck_t;

static const char *Upd_CheckDescFile( void *ctx, const char *rel, unzFile zip, const unz_file_info *info )
{
	updDescCheck_t *dc = ctx;
	updRelease_t r;
	const char *err;
	byte *data;

	if ( Q_stricmp( rel, UPD_META_FILE ) ) {
		return NULL;
	}
	if ( info->uncompressed_size >= UPD_TEXT_MAX ) {
		return "the release's " UPD_META_FILE " is too large";
	}
	if ( ( err = Upd_ReadZipFile( zip, info, &data ) ) != NULL ) {
		return err;
	}
	err = Upd_ParseRelease( ( const char * )data, &r );
	free( data );
	if ( err ) {
		return va( "the release's " UPD_META_FILE ": %s", err );
	}
	if ( Upd_CompareVersions( r.version, dc->version ) ) {
		return va( "the release's " UPD_META_FILE " is of version %s, not %s", r.version, dc->version );
	}
	dc->found = qtrue;
	return NULL;
}


// the release zip at path can go in
static const char *Upd_CheckModZip( const char *path, const char *game, const char *version )
{
	updDescCheck_t dc;
	const char *err;
	unzFile zip;
	int count;

	zip = unzOpen( path );
	if ( !zip ) {
		return "the release is not a zip";
	}
	dc.version = version;
	dc.found = qfalse;
	err = Upd_EachModFile( zip, game, Upd_CheckDescFile, &dc, &count );
	unzClose( zip );
	if ( !err && !dc.found ) {
		err = "the release has no " UPD_META_FILE;
	}
	return err;
}


/*
=======================================================================

PUTTING A STAGED MOD UPDATE IN PLACE

At the first start, before any pk3 is opened (files.c, FS_Startup).

=======================================================================
*/

typedef struct {
	const char	*dir;				// the mod's folder
	char		**rels;				// the files that differ, written as <path>.new
	int			count;
	qboolean	haveDesc;
} updApply_t;

// the installed file has these bytes
static qboolean Upd_SameFile( const char *path, const byte *data, int len )
{
	byte buf[65536];
	unsigned long crc = 0;
	size_t n, total = 0;
	FILE *fp = Sys_FOpen( path, "rb" );

	if ( !fp ) {
		return qfalse;
	}
	while ( ( n = fread( buf, 1, sizeof( buf ), fp ) ) > 0 ) {
		crc = Upd_Crc32( crc, buf, n );
		total += n;
	}
	fclose( fp );
	return total == ( size_t )len && crc == Upd_Crc32( 0, data, len );
}


static const char *Upd_WriteNew( void *ctx, const char *rel, unzFile zip, const unz_file_info *info )
{
	updApply_t *ap = ctx;
	char path[MAX_OSPATH];
	const char *err;
	byte *data;

	if ( !Q_stricmp( rel, UPD_META_FILE ) ) {
		ap->haveDesc = qtrue;
	}
	if ( !Q_stricmp( COM_GetExtension( rel ), "new" ) || !Q_stricmp( COM_GetExtension( rel ), "old" ) ) {
		return "the release has a file named like the ones an update uses";
	}
	if ( ( err = Upd_ReadZipFile( zip, info, &data ) ) != NULL ) {
		return err;
	}
	if ( !Q_stricmp( COM_GetExtension( rel ), "pk3" ) && ( info->uncompressed_size < 4 || memcmp( data, "PK\x03\x04", 4 ) ) ) {
		free( data );
		return "the release holds a pk3 that is not one";
	}
	if ( !Upd_PathIn( path, sizeof( path ), ap->dir, rel, qtrue ) ) {
		free( data );
		return "a file of the release has too long a path";
	}
	if ( Upd_SameFile( path, data, info->uncompressed_size ) ) {
		free( data );
		return NULL;
	}
	Q_strcat( path, sizeof( path ), ".new" );
	if ( !Upd_WriteFile( path, data, info->uncompressed_size ) ) {
		free( data );
		return "cannot write to the mod's folder (is it writable?)";
	}
	free( data );
	ap->rels[ap->count++] = CopyString( rel );
	return NULL;
}


/*
The written <path>.new take their places, all or none: the installed files step aside as .old first and come back if
one cannot (another copy of the game, or a server, still has it open). A start that stopped half way (the installed
file is gone, its .old is there) is mended first.
*/
static const char *Upd_SwapIn( updApply_t *ap )
{
	char to[MAX_OSPATH], old[MAX_OSPATH], nw[MAX_OSPATH];
	byte *stepped, *moved;
	const char *err = NULL;
	int i;

	stepped = Z_Malloc( ap->count + 1 );
	moved = Z_Malloc( ap->count + 1 );

	for ( i = 0; i < ap->count; i++ ) {
		Upd_PathIn( to, sizeof( to ), ap->dir, ap->rels[i], qfalse );
		Com_sprintf( old, sizeof( old ), "%s.old", to );
		if ( !Upd_Exists( to ) && Upd_Exists( old ) ) {
			rename( old, to );
		}
	}

	for ( i = 0; i < ap->count && !err; i++ ) {
		Upd_PathIn( to, sizeof( to ), ap->dir, ap->rels[i], qfalse );
		Com_sprintf( old, sizeof( old ), "%s.old", to );
		remove( old );
		errno = 0;
		stepped[i] = rename( to, old ) == 0;
		if ( !stepped[i] && errno != ENOENT ) {
			err = va( "%s is in use, the update waits for the next start", to );
		}
	}
	for ( i = 0; i < ap->count && !err; i++ ) {
		Upd_PathIn( to, sizeof( to ), ap->dir, ap->rels[i], qfalse );
		Com_sprintf( nw, sizeof( nw ), "%s.new", to );
		if ( rename( nw, to ) ) {
			err = va( "cannot put %s in place", to );
		} else {
			moved[i] = 1;
		}
	}

	for ( i = 0; i < ap->count; i++ ) {
		Upd_PathIn( to, sizeof( to ), ap->dir, ap->rels[i], qfalse );
		Com_sprintf( old, sizeof( old ), "%s.old", to );
		if ( err ) {
			if ( moved[i] ) {
				remove( to );
			}
			if ( stepped[i] ) {
				rename( old, to );
			}
		} else {
			remove( old );
		}
	}
	Z_Free( moved );
	Z_Free( stepped );
	return err;
}


// the stage's files and its folder, and the .meta folder above it when nothing else is in there (a folder is removed only
// when it is empty: a release.txt beside it stays)
static void Upd_RemoveStage( const char *stage )
{
	char path[MAX_OSPATH];

	Com_sprintf( path, sizeof( path ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_INFO );
	remove( path );
	Com_sprintf( path, sizeof( path ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_ZIP );
	remove( path );
	Upd_RemoveDir( stage );
	Upd_Folder( path, sizeof( path ), stage );
	Upd_RemoveDir( path );
}


// sha512 of a file, NULL if it cannot be read or is too large
static qboolean Upd_HashFile( const char *path, uint8_t *hash )
{
	crypto_sha512_ctx ctx;
	byte buf[65536];
	size_t n, total = 0;
	FILE *f = Sys_FOpen( path, "rb" );

	if ( !f ) {
		return qfalse;
	}
	crypto_sha512_init( &ctx );
	while ( ( n = fread( buf, 1, sizeof( buf ), f ) ) > 0 && total <= UPD_FILE_MAX ) {
		crypto_sha512_update( &ctx, buf, n );
		total += n;
	}
	fclose( f );
	crypto_sha512_final( &ctx, hash );
	return total <= UPD_FILE_MAX;
}


// NULL when the staged update went in; drop: the stage is of no use any more (otherwise it is tried at the next start)
static const char *Upd_ApplyStage( const char *base, const char *home, const char *stage, const char *game, qboolean *drop )
{
	static char err[MAX_OSPATH + 64];
	char text[UPD_TEXT_MAX], dir[MAX_OSPATH], path[MAX_OSPATH], key[16], value[160];
	char asset[64] = "", version[32] = "";
	uint8_t sig[64], hash[64];
	qboolean haveSig = qfalse;
	updRelease_t installed;
	updApply_t ap;
	const char *p, *token, *e;
	unzFile zip;
	int count, i;

	*drop = qtrue;

	// what was staged
	Com_sprintf( path, sizeof( path ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_INFO );
	if ( Upd_ReadSmall( path, text, sizeof( text ) ) < 0 ) {
		return "it is incomplete";
	}
	COM_BeginParseSession( UPD_STAGED_INFO );
	for ( p = text; ; ) {
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] ) {
			break;
		}
		Q_strncpyz( key, token, sizeof( key ) );
		Q_strncpyz( value, COM_ParseExt( &p, qfalse ), sizeof( value ) );
		SkipRestOfLine( &p );
		if ( !Q_stricmp( key, "asset" ) ) {
			Q_strncpyz( asset, value, sizeof( asset ) );
		} else if ( !Q_stricmp( key, "version" ) ) {
			Q_strncpyz( version, value, sizeof( version ) );
		} else if ( !Q_stricmp( key, "sig" ) ) {
			haveSig = Upd_HexDecode( sig, sizeof( sig ), value ) == 0;
		}
	}
	if ( !asset[0] || !version[0] || !haveSig ) {
		return "it is incomplete";
	}

	// checked again against what is installed: the keys there, a newer version
	if ( ( e = Upd_FindMod( base, home, game, dir, sizeof( dir ), text, sizeof( text ) ) ) != NULL ) {
		return e;
	}
	if ( ( e = Upd_ParseRelease( text, &installed ) ) != NULL ) {
		return va( UPD_META_FILE ": %s", e );
	}
	if ( Upd_CompareVersions( version, installed.version ) <= 0 ) {
		return va( "%s is not newer than the installed %s", version, installed.version );
	}
	Com_sprintf( path, sizeof( path ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_ZIP );
	if ( !Upd_HashFile( path, hash ) || !Upd_SignedBy( sig, ( const uint8_t (*)[32] )installed.keys, installed.numKeys, asset, version, hash ) ) {
		return "its signature does not match";
	}

	zip = unzOpen( path );
	if ( !zip ) {
		return "it is not a zip";
	}
	Com_Memset( &ap, 0, sizeof( ap ) );
	ap.dir = dir;
	ap.rels = Z_Malloc( ( UPD_MAX_MOD_FILES + 1 ) * sizeof( *ap.rels ) );
	e = Upd_EachModFile( zip, game, Upd_WriteNew, &ap, &count );
	unzClose( zip );
	if ( !e && !ap.haveDesc ) {
		e = "it has no " UPD_META_FILE;
	}
	if ( !e ) {
		*drop = qfalse;		// from here on a failure may pass (a file in use)
		e = Upd_SwapIn( &ap );
	}
	for ( i = 0; i < ap.count; i++ ) {
		if ( e && Upd_PathIn( path, sizeof( path ), dir, ap.rels[i], qfalse ) ) {
			Q_strcat( path, sizeof( path ), ".new" );
			remove( path );
		}
		Z_Free( ap.rels[i] );
	}
	Z_Free( ap.rels );
	if ( e ) {
		Q_strncpyz( err, e, sizeof( err ) );
		return err;
	}
	Com_Printf( S_COLOR_GREEN "mod update: %s %s is installed in %s (%i files)\n", game, version, dir, ap.count );
	return NULL;
}


/*
Puts in place what mod updates staged (CL_Update's Upd_InstallMod) in <home path>/<mod>/.meta/staging/, for every mod
folder that has one. Called once, at the first start, before the file system opens any pk3.
*/
void CL_Update_ApplyStaged( const char *basePath, const char *homePath )
{
	char stage[MAX_OSPATH], zip[MAX_OSPATH], info[MAX_OSPATH];
	char **list;
	const char *err;
	qboolean drop;
	int i, n;

	if ( !homePath[0] ) {
		homePath = basePath;
	}
	list = Sys_ListFiles( homePath, "/", NULL, &n, qfalse );
	for ( i = 0; i < n; i++ ) {
		if ( !list[i][0] || FS_InvalidGameDir( list[i] ) ) {
			continue;
		}
		Com_sprintf( stage, sizeof( stage ), "%s%c%s%c%s%c%s", homePath, PATH_SEP, list[i], PATH_SEP, FS_META_DIR, PATH_SEP, UPD_STAGING );
		Com_sprintf( zip, sizeof( zip ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_ZIP );
		Com_sprintf( info, sizeof( info ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_INFO );
		if ( !Upd_Exists( zip ) && !Upd_Exists( info ) ) {
			continue;		// nothing waits for this one
		}
		err = Upd_ApplyStage( basePath, homePath, stage, list[i], &drop );
		if ( !err || drop ) {
			Upd_RemoveStage( stage );
		}
		if ( err ) {
			Com_Printf( S_COLOR_YELLOW "mod update of %s: %s%s\n", list[i], err, drop ? ", dropped" : "" );
		}
	}
	if ( list ) {
		Sys_FreeFileList( list );
	}
}


#ifdef USE_CURL

#define UPD_API_MAX			( 1024 * 1024 )
#define UPD_SIG_MAX			1024
#define UPD_MAX_FILES		32

// the zip of the release for this build and the folder in it, as build.yml packs them
#if defined( _WIN32 ) && defined( _MSC_VER )
	#if defined( _M_ARM64 )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"windows-msvc-arm64/"
	#elif defined( _M_X64 )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"windows-msvc-x86_64/"
	#elif defined( _M_IX86 )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"windows-msvc-x86/"
	#endif
#elif defined( _WIN32 )
	#if defined( __x86_64__ )
		#define UPD_ENGINE_ZIP	"oDFe-windows-x86_64.zip"
		#define UPD_ENGINE_DIR	""
	#elif defined( __i386__ )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"windows-mingw-x86/"
	#endif
#elif defined( __APPLE__ )
	#if defined( __aarch64__ ) || defined( __arm64__ )
		#define UPD_ENGINE_ZIP	"oDFe-macos-aarch64.zip"
		#define UPD_ENGINE_DIR	""
	#elif defined( __x86_64__ )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"macos-x86_64/"
	#endif
#elif defined( __linux__ )
	#if defined( __x86_64__ )
		#define UPD_ENGINE_ZIP	"oDFe-linux-x86_64.zip"
		#define UPD_ENGINE_DIR	""
	#elif defined( __aarch64__ )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"linux-arm64/"
	#elif defined( __i386__ )
		#define UPD_ENGINE_ZIP	"oDFe-other.zip"
		#define UPD_ENGINE_DIR	"linux-x86/"
	#endif
#endif

typedef enum {
	STAGE_NONE,
	STAGE_LIST,
	STAGE_SIG,
	STAGE_FILE,
	STAGE_VERIFY		// downloaded, checked and installed once no game runs (it takes a moment)
} updStage_t;

typedef enum {
	US_NONE,
	US_CHECKING,
	US_UPTODATE,
	US_AVAILABLE,
	US_DOWNLOADING,
	US_READY,
	US_ERROR,
	US_CHECKFAILED,
	US_UNSUPPORTED
} updStatus_t;

static const char *const updStatusNames[] = {
	"", "checking", "uptodate", "available", "downloading", "ready", "error", "checkfailed", "unsupported"
};

typedef struct updJob_s {
	const char	*what;				// for messages
	const char	*prefix;			// of the cvars
	const char	*( *prepare )( struct updJob_s *u );	// before a check: what to look for, or why it cannot
	const char	*( *install )( struct updJob_s *u );	// the verified download in u->buf: NULL, or why it failed

	download_t	dl;					// only its function table is used
	qboolean	libLoaded;
	CURL		*easy;
	CURLM		*multi;
	updStage_t	stage;
	byte		*buf;
	size_t		len, cap, max;
	qboolean	overflow;
	double		dlTotal, dlNow;
	int			pct;
	qboolean	silent;				// a check: a failure is not an error for the player
	updStatus_t	status;				// what PREFIX_state shows: a VM may set that cvar, not this

	// what the check was for and what it found
	char		repo[128];
	char		assetPattern[64];	// %s: the version
	char		asset[64];
	char		version[32];		// installed
	char		tag[40];
	char		latest[32];			// the tag without its 'v'
	uint8_t		keys[UPD_MAX_KEYS][32];
	int			numKeys;
	uint8_t		sig[64];
	char		gameDir[MAX_OSPATH];	// mod: the game folder the check was for
	qboolean	newer;				// latest is newer than version

	cvar_t		*check, *repoVar;
} updJob_t;

static updJob_t	updMod, updEngine;
static updJob_t	*const updJobs[] = { &updMod, &updEngine };
#define NUM_JOBS ARRAY_LEN( updJobs )


// letters, digits and - _ . + only (file names, owner/name halves)
static qboolean Upd_SafeName( const char *s, int max )
{
	int n = 0;

	if ( !*s || *s == '.' ) {
		return qfalse;
	}
	for ( ; *s; s++, n++ ) {
		if ( n >= max || !( Q_isalpha( *s ) || ( *s >= '0' && *s <= '9' ) || *s == '-' || *s == '_' || *s == '.' || *s == '+' ) ) {
			return qfalse;
		}
	}
	return qtrue;
}


static qboolean Upd_SafeRepo( const char *repo )
{
	char owner[64];
	const char *slash = strchr( repo, '/' );

	if ( !slash || slash - repo >= (int)sizeof( owner ) ) {
		return qfalse;
	}
	Q_strncpyz( owner, repo, slash - repo + 1 );
	return Upd_SafeName( owner, 63 ) && Upd_SafeName( slash + 1, 63 );
}


static void Upd_SetState( updJob_t *u, updStatus_t status )
{
	u->status = status;
	Cvar_Set( va( "%s_state", u->prefix ), updStatusNames[status] );
}


static void Upd_SetProgress( updJob_t *u, int pct )
{
	if ( pct != u->pct ) {
		u->pct = pct;
		Cvar_SetIntegerValue( va( "%s_progress", u->prefix ), pct );
	}
}


/*
=======================================================================

GITHUB'S LIST OF RELEASES

Only the keys of the array's objects are read, what is nested deeper is skipped.

=======================================================================
*/

static const char *Json_Ws( const char *p )
{
	while ( *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ) {
		p++;
	}
	return p;
}


// past the string at p, NULL if it is not one; out (when given) gets it, escapes as the character after '\', "" if too long
static const char *Json_String( const char *p, char *out, int size )
{
	int n = 0;

	if ( *p != '"' ) {
		return NULL;
	}
	for ( p++; *p && *p != '"'; ) {
		char c = *p++;
		if ( c == '\\' ) {
			if ( !*p ) {
				return NULL;
			}
			c = *p++;
		}
		if ( out ) {
			if ( n < size - 1 ) {
				out[n++] = c;
			} else {
				n = size;
			}
		}
	}
	if ( !*p ) {
		return NULL;
	}
	if ( out ) {
		out[n < size ? n : 0] = '\0';
	}
	return p + 1;
}


// past the value at p, NULL if it is broken
static const char *Json_Skip( const char *p )
{
	int depth = 0;

	do {
		p = Json_Ws( p );
		if ( *p == '"' ) {
			if ( !( p = Json_String( p, NULL, 0 ) ) ) {
				return NULL;
			}
		} else if ( *p == '{' || *p == '[' ) {
			depth++;
			p++;
		} else if ( *p == '}' || *p == ']' ) {
			if ( !depth-- ) {
				return NULL;
			}
			p++;
		} else if ( *p == '\0' ) {
			return NULL;
		} else if ( !depth ) {
			while ( *p && !strchr( ",}] \t\r\n", *p ) ) {
				p++;
			}
			return p;
		} else {
			p++;
		}
	} while ( depth > 0 );
	return p;
}


// the highest version tag of the releases that are neither drafts nor pre-releases
static qboolean Upd_NewestRelease( const char *json, char *bestTag, int size )
{
	char key[32], tag[40];
	qboolean skip, found = qfalse;
	const char *p = Json_Ws( json );

	if ( *p++ != '[' ) {
		return qfalse;
	}
	for ( ;; ) {
		p = Json_Ws( p );
		if ( *p == ']' ) {
			break;
		}
		if ( *p++ != '{' ) {
			return qfalse;
		}
		tag[0] = '\0';
		skip = qfalse;
		for ( ;; ) {
			p = Json_Ws( p );
			if ( *p == '}' ) {
				p++;
				break;
			}
			if ( !( p = Json_String( p, key, sizeof( key ) ) ) ) {
				return qfalse;
			}
			p = Json_Ws( p );
			if ( *p++ != ':' ) {
				return qfalse;
			}
			p = Json_Ws( p );
			if ( !strcmp( key, "tag_name" ) && *p == '"' ) {
				p = Json_String( p, tag, sizeof( tag ) );
			} else {
				if ( ( !strcmp( key, "draft" ) || !strcmp( key, "prerelease" ) ) && !strncmp( p, "true", 4 ) ) {
					skip = qtrue;
				}
				p = Json_Skip( p );
			}
			if ( !p ) {
				return qfalse;
			}
			p = Json_Ws( p );
			if ( *p == ',' ) {
				p++;
			}
		}
		if ( !skip && strlen( tag ) < 32 && Upd_CompareVersions( tag, "0" ) > 0 && ( !found || Upd_CompareVersions( tag, bestTag ) > 0 ) ) {
			Q_strncpyz( bestTag, tag, size );
			found = qtrue;
		}
		p = Json_Ws( p );
		if ( *p == ',' ) {
			p++;
		}
	}
	return found;
}


/*
=======================================================================

DOWNLOADS

=======================================================================
*/

static void Upd_CloseHandles( updJob_t *u )
{
	if ( u->multi ) {
		if ( u->easy ) {
			u->dl.func.multi_remove_handle( u->multi, u->easy );
		}
		u->dl.func.multi_cleanup( u->multi );
		u->multi = NULL;
	}
	if ( u->easy ) {
		u->dl.func.easy_cleanup( u->easy );
		u->easy = NULL;
	}
	free( u->buf );
	u->buf = NULL;
	u->len = u->cap = 0;
	u->overflow = qfalse;
	u->stage = STAGE_NONE;
}


static void Upd_Release( updJob_t *u )
{
	Upd_CloseHandles( u );
	if ( u->libLoaded ) {
		Com_DL_Done( &u->dl );
		u->libLoaded = qfalse;
	}
}


static void Upd_Fail( updJob_t *u, const char *msg )
{
	Com_Printf( S_COLOR_RED "%s update: %s\n", u->what, msg );
	Cvar_Set( va( "%s_error", u->prefix ), msg );
	Upd_SetState( u, u->silent ? US_CHECKFAILED : US_ERROR );
	Upd_Release( u );
}


static size_t Upd_Write( void *ptr, size_t size, size_t nmemb, void *userdata )
{
	updJob_t *u = userdata;
	size_t n = size * nmemb;

	if ( n > u->max || u->len > u->max - n ) {
		u->overflow = qtrue;
		return 0;
	}
	if ( u->len + n + 1 > u->cap ) {
		size_t cap = u->cap ? u->cap : 16384;
		byte *nb;
		while ( cap < u->len + n + 1 ) {
			cap *= 2;
		}
		nb = realloc( u->buf, cap );
		if ( !nb ) {
			u->overflow = qtrue;
			return 0;
		}
		u->buf = nb;
		u->cap = cap;
	}
	memcpy( u->buf + u->len, ptr, n );
	u->len += n;
	u->buf[u->len] = '\0';
	return n;
}


#if CURL_AT_LEAST_VERSION(7, 32, 0)
static int Upd_Progress( void *data, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow )
#else
static int Upd_Progress( void *data, double dltotal, double dlnow, double ultotal, double ulnow )
#endif
{
	updJob_t *u = data;

	( void )ultotal; ( void )ulnow;
	u->dlTotal = ( double )dltotal;
	u->dlNow = ( double )dlnow;
	return 0;
}


static qboolean Upd_Start( updJob_t *u, updStage_t stage, const char *url, size_t max, long timeout )
{
	CURLcode https, redirects;

	if ( !u->libLoaded ) {
		if ( !Com_DL_Init( &u->dl ) ) {
			Upd_Fail( u, "libcurl is not available" );
			return qfalse;
		}
		u->libLoaded = qtrue;
	}

	Upd_CloseHandles( u );
	u->stage = stage;
	u->max = max;
	u->dlTotal = u->dlNow = 0;

	u->easy = u->dl.func.easy_init();
	if ( !u->easy ) {
		Upd_Fail( u, "cannot start the download" );
		return qfalse;
	}

	// https only, also after a redirect; a libcurl that cannot be held to it is not used
#if CURL_AT_LEAST_VERSION(7, 85, 0)
	https = u->dl.func.easy_setopt( u->easy, CURLOPT_PROTOCOLS_STR, "https" );
	redirects = u->dl.func.easy_setopt( u->easy, CURLOPT_REDIR_PROTOCOLS_STR, "https" );
	if ( https != CURLE_OK || redirects != CURLE_OK ) {
		// a libcurl older than the headers (a system one, loaded at run time): the options of before 7.85
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
		https = u->dl.func.easy_setopt( u->easy, CURLOPT_PROTOCOLS, ( long )CURLPROTO_HTTPS );
		redirects = u->dl.func.easy_setopt( u->easy, CURLOPT_REDIR_PROTOCOLS, ( long )CURLPROTO_HTTPS );
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
	}
#else
	https = u->dl.func.easy_setopt( u->easy, CURLOPT_PROTOCOLS, ( long )CURLPROTO_HTTPS );
	redirects = u->dl.func.easy_setopt( u->easy, CURLOPT_REDIR_PROTOCOLS, ( long )CURLPROTO_HTTPS );
#endif
	if ( https != CURLE_OK || redirects != CURLE_OK ) {
		Upd_Fail( u, "this libcurl cannot be limited to https" );
		return qfalse;
	}

	u->dl.func.easy_setopt( u->easy, CURLOPT_URL, url );
	u->dl.func.easy_setopt( u->easy, CURLOPT_USERAGENT, "oDFe-updater/" ODFE_VERSION_STRING );
	u->dl.func.easy_setopt( u->easy, CURLOPT_WRITEFUNCTION, Upd_Write );
	u->dl.func.easy_setopt( u->easy, CURLOPT_WRITEDATA, u );
	u->dl.func.easy_setopt( u->easy, CURLOPT_NOPROGRESS, 0L );
#if CURL_AT_LEAST_VERSION(7, 32, 0)
	u->dl.func.easy_setopt( u->easy, CURLOPT_XFERINFOFUNCTION, Upd_Progress );
	u->dl.func.easy_setopt( u->easy, CURLOPT_XFERINFODATA, u );
#else
	u->dl.func.easy_setopt( u->easy, CURLOPT_PROGRESSFUNCTION, Upd_Progress );
	u->dl.func.easy_setopt( u->easy, CURLOPT_PROGRESSDATA, u );
#endif
	u->dl.func.easy_setopt( u->easy, CURLOPT_FAILONERROR, 1L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_FOLLOWLOCATION, 1L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_MAXREDIRS, 5L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_NOSIGNAL, 1L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_CONNECTTIMEOUT, 10L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_LOW_SPEED_LIMIT, 1L );
	u->dl.func.easy_setopt( u->easy, CURLOPT_LOW_SPEED_TIME, 30L );
	if ( timeout ) {
		u->dl.func.easy_setopt( u->easy, CURLOPT_TIMEOUT, timeout );
	}

	u->multi = u->dl.func.multi_init();
	if ( !u->multi || u->dl.func.multi_add_handle( u->multi, u->easy ) != CURLM_OK ) {
		Upd_Fail( u, "cannot start the download" );
		return qfalse;
	}
	return qtrue;
}


static void Upd_StartFile( updJob_t *u, qboolean sig )
{
	char url[MAX_OSPATH];

	Com_sprintf( url, sizeof( url ), "https://github.com/%s/releases/download/%s/%s%s", u->repo, u->tag, u->asset, sig ? ".sig" : "" );
	if ( sig ) {
		Upd_Start( u, STAGE_SIG, url, UPD_SIG_MAX, 20 );
	} else {
		Upd_Start( u, STAGE_FILE, url, UPD_FILE_MAX, 0 );
	}
}


static void Upd_FinishList( updJob_t *u )
{
	char *s;

	if ( !Upd_NewestRelease( ( const char * )u->buf, u->tag, sizeof( u->tag ) ) ) {
		Upd_Fail( u, "the repository has no release with a version tag" );
		return;
	}
	Q_strncpyz( u->latest, u->tag[0] == 'v' || u->tag[0] == 'V' ? u->tag + 1 : u->tag, sizeof( u->latest ) );

	// the file of that release
	Q_strncpyz( u->asset, u->assetPattern, sizeof( u->asset ) );
	if ( ( s = strstr( u->assetPattern, "%s" ) ) != NULL ) {
		Com_sprintf( u->asset, sizeof( u->asset ), "%.*s%s%s", (int)( s - u->assetPattern ), u->assetPattern, u->latest, s + 2 );
	}
	if ( !Upd_SafeName( u->asset, sizeof( u->asset ) - 6 ) ) {
		Upd_Fail( u, "bad release file name" );
		return;
	}

	Cvar_Set( va( "%s_latest", u->prefix ), u->latest );
	Upd_Release( u );

	u->newer = Upd_CompareVersions( u->latest, u->version ) > 0;
	if ( u->newer ) {
		Com_Printf( "%s update: %s is available (installed %s)\n", u->what, u->latest, u->version );
		Upd_SetState( u, US_AVAILABLE );
	} else {
		Com_Printf( "%s update: %s is the latest\n", u->what, u->version );
		Upd_SetState( u, US_UPTODATE );
	}
}


static void Upd_FinishSig( updJob_t *u )
{
	const char *p = Json_Ws( ( const char * )u->buf );

	if ( Upd_HexDecode( u->sig, sizeof( u->sig ), p ) ) {
		Upd_Fail( u, "the release's signature file is broken" );
		return;
	}
	Upd_StartFile( u, qfalse );
}


static void Upd_FinishFile( updJob_t *u )
{
	uint8_t hash[64];
	const char *err;

	crypto_sha512( hash, u->buf, u->len );
	if ( !Upd_SignedBy( u->sig, ( const uint8_t (*)[32] )u->keys, u->numKeys, u->asset, u->latest, hash ) ) {
		Upd_Fail( u, "the signature does not match, nothing was installed" );
		return;
	}
	if ( Upd_CompareVersions( u->latest, u->version ) <= 0 ) {
		Upd_Fail( u, "the release is not newer than what is installed" );
		return;
	}

	err = u->install( u );
	if ( err ) {
		Upd_Fail( u, err );
		return;
	}
	Upd_Release( u );
	Upd_SetProgress( u, 100 );
	Upd_SetState( u, US_READY );
}


// a game, a demo or a connection runs: a download is checked and installed after it (that may take a moment)
static qboolean Upd_InGame( void )
{
	return cls.state > CA_DISCONNECTED && cls.state != CA_CINEMATIC;
}


static void Upd_Frame( updJob_t *u )
{
	CURLMcode res = CURLM_OK;
	CURLMsg *msg;
	CURLcode result;
	long code = 0;
	int running, left, i;

	if ( !u->multi ) {
		return;
	}
	if ( u->stage == STAGE_VERIFY ) {
		if ( !Upd_InGame() ) {
			Upd_FinishFile( u );
		}
		return;
	}
	for ( i = 0; i < 16; i++ ) {
		res = u->dl.func.multi_perform( u->multi, &running );
		if ( res != CURLM_CALL_MULTI_PERFORM ) {
			break;
		}
	}
	if ( res != CURLM_OK && res != CURLM_CALL_MULTI_PERFORM ) {
		Upd_Fail( u, "network error" );
		return;
	}
	if ( u->stage == STAGE_FILE && u->dlTotal > 0 ) {
		Upd_SetProgress( u, ( int )( u->dlNow * 99.0 / u->dlTotal ) );
	}

	msg = u->dl.func.multi_info_read( u->multi, &left );
	if ( !msg || msg->msg != CURLMSG_DONE ) {
		return;
	}
	result = msg->data.result;
	u->dl.func.easy_getinfo( msg->easy_handle, CURLINFO_RESPONSE_CODE, &code );

	if ( result != CURLE_OK ) {
		char text[128];
		if ( u->overflow ) {
			Q_strncpyz( text, "the download is too large", sizeof( text ) );
		} else if ( code == 404 && u->stage == STAGE_LIST ) {
			Q_strncpyz( text, "no such repository (or it is private)", sizeof( text ) );
		} else if ( code == 404 && u->stage == STAGE_SIG ) {
			Q_strncpyz( text, "the release is not signed", sizeof( text ) );
		} else if ( code == 403 && u->stage == STAGE_LIST ) {
			Q_strncpyz( text, "GitHub refused (too many checks this hour?)", sizeof( text ) );
		} else if ( code ) {
			Com_sprintf( text, sizeof( text ), "the server answered %ld", code );
		} else {
			Q_strncpyz( text, u->dl.func.easy_strerror( result ), sizeof( text ) );
		}
		Upd_Fail( u, text );
		return;
	}

	// an empty answer: libcurl never called Upd_Write()
	if ( !u->buf ) {
		Upd_Fail( u, "the server sent nothing" );
		return;
	}

	switch ( u->stage ) {
		case STAGE_LIST: Upd_FinishList( u ); break;
		case STAGE_SIG: Upd_FinishSig( u ); break;
		case STAGE_FILE:
			u->stage = STAGE_VERIFY;
			if ( !Upd_InGame() ) {
				Upd_FinishFile( u );
			}
			break;
		default: Upd_Release( u ); break;
	}
}


static void Upd_Check( updJob_t *u, qboolean autoCheck )
{
	char url[MAX_OSPATH];
	const char *err;

	if ( autoCheck && !u->check->integer ) {
		return;
	}
	if ( u->stage != STAGE_NONE || u->status == US_READY ) {
		return;
	}
	u->silent = qtrue;
	u->newer = qfalse;
	Cvar_Set( va( "%s_error", u->prefix ), "" );
	Cvar_Set( va( "%s_latest", u->prefix ), "" );

	err = u->prepare( u );
	if ( err ) {
		Cvar_Set( va( "%s_error", u->prefix ), err );
		Upd_SetState( u, US_UNSUPPORTED );
		return;
	}
	if ( !Upd_SafeRepo( u->repo ) ) {
		Upd_Fail( u, va( "bad repository name \"%s\" (owner/name)", u->repo ) );
		return;
	}

	Com_Printf( "%s update: looking at github.com/%s\n", u->what, u->repo );
	Com_sprintf( url, sizeof( url ), "https://api.github.com/repos/%s/releases?per_page=30", u->repo );
	Upd_SetState( u, US_CHECKING );
	Upd_Start( u, STAGE_LIST, url, UPD_API_MAX, 20 );
}


static void Upd_Update( updJob_t *u )
{
	if ( u->stage != STAGE_NONE ) {
		return;
	}
	if ( !u->newer || ( u->status != US_AVAILABLE && u->status != US_ERROR ) ) {
		Com_Printf( "%s update: nothing to download, check first\n", u->what );
		return;
	}
	u->silent = qfalse;
	if ( !u->numKeys ) {
		Upd_Fail( u, "this build has no key to check updates with" );
		return;
	}
	u->pct = -1;
	Upd_SetProgress( u, 0 );
	Cvar_Set( va( "%s_error", u->prefix ), "" );
	Upd_SetState( u, US_DOWNLOADING );
	Upd_StartFile( u, qtrue );
}


/*
=======================================================================

THE ENGINE

=======================================================================
*/

static const char *Upd_PrepareEngine( updJob_t *u )
{
#ifndef UPD_ENGINE_ZIP
	return "no release is built for this system";
#else
	Q_strncpyz( u->repo, u->repoVar->string, sizeof( u->repo ) );
	Q_strncpyz( u->assetPattern, UPD_ENGINE_ZIP, sizeof( u->assetPattern ) );
	Q_strncpyz( u->version, ODFE_VERSION_STRING, sizeof( u->version ) );
	u->numKeys = 0;
	if ( Upd_KeyFromHex( u->keys[u->numKeys], ODFE_UPDATE_KEY ) ) {
		u->numKeys++;
	}
	if ( Upd_KeyFromHex( u->keys[u->numKeys], ODFE_RECOVERY_KEY ) ) {
		u->numKeys++;
	}
	return NULL;
#endif
}


// the folder of the running executable (not the working folder: on macOS Sys_Pwd() is that)
static const char *Upd_ExeDir( void )
{
	static char dir[MAX_OSPATH];
	const char *exe = Sys_ExePath();

	if ( !dir[0] ) {
		if ( strchr( exe, '/' ) || strchr( exe, '\\' ) ) {
			Upd_Folder( dir, sizeof( dir ), exe );
		} else {
			Q_strncpyz( dir, Sys_Pwd(), sizeof( dir ) );	// started by a bare name (a debug build on Unix)
		}
	}
	return dir;
}


// the running executable's file name
static const char *Upd_ExeName( void )
{
	const char *exe = Sys_ExePath(), *a = strrchr( exe, '/' ), *b = strrchr( exe, '\\' );

	if ( b > a ) {
		a = b;
	}
	return a ? a + 1 : exe;
}


// next to the running executable
static void Upd_ExePath( char *out, int size, const char *name, const char *ext )
{
	Com_sprintf( out, size, "%s%c%s%s", Upd_ExeDir(), PATH_SEP, name, ext );
}


// the files of the last engine update, a name a line: what Upd_CleanupEngine() may tidy up
#define UPD_ENGINE_LIST		"oDFe-update.old"
#define UPD_ENGINE_TMPZIP	"oDFe-update.zip"

typedef struct {
	char	name[MAX_QPATH];
	byte	*data;
	int		len;
} updFile_t;


static void Upd_FreeFiles( updFile_t *files, int count )
{
	while ( count-- > 0 ) {
		free( files[count].data );
	}
}


#ifdef UPD_ENGINE_ZIP
// any file of the release, but not one of the names the update itself uses beside it
static qboolean Upd_EngineFile( const char *name )
{
	const char *ext = COM_GetExtension( name );

	return Q_stricmp( ext, "old" ) && Q_stricmp( ext, "new" ) && Q_stricmp( ext, "tmp" ) && Q_stricmp( name, UPD_ENGINE_LIST )
		&& Q_stricmp( name, UPD_ENGINE_TMPZIP );
}


#ifndef _WIN32
// a program or a library for this system: made executable
static qboolean Upd_IsExecutable( const byte *data, int len )
{
#if defined( __APPLE__ )
	return len >= 4 && ( !memcmp( data, "\xcf\xfa\xed\xfe", 4 ) || !memcmp( data, "\xca\xfe\xba\xbe", 4 ) );
#else
	return len >= 4 && !memcmp( data, "\x7f" "ELF", 4 );
#endif
}
#endif


// the zip in memory, through a file (the zip reader of the engine reads files)
static unzFile Upd_OpenZip( const char *tmpPath, const void *data, size_t len )
{
	unzFile zip;

	if ( !Upd_WriteFile( tmpPath, data, len ) ) {
		return NULL;
	}
	zip = unzOpen( tmpPath );
	if ( !zip ) {
		remove( tmpPath );
	}
	return zip;
}


/*
Adds to files[*count] the files of the zip in folder (a prefix ending in '/', "" for the top) whose names pass want().
On a failure what was added is freed again and *err says why.
*/
static qboolean Upd_ZipFiles( unzFile zip, const char *folder, qboolean ( *want )( const char *name ), updFile_t *files, int *count, const char **err )
{
	int first = *count, rc, folderLen = (int)strlen( folder );

	for ( rc = unzGoToFirstFile( zip ); rc == UNZ_OK && !*err; rc = unzGoToNextFile( zip ) ) {
		unz_file_info info;
		char path[256], *name, *s;
		updFile_t *f;

		if ( unzGetCurrentFileInfo( zip, &info, path, sizeof( path ), NULL, 0, NULL, 0 ) != UNZ_OK ) {
			*err = "damaged zip";
			break;
		}
		if ( info.size_filename >= sizeof( path ) ) {
			continue;
		}
		for ( s = path; *s; s++ ) {
			if ( *s == '\\' ) {
				*s = '/';
			}
		}
		if ( Q_stricmpn( path, folder, folderLen ) ) {
			continue;
		}
		name = path + folderLen;
		if ( !*name || strchr( name, '/' ) || !Upd_SafeName( name, MAX_QPATH - 8 ) || !want( name ) ) {
			continue;
		}
		if ( *count == UPD_MAX_FILES || info.uncompressed_size > UPD_FILE_MAX ) {
			*err = "unexpected content of the zip";
			break;
		}
		f = &files[*count];
		if ( ( *err = Upd_ReadZipFile( zip, &info, &f->data ) ) != NULL ) {
			break;
		}
		Q_strncpyz( f->name, name, sizeof( f->name ) );
		f->len = info.uncompressed_size;
		( *count )++;
	}
	if ( *err ) {
		Upd_FreeFiles( files + first, *count - first );
		*count = first;
		return qfalse;
	}
	return qtrue;
}
#endif


/*
Every file of the release for this build (UPD_ENGINE_DIR of UPD_ENGINE_ZIP, not its folders) goes next to the running
executable, as unpacking it there would; it has to hold a file of the running one's name. A running executable cannot be
overwritten on Windows but it can be renamed: each old file becomes <name>.old, the new one takes its name. If one of
them fails, all go back to how they were. The names are listed (UPD_ENGINE_LIST) before anything moves, so that
Upd_CleanupEngine() can tidy up after the next start, also after one that stopped half way.
*/
static const char *Upd_InstallEngine( updJob_t *u )
{
#ifndef UPD_ENGINE_ZIP
	return "no release is built for this system";
#else
	updFile_t files[UPD_MAX_FILES];
	qboolean hadOld[UPD_MAX_FILES];
	char path[MAX_OSPATH], old[MAX_OSPATH], nw[MAX_OSPATH];
	const char *err = NULL;
	int count = 0, swapped = 0, i;
	unzFile zip;
	FILE *f;

	Upd_ExePath( path, sizeof( path ), UPD_ENGINE_TMPZIP, "" );
	zip = Upd_OpenZip( path, u->buf, u->len );
	if ( !zip ) {
		return "cannot write next to the executable (is the folder writable?)";
	}
	Upd_ZipFiles( zip, UPD_ENGINE_DIR, Upd_EngineFile, files, &count, &err );
	unzClose( zip );
	remove( path );
	if ( err ) {
		return err;
	}
	for ( i = 0; i < count; i++ ) {
#ifdef _WIN32
		if ( !Q_stricmp( files[i].name, Upd_ExeName() ) ) {
#else
		if ( !strcmp( files[i].name, Upd_ExeName() ) ) {
#endif
			break;
		}
	}
	if ( i == count ) {
		Upd_FreeFiles( files, count );
		return va( "the release has no %s for this system", Upd_ExeName() );
	}

	// what is about to change, added to what an earlier update may have left
	Upd_ExePath( path, sizeof( path ), UPD_ENGINE_LIST, "" );
	if ( ( f = Sys_FOpen( path, "ab" ) ) == NULL ) {
		Upd_FreeFiles( files, count );
		return "cannot write next to the executable (is the folder writable?)";
	}
	for ( i = 0; i < count; i++ ) {
		fprintf( f, "%s\n", files[i].name );
	}
	if ( fclose( f ) ) {
		Upd_FreeFiles( files, count );
		return "cannot write next to the executable (is the folder writable?)";
	}

	// every file is written as <name>.new first
	for ( i = 0; i < count && !err; i++ ) {
		Upd_ExePath( nw, sizeof( nw ), files[i].name, ".new" );
		if ( !Upd_WriteFile( nw, files[i].data, files[i].len ) ) {
			err = "cannot write next to the executable (is the folder writable?)";
		}
#ifndef _WIN32
		else if ( Upd_IsExecutable( files[i].data, files[i].len ) ) {
			chmod( nw, 0755 );
		}
#endif
	}

	// the old files move aside, the new ones take their names
	for ( i = 0; i < count && !err; i++ ) {
		Upd_ExePath( path, sizeof( path ), files[i].name, "" );
		Upd_ExePath( old, sizeof( old ), files[i].name, ".old" );
		Upd_ExePath( nw, sizeof( nw ), files[i].name, ".new" );
		remove( old );
		errno = 0;
		hadOld[i] = rename( path, old ) == 0;
		if ( !hadOld[i] && errno != ENOENT ) {
			err = "cannot rename the running executable (close other copies of the game)";
		} else if ( rename( nw, path ) ) {
			err = "cannot put the new file in place";
			if ( hadOld[i] ) {
				rename( old, path );
			}
		} else {
			swapped++;
		}
	}

	if ( err ) {
		for ( i = 0; i < swapped; i++ ) {
			Upd_ExePath( path, sizeof( path ), files[i].name, "" );
			Upd_ExePath( old, sizeof( old ), files[i].name, ".old" );
			remove( path );
			if ( hadOld[i] ) {
				rename( old, path );
			}
		}
		for ( i = 0; i < count; i++ ) {
			Upd_ExePath( nw, sizeof( nw ), files[i].name, ".new" );
			remove( nw );
		}
	} else {
		Com_Printf( S_COLOR_GREEN "engine update: %s is installed, restart the game to use it\n", u->latest );
	}
	Upd_FreeFiles( files, count );
	return err;
#endif
}


/*
=======================================================================

THE MOD

=======================================================================
*/

// .meta/release.txt of the running mod
static const char *Upd_PrepareMod( updJob_t *u )
{
	static char err[MAX_OSPATH * 2 + 96];
	char text[UPD_TEXT_MAX], dir[MAX_OSPATH];
	updRelease_t r;
	const char *e;

	u->repo[0] = u->assetPattern[0] = u->version[0] = '\0';
	u->numKeys = 0;
	Q_strncpyz( u->gameDir, FS_GetCurrentGameDir(), sizeof( u->gameDir ) );
	Cvar_Set( "mod_update_version", "" );

	e = Upd_FindMod( Cvar_VariableString( "fs_basepath" ), Cvar_VariableString( "fs_homepath" ), u->gameDir, dir, sizeof( dir ), text, sizeof( text ) );
	if ( e ) {
		return e;
	}
	if ( ( e = Upd_ParseRelease( text, &r ) ) != NULL ) {
		Com_sprintf( err, sizeof( err ), UPD_META_FILE ": %s", e );
		return err;
	}
	Q_strncpyz( u->version, r.version, sizeof( u->version ) );
	Q_strncpyz( u->assetPattern, r.assetPattern, sizeof( u->assetPattern ) );
	Q_strncpyz( u->repo, u->repoVar->string[0] ? u->repoVar->string : r.repo, sizeof( u->repo ) );
	memcpy( u->keys, r.keys, sizeof( u->keys ) );
	u->numKeys = r.numKeys;
	Cvar_Set( "mod_update_version", u->version );
	if ( !u->repo[0] ) {
		return UPD_META_FILE " has no repo";
	}
	return NULL;
}


/*
The verified release waits in <home path>/<mod>/.meta/staging/: the zip, and the asset, version and
signature it was checked with (written last: without it the stage is not complete). CL_Update_ApplyStaged() puts it in
place at the next start, after checking it again. Before that it has to hold .meta/release.txt of its version and no
program or library, so that what cannot go in is said now.
*/
static const char *Upd_InstallMod( updJob_t *u )
{
	char stage[MAX_OSPATH], path[MAX_OSPATH], info[512], hex[129];
	const char *home = Cvar_VariableString( "fs_homepath" ), *err;

	if ( Q_stricmp( u->gameDir, FS_GetCurrentGameDir() ) ) {
		return "another mod runs now, check again";
	}
	if ( !home[0] ) {
		home = Cvar_VariableString( "fs_basepath" );
	}
	Com_sprintf( stage, sizeof( stage ), "%s%c%s%c%s%c%s", home, PATH_SEP, u->gameDir, PATH_SEP, FS_META_DIR, PATH_SEP, UPD_STAGING );
	Upd_RemoveStage( stage );
	// the folders of the stage are made on the way
	if ( !Upd_PathIn( path, sizeof( path ), home, va( "%s/" FS_META_DIR "/" UPD_STAGING "/" UPD_STAGED_ZIP, u->gameDir ), qtrue )
		|| !Upd_WriteFile( path, u->buf, u->len ) ) {
		return "cannot write below the home folder (is it writable?)";
	}
	err = Upd_CheckModZip( path, u->gameDir, u->latest );
	if ( err ) {
		Upd_RemoveStage( stage );
		return err;
	}

	Upd_HexEncode( hex, u->sig, sizeof( u->sig ) );
	Com_sprintf( info, sizeof( info ), "asset %s\nversion %s\nsig %s\n", u->asset, u->latest, hex );
	Com_sprintf( path, sizeof( path ), "%s%c%s", stage, PATH_SEP, UPD_STAGED_INFO );
	if ( !Upd_WriteFile( path, info, strlen( info ) ) ) {
		Upd_RemoveStage( stage );
		return "cannot write below the home folder (is it writable?)";
	}
	Com_Printf( S_COLOR_GREEN "mod update: %s is downloaded, it goes in when the game starts again\n", u->latest );
	return NULL;
}


/*
=======================================================================

COMMANDS

=======================================================================
*/

static qboolean Upd_Auto( int arg )
{
	return Cmd_Argc() > arg && !Q_stricmp( Cmd_Argv( arg ), "auto" );
}

static void Upd_CheckEngine_f( void ) { Upd_Check( &updEngine, Upd_Auto( 1 ) ); }
static void Upd_CheckMod_f( void ) { Upd_Check( &updMod, Upd_Auto( 1 ) ); }
static void Upd_UpdateEngine_f( void ) { Upd_Update( &updEngine ); }
static void Upd_UpdateMod_f( void ) { Upd_Update( &updMod ); }


// shown, not trusted: a VM cannot set them (protected), the console cannot either (read only)
#define UPD_SHOWN	( CVAR_ROM | CVAR_PROTECTED | CVAR_NOTABCOMPLETE )

static void Upd_InitJob( updJob_t *u, const char *repo, const char *repoHelp, const char *checkHelp )
{
	const char *prefix = u->prefix;

	Cvar_Get( va( "%s_state", prefix ), "", UPD_SHOWN );
	Cvar_Get( va( "%s_latest", prefix ), "", UPD_SHOWN );
	Cvar_Get( va( "%s_progress", prefix ), "0", UPD_SHOWN );
	Cvar_Get( va( "%s_error", prefix ), "", UPD_SHOWN );
	u->check = Cvar_Get( va( "%s_check", prefix ), "1", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( u->check, checkHelp );
	u->repoVar = Cvar_Get( va( "%s_repo", prefix ), repo, CVAR_ARCHIVE_ND );
	Cvar_SetDescription( u->repoVar, repoHelp );
}


// what an earlier update left behind (a file stays while another copy of the game still runs it)
static void Upd_CleanupEngine( void )
{
	char text[4096], keep[4096], path[MAX_OSPATH], old[MAX_OSPATH], nw[MAX_OSPATH];
	char *line, *end;
	size_t kept = 0;
	int n;

	Upd_ExePath( path, sizeof( path ), UPD_ENGINE_TMPZIP, "" );
	remove( path );
	Q_strcat( path, sizeof( path ), ".tmp" );
	remove( path );

	// only the files of the list: an .old of another name is not ours
	Upd_ExePath( path, sizeof( path ), UPD_ENGINE_LIST, "" );
	if ( ( n = Upd_ReadSmall( path, text, sizeof( text ) ) ) < 0 ) {
		return;
	}
	keep[0] = '\0';
	for ( line = text; *line; line = end ) {
		end = line + strcspn( line, "\r\n" );
		if ( *end ) {
			*end++ = '\0';
		}
		if ( !*line || !Upd_SafeName( line, MAX_QPATH ) || strstr( keep, va( "%s\n", line ) ) ) {
			continue;
		}
		Upd_ExePath( nw, sizeof( nw ), line, ".new" );
		Upd_ExePath( old, sizeof( old ), line, ".old" );
		Upd_ExePath( path, sizeof( path ), line, "" );
		remove( nw );
		remove( va( "%s.tmp", nw ) );
		if ( !Upd_Exists( path ) ) {
			rename( old, path );	// a start that stopped between the renames: the old file comes back
			continue;
		}
		errno = 0;
		if ( remove( old ) && errno != ENOENT && kept + strlen( line ) + 2 < sizeof( keep ) ) {
			Q_strcat( keep, sizeof( keep ), va( "%s\n", line ) );	// still in use
			kept += strlen( line ) + 1;
		}
	}
	Upd_ExePath( path, sizeof( path ), UPD_ENGINE_LIST, "" );
	if ( kept ) {
		Upd_WriteFile( path, keep, kept );
	} else {
		remove( path );
	}
}


void CL_Update_Init( void )
{
	updEngine.what = "engine";
	updEngine.prefix = "odfe_update";
	updEngine.prepare = Upd_PrepareEngine;
	updEngine.install = Upd_InstallEngine;
	Upd_InitJob( &updEngine, "AIGeneratedMods/oDFe",
		"GitHub repository (owner/name) the engine takes its updates from. Only releases signed by the oDFe key are installed.",
		"Let the menu look for a new oDFe release (odfe_checkupdate auto); 0 = only when asked." );

	updMod.what = "mod";
	updMod.prefix = "mod_update";
	updMod.prepare = Upd_PrepareMod;
	updMod.install = Upd_InstallMod;
	Upd_InitJob( &updMod, "",
		"GitHub repository (owner/name) the running mod takes its updates from; empty = the one its " UPD_META_FILE " names. Only releases signed by the mod's key are installed.",
		"Let the menu look for a new release of the mod (mod_checkupdate auto); 0 = only when asked." );
	Cvar_Get( "mod_update_version", "", UPD_SHOWN );

	Cvar_Get( "odfe_version", ODFE_VERSION_STRING, UPD_SHOWN );

	Cmd_AddCommand( "odfe_checkupdate", Upd_CheckEngine_f );
	Cmd_AddCommand( "odfe_update", Upd_UpdateEngine_f );
	Cmd_AddCommand( "mod_checkupdate", Upd_CheckMod_f );
	Cmd_AddCommand( "mod_update", Upd_UpdateMod_f );
	Cmd_AddCommand( "odfe_restart", Upd_Restart_f );

	Upd_CleanupEngine();
}


void CL_Update_Frame( void )
{
	int i;

	// another mod: what was found is not about it
	if ( updMod.gameDir[0] && updMod.stage == STAGE_NONE && Q_stricmp( updMod.gameDir, FS_GetCurrentGameDir() ) ) {
		updMod.gameDir[0] = '\0';
		updMod.newer = qfalse;
		Upd_SetState( &updMod, US_NONE );
		Cvar_Set( "mod_update_latest", "" );
		Cvar_Set( "mod_update_error", "" );
		Cvar_Set( "mod_update_version", "" );
	}
	for ( i = 0; i < NUM_JOBS; i++ ) {
		Upd_Frame( updJobs[i] );
	}
}


void CL_Update_Shutdown( void )
{
	int i;

	for ( i = 0; i < NUM_JOBS; i++ ) {
		Upd_Release( updJobs[i] );
	}
	Cmd_RemoveCommand( "odfe_checkupdate" );
	Cmd_RemoveCommand( "odfe_update" );
	Cmd_RemoveCommand( "mod_checkupdate" );
	Cmd_RemoveCommand( "mod_update" );
	Cmd_RemoveCommand( "odfe_restart" );
}

#else // USE_CURL

static void Upd_Unavailable_f( void )
{
	const char *prefix = !Q_stricmpn( Cmd_Argv( 0 ), "mod", 3 ) ? "mod_update" : "odfe_update";

	Cvar_Set( va( "%s_error", prefix ), "this build has no libcurl" );
	Cvar_Set( va( "%s_state", prefix ), "unsupported" );
}

void CL_Update_Frame( void ) {}

void CL_Update_Init( void )
{
	const int shown = CVAR_ROM | CVAR_PROTECTED | CVAR_NOTABCOMPLETE;

	Cvar_Get( "odfe_update_state", "", shown );
	Cvar_Get( "odfe_update_error", "", shown );
	Cvar_Get( "mod_update_state", "", shown );
	Cvar_Get( "mod_update_error", "", shown );
	Cvar_Get( "odfe_version", ODFE_VERSION_STRING, shown );
	Cmd_AddCommand( "odfe_checkupdate", Upd_Unavailable_f );
	Cmd_AddCommand( "odfe_update", Upd_Unavailable_f );
	Cmd_AddCommand( "mod_checkupdate", Upd_Unavailable_f );
	Cmd_AddCommand( "mod_update", Upd_Unavailable_f );
	Cmd_AddCommand( "odfe_restart", Upd_Restart_f );
}

void CL_Update_Shutdown( void )
{
	Cmd_RemoveCommand( "odfe_checkupdate" );
	Cmd_RemoveCommand( "odfe_update" );
	Cmd_RemoveCommand( "mod_checkupdate" );
	Cmd_RemoveCommand( "mod_update" );
	Cmd_RemoveCommand( "odfe_restart" );
}

#endif
