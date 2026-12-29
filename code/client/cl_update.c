/*
Updates of the engine and of the running mod from their GitHub releases. Two jobs with the same code, driven by console
commands and read only cvars that a mod's menu shows:

	odfe_checkupdate [auto]		mod_checkupdate [auto]		look for a newer release ([auto]: only when PREFIX_check is 1)
	odfe_update					mod_update					download it and leave it to be installed at the next start
	odfe_restart											quit and start the game again, with the same arguments

	PREFIX_state		"" | checking | uptodate | available | downloading | ready | error | checkfailed | unsupported
	PREFIX_latest		the newest release, "1.2.0"
	PREFIX_progress		0..100 while downloading
	PREFIX_error		why, for error, checkfailed and unsupported
	PREFIX_repo			owner/name on GitHub (the mod's: empty = the one the mod names)
	PREFIX_check		0: the [auto] checks do nothing
	odfe_version, mod_update_version	what is installed

PREFIX is odfe_update for the engine and mod_update for the mod. The newest release is the highest tag vX.Y.Z (any number
of parts) of the releases that are neither drafts nor pre-releases. Download URLs are built from the repository, that tag
and a fixed file name: nothing GitHub answers decides where a file comes from or where it goes.

A download is installed only if <asset>.sig of the release (128 hex digits) is an Ed25519 signature of
"<asset> <version> <sha512 of the asset, lower case hex>" by the job's key. So a repository cvar pointed somewhere else (by
a config, or by the cgame of a server running console commands) cannot get anything installed that the key's owner did
not sign, and an old signed release cannot be passed off as a new one.

Engine: the key is ODFE_UPDATE_KEY (odfe_version.h). The files of the release's zip for this build (UPD_ENGINE_ZIP, at its
top or in the folder UPD_ENGINE_DIR: the executables, and a library they need) replace those of their names next to the
running one, or are added, all or none, see Upd_InstallEngine().

Mod: a mod that wants updates says so in mod_update.txt in a pk3 of its own folder (not of a base game under it):
	version 1.93.00
	repo AIGeneratedMods/DefragSource
	asset defrag_%s.zip			(%s: the release's version)
	key <64 hex digits>
The asset is a pk3, or a zip that goes in as a player would unpack it: its files in <mod folder>/ (or all of them, when
it has no such folder) to the same places below the folder of the pk3 that has mod_update.txt. Those that are new or
differ are written as <path>.update beside their place and listed in FS_UPDATE_LIST; files.c puts them in place at the
next start, before any pk3 is opened, see Upd_InstallMod().
*/

#include "client.h"
#include "../qcommon/monocypher.h"
#include "../qcommon/monocypher-ed25519.h"
#include "../qcommon/odfe_version.h"
#include "../qcommon/unzip.h"

#include <errno.h>

#ifndef _WIN32
#include <sys/stat.h>
#endif

static void Upd_Restart_f( void )
{
	Sys_Relaunch();
	Com_Quit_f();
}

#ifdef USE_CURL

#define UPD_DESCRIPTOR		"mod_update.txt"
#define UPD_API_MAX			( 1024 * 1024 )
#define UPD_SIG_MAX			1024
#define UPD_FILE_MAX		( 128 * 1024 * 1024 )
#define UPD_MAX_FILES		32
#define UPD_MAX_PARTS		4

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
	STAGE_FILE
} updStage_t;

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

	// what the check was for and what it found
	char		repo[128];
	char		assetPattern[64];	// %s: the version
	char		asset[64];
	char		version[32];		// installed
	char		tag[40];
	char		latest[32];			// the tag without its 'v'
	uint8_t		key[32];
	qboolean	haveKey;
	uint8_t		sig[64];
	char		gameDir[MAX_OSPATH];	// mod: the game folder the check was for
	char		pakPath[MAX_OSPATH];	// mod: the pk3 with mod_update.txt
	qboolean	haveLatest;

	cvar_t		*state, *check, *repoVar;
} updJob_t;

static updJob_t	updMod, updEngine;
static updJob_t	*const updJobs[] = { &updMod, &updEngine };
#define NUM_JOBS ARRAY_LEN( updJobs )


/*
=======================================================================

SMALL THINGS

=======================================================================
*/

static void Upd_SetState( updJob_t *u, const char *state )
{
	Cvar_Set( va( "%s_state", u->prefix ), state );
}


static void Upd_SetProgress( updJob_t *u, int pct )
{
	if ( pct != u->pct ) {
		u->pct = pct;
		Cvar_SetIntegerValue( va( "%s_progress", u->prefix ), pct );
	}
}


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


// > 0 when a is newer than b
static int Upd_Compare( const int *a, int na, const int *b, int nb )
{
	int i;

	for ( i = 0; i < UPD_MAX_PARTS; i++ ) {
		int x = i < na ? a[i] : 0, y = i < nb ? b[i] : 0;
		if ( x != y ) {
			return x > y ? 1 : -1;
		}
	}
	return 0;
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
	int best[UPD_MAX_PARTS], nbest = 0, parts[UPD_MAX_PARTS], n;
	char key[32], tag[40];
	qboolean skip;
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
		if ( !skip && strlen( tag ) < 32 && ( n = Upd_ParseVersion( tag, parts ) ) != 0 && ( !nbest || Upd_Compare( parts, n, best, nbest ) > 0 ) ) {
			memcpy( best, parts, sizeof( best ) );
			nbest = n;
			Q_strncpyz( bestTag, tag, size );
		}
		p = Json_Ws( p );
		if ( *p == ',' ) {
			p++;
		}
	}
	return nbest != 0;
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
	Upd_SetState( u, u->silent ? "checkfailed" : "error" );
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
	// https only, also after a redirect
#if CURL_AT_LEAST_VERSION(7, 85, 0)
	u->dl.func.easy_setopt( u->easy, CURLOPT_PROTOCOLS_STR, "https" );
	u->dl.func.easy_setopt( u->easy, CURLOPT_REDIR_PROTOCOLS_STR, "https" );
#else
	u->dl.func.easy_setopt( u->easy, CURLOPT_PROTOCOLS, ( long )CURLPROTO_HTTPS );
	u->dl.func.easy_setopt( u->easy, CURLOPT_REDIR_PROTOCOLS, ( long )CURLPROTO_HTTPS );
#endif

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
	int have[UPD_MAX_PARTS], latest[UPD_MAX_PARTS], nh, nl;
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

	u->haveLatest = qtrue;
	Cvar_Set( va( "%s_latest", u->prefix ), u->latest );
	Upd_Release( u );

	nh = Upd_ParseVersion( u->version, have );
	nl = Upd_ParseVersion( u->latest, latest );
	if ( Upd_Compare( latest, nl, have, nh ) > 0 ) {
		Com_Printf( "%s update: %s is available (installed %s)\n", u->what, u->latest, u->version );
		Upd_SetState( u, "available" );
	} else {
		Com_Printf( "%s update: %s is the latest\n", u->what, u->version );
		Upd_SetState( u, "uptodate" );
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
	char hex[129], msg[256];
	const char *err;

	crypto_sha512( hash, u->buf, u->len );
	Upd_HexEncode( hex, hash, sizeof( hash ) );
	Com_sprintf( msg, sizeof( msg ), "%s %s %s", u->asset, u->latest, hex );
	if ( crypto_ed25519_check( u->sig, u->key, ( const uint8_t * )msg, strlen( msg ) ) ) {
		Upd_Fail( u, "the signature does not match, nothing was installed" );
		return;
	}

	err = u->install( u );
	if ( err ) {
		Upd_Fail( u, err );
		return;
	}
	Upd_Release( u );
	Upd_SetProgress( u, 100 );
	Upd_SetState( u, "ready" );
	Com_Printf( S_COLOR_GREEN "%s update: %s is installed, restart the game to use it\n", u->what, u->latest );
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
		case STAGE_FILE: Upd_FinishFile( u ); break;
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
	if ( u->stage != STAGE_NONE || !Q_stricmp( u->state->string, "ready" ) ) {
		return;
	}
	u->silent = qtrue;
	u->haveLatest = qfalse;
	Cvar_Set( va( "%s_error", u->prefix ), "" );
	Cvar_Set( va( "%s_latest", u->prefix ), "" );

	err = u->prepare( u );
	if ( err ) {
		Cvar_Set( va( "%s_error", u->prefix ), err );
		Upd_SetState( u, "unsupported" );
		return;
	}
	if ( !Upd_SafeRepo( u->repo ) ) {
		Upd_Fail( u, va( "bad repository name \"%s\" (owner/name)", u->repo ) );
		return;
	}

	Com_Printf( "%s update: looking at github.com/%s\n", u->what, u->repo );
	Com_sprintf( url, sizeof( url ), "https://api.github.com/repos/%s/releases?per_page=30", u->repo );
	Upd_SetState( u, "checking" );
	Upd_Start( u, STAGE_LIST, url, UPD_API_MAX, 20 );
}


static void Upd_Update( updJob_t *u )
{
	if ( u->stage != STAGE_NONE ) {
		return;
	}
	if ( !u->haveLatest || ( Q_stricmp( u->state->string, "available" ) && Q_stricmp( u->state->string, "error" ) ) ) {
		Com_Printf( "%s update: nothing to download, check first\n", u->what );
		return;
	}
	if ( !u->haveKey ) {
		u->silent = qfalse;
		Upd_Fail( u, u == &updMod ? UPD_DESCRIPTOR " has no key to check the update with" : "this build has no key to check updates with" );
		return;
	}
	u->silent = qfalse;
	u->pct = -1;
	Upd_SetProgress( u, 0 );
	Cvar_Set( va( "%s_error", u->prefix ), "" );
	Upd_SetState( u, "downloading" );
	Upd_StartFile( u, qtrue );
}


static qboolean Upd_SetKey( updJob_t *u, const char *hex )
{
	static const uint8_t zero[32];

	u->haveKey = Upd_HexDecode( u->key, sizeof( u->key ), hex ) == 0 && memcmp( u->key, zero, sizeof( zero ) );
	return u->haveKey;
}


/*
=======================================================================

FILES

=======================================================================
*/

// writes path.tmp and renames it to path, so that no half file ever has the name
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
	remove( path );
	if ( !ok || rename( tmp, path ) ) {
		remove( tmp );
		return qfalse;
	}
	return qtrue;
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


typedef struct {
	char	name[MAX_QPATH];
	byte	*data;
	int		len;
} updFile_t;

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


static void Upd_FreeFiles( updFile_t *files, int count )
{
	while ( count-- > 0 ) {
		free( files[count].data );
	}
}


/*
Adds to files[*count] the files of the zip in folder (a prefix ending in '/', "" for the top) whose names pass want().
The zip reader of the engine does not check the CRC of what it unpacks, so that is done here. On a failure what was
added is freed again and *err says why.
*/
static qboolean Upd_ZipFiles( unzFile zip, const char *folder, qboolean ( *want )( const char *name ), updFile_t *files, int *count, const char **err )
{
	int first = *count, rc, folderLen = (int)strlen( folder );

	for ( rc = unzGoToFirstFile( zip ); rc == UNZ_OK && !*err; rc = unzGoToNextFile( zip ) ) {
		unz_file_info info;
		char path[256], *name, *s;
		updFile_t *f;
		int n = -1;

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
		if ( !( f->data = malloc( info.uncompressed_size + 1 ) ) ) {
			*err = "out of memory";
			break;
		}
		( *count )++;
		if ( unzOpenCurrentFile( zip ) == UNZ_OK ) {
			n = info.uncompressed_size ? unzReadCurrentFile( zip, f->data, info.uncompressed_size ) : 0;
			unzCloseCurrentFile( zip );
		}
		Q_strncpyz( f->name, name, sizeof( f->name ) );
		f->len = n;
		if ( n != ( int )info.uncompressed_size || Upd_Crc32( 0, f->data, n ) != ( info.crc & 0xFFFFFFFFul ) ) {
			*err = "damaged zip";
		}
	}
	if ( *err ) {
		Upd_FreeFiles( files + first, *count - first );
		*count = first;
		return qfalse;
	}
	return qtrue;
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
	Upd_SetKey( u, ODFE_UPDATE_KEY );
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


// next to the running executable
static void Upd_ExePath( char *out, int size, const char *name, const char *ext )
{
	Com_sprintf( out, size, "%s%c%s%s", Upd_ExeDir(), PATH_SEP, name, ext );
}


// the files an engine update moved aside as <name>.old, a name a line, for Upd_CleanupEngine()
#define UPD_ENGINE_OLD_LIST		"oDFe-update.old"

#ifdef UPD_ENGINE_ZIP
// any file of the release, but not one of the names the update itself uses beside it
static qboolean Upd_EngineFile( const char *name )
{
	const char *ext = COM_GetExtension( name );

	return Q_stricmp( ext, "old" ) && Q_stricmp( ext, "new" ) && Q_stricmp( ext, "tmp" ) && Q_stricmp( name, UPD_ENGINE_OLD_LIST )
		&& Q_stricmp( name, "oDFe-update.zip" );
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


#endif


/*
Every file of the release for this build (UPD_ENGINE_DIR of UPD_ENGINE_ZIP, not its folders) goes next to the running
executable, as unpacking it there would; it has to hold an oDFe file. A running executable cannot be overwritten on
Windows but it can be renamed: each old file becomes <name>.old (UPD_ENGINE_OLD_LIST names them, removed at a later
start), the new one takes its name. If one of them fails, all go back to how they were.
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

	Upd_ExePath( path, sizeof( path ), "oDFe-update.zip", "" );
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
	for ( i = 0; i < count && Q_stricmpn( files[i].name, "oDFe", 4 ); i++ ) {
	}
	if ( i == count ) {
		Upd_FreeFiles( files, count );
		return "the release has no oDFe files for this system";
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
		// what moved aside, for Upd_CleanupEngine(): added to what an earlier update may have left
		FILE *f;
		Upd_ExePath( path, sizeof( path ), UPD_ENGINE_OLD_LIST, "" );
		if ( ( f = Sys_FOpen( path, "ab" ) ) != NULL ) {
			for ( i = 0; i < count; i++ ) {
				if ( hadOld[i] ) {
					fprintf( f, "%s\n", files[i].name );
				}
			}
			fclose( f );
		}
	}
	Upd_FreeFiles( files, count );
	return err;
#endif
}


// what an earlier update left behind (a file stays while another copy of the game still runs it)
static void Upd_CleanupEngine( void )
{
	static const char *const ext[] = { ".old", ".new", ".tmp" };
	char path[MAX_OSPATH];
	int e, i, n;

	for ( e = 0; e < ARRAY_LEN( ext ); e++ ) {
		char **list = Sys_ListFiles( Upd_ExeDir(), ext[e], NULL, &n, qfalse );
		for ( i = 0; i < n; i++ ) {
			// not the list of the others, read below
			if ( !Q_stricmpn( list[i], "oDFe", 4 ) && Q_stricmp( list[i], UPD_ENGINE_OLD_LIST ) ) {
				Upd_ExePath( path, sizeof( path ), list[i], "" );
				remove( path );
			}
		}
		if ( list ) {
			Sys_FreeFileList( list );
		}
	}

	// the other files an update moved aside: kept listed until each could go
	{
		char text[4096], *line, *end, keep[4096];
		size_t n = 0, kept = 0;
		FILE *f;

		Upd_ExePath( path, sizeof( path ), UPD_ENGINE_OLD_LIST, "" );
		if ( ( f = Sys_FOpen( path, "rb" ) ) == NULL ) {
			return;
		}
		n = fread( text, 1, sizeof( text ) - 1, f );
		fclose( f );
		text[n] = '\0';
		keep[0] = '\0';
		for ( line = text; *line; line = end ) {
			char old[MAX_OSPATH];
			end = line + strcspn( line, "\r\n" );
			if ( *end ) {
				*end++ = '\0';
			}
			if ( !*line || !Upd_SafeName( line, MAX_QPATH ) ) {
				continue;
			}
			Upd_ExePath( old, sizeof( old ), line, ".old" );
			errno = 0;
			if ( remove( old ) && errno != ENOENT && kept + strlen( line ) + 2 < sizeof( keep ) ) {
				Q_strcat( keep, sizeof( keep ), va( "%s\n", line ) );	// still in use
				kept += strlen( line ) + 1;
			}
		}
		if ( kept ) {
			Upd_WriteFile( path, keep, kept );
		} else {
			remove( path );
		}
	}
}


/*
=======================================================================

THE MOD

=======================================================================
*/

// mod_update.txt from the mod's own pk3
static const char *Upd_PrepareMod( updJob_t *u )
{
	char text[2048], key[16], value[256];
	const char *p, *token;
	qboolean haveVersion = qfalse;
	unzFile zip;
	int n = -1;

	u->repo[0] = u->assetPattern[0] = u->version[0] = '\0';
	u->haveKey = qfalse;
	Q_strncpyz( u->gameDir, FS_GetCurrentGameDir(), sizeof( u->gameDir ) );
	Cvar_Set( "mod_update_version", "" );

	if ( !FS_GamePakWith( UPD_DESCRIPTOR, u->pakPath, sizeof( u->pakPath ) ) ) {
		return "this mod does not take updates (no " UPD_DESCRIPTOR " in its pk3s)";
	}
	zip = unzOpen( u->pakPath );
	if ( zip ) {
		// unzOpen leaves no current file (Quake3e took its unzGoToFirstFile out), and unzLocateFile then may not look
		if ( unzGoToFirstFile( zip ) == UNZ_OK && unzLocateFile( zip, UPD_DESCRIPTOR, UNZ_NOTCASESENSITIVE ) == UNZ_OK
			&& unzOpenCurrentFile( zip ) == UNZ_OK ) {
			n = unzReadCurrentFile( zip, text, sizeof( text ) - 1 );
			unzCloseCurrentFile( zip );
		}
		unzClose( zip );
	}
	if ( n <= 0 ) {
		return "cannot read " UPD_DESCRIPTOR;
	}
	text[n] = '\0';

	// key value lines, // comments
	COM_BeginParseSession( UPD_DESCRIPTOR );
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
			haveVersion = strlen( value ) < sizeof( u->version ) && Upd_ParseVersion( value, parts );
			Q_strncpyz( u->version, value, sizeof( u->version ) );
		} else if ( !Q_stricmp( key, "repo" ) ) {
			Q_strncpyz( u->repo, value, sizeof( u->repo ) );
		} else if ( !Q_stricmp( key, "asset" ) ) {
			Q_strncpyz( u->assetPattern, value, sizeof( u->assetPattern ) );
		} else if ( !Q_stricmp( key, "key" ) ) {
			Upd_SetKey( u, value );
		}
	}

	if ( !haveVersion || !u->assetPattern[0] ) {
		return UPD_DESCRIPTOR " has no version or asset";
	}
	if ( strchr( u->assetPattern, '%' ) && ( !( p = strstr( u->assetPattern, "%s" ) ) || strchr( p + 2, '%' ) ) ) {
		return UPD_DESCRIPTOR ": the asset may only have %s";
	}
	if ( Q_stricmp( COM_GetExtension( u->assetPattern ), "zip" ) && Q_stricmp( COM_GetExtension( u->assetPattern ), "pk3" ) ) {
		return UPD_DESCRIPTOR ": the asset is a zip or a pk3";
	}
	Cvar_Set( "mod_update_version", u->version );
	if ( u->repoVar->string[0] ) {
		Q_strncpyz( u->repo, u->repoVar->string, sizeof( u->repo ) );
	}
	if ( !u->repo[0] ) {
		return UPD_DESCRIPTOR " has no repo";
	}
	return NULL;
}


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


typedef struct {
	char	dir[MAX_OSPATH];	// the mod's folder
	char	*list;				// what is waiting, a path a line (FS_UPDATE_LIST)
	size_t	listLen, listSize;
	int		written;
} updModStage_t;

// <dir>/<rel> with the separators of the system, its folders made if asked; room is left for ".update"
static qboolean Upd_ModPath( char *out, int size, const char *dir, const char *rel, qboolean makeFolders )
{
	char *s;

	if ( strlen( dir ) + 1 + strlen( rel ) + 8 >= ( size_t )size ) {
		return qfalse;
	}
	Com_sprintf( out, size, "%s%c%s", dir, PATH_SEP, rel );
	for ( s = out + strlen( dir ) + 1; *s; s++ ) {
		if ( *s == '/' ) {
			if ( makeFolders ) {
				*s = '\0';
				Sys_Mkdir( out );
			}
			*s = PATH_SEP;
		}
	}
	return qtrue;
}

// a file of the release: written as <path>.update unless the installed one has its bytes
static const char *Upd_Stage( updModStage_t *st, const char *rel, const byte *data, int len )
{
	char path[MAX_OSPATH];
	size_t need = strlen( rel ) + 1;

	if ( !Q_stricmp( COM_GetExtension( rel ), "pk3" ) && ( len < 4 || memcmp( data, "PK\x03\x04", 4 ) ) ) {
		return "the release holds a pk3 that is not one";
	}
	if ( !Upd_ModPath( path, sizeof( path ), st->dir, rel, qtrue ) ) {
		return "a file of the release has too long a path";
	}
	if ( Upd_SameFile( path, data, len ) ) {
		return NULL;
	}
	if ( st->listLen + need + 1 > st->listSize ) {
		size_t size = ( st->listSize + need ) * 2 + 4096;
		char *list = realloc( st->list, size );
		if ( !list ) {
			return "out of memory";
		}
		st->list = list;
		st->listSize = size;
	}
	Q_strcat( path, sizeof( path ), ".update" );
	if ( !Upd_WriteFile( path, data, len ) ) {
		return "cannot write to the mod's folder (is it writable?)";
	}
	memcpy( st->list + st->listLen, rel, need - 1 );
	st->listLen += need;
	st->list[st->listLen - 1] = '\n';
	st->list[st->listLen] = '\0';
	st->written++;
	return NULL;
}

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

// every file of the zip below prefix ("" = all) to the same place below the mod's folder
static const char *Upd_StageZip( updModStage_t *st, unzFile zip, const char *prefix )
{
	int rc, prefixLen = (int)strlen( prefix ), skipped = 0;
	const char *err = NULL;

	for ( rc = unzGoToFirstFile( zip ); rc == UNZ_OK && !err; rc = unzGoToNextFile( zip ) ) {
		unz_file_info info;
		char path[256], *rel, *s;
		byte *data;
		int n = -1;

		if ( unzGetCurrentFileInfo( zip, &info, path, sizeof( path ), NULL, 0, NULL, 0 ) != UNZ_OK ) {
			return "damaged zip";
		}
		if ( info.size_filename >= sizeof( path ) ) {
			skipped++;
			continue;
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
		if ( !FS_UpdatePathOK( rel ) || !Q_stricmp( rel, FS_UPDATE_LIST ) ) {
			skipped++;
			continue;
		}
		if ( info.uncompressed_size > UPD_FILE_MAX ) {
			return "unexpected content of the zip";
		}
		if ( !( data = malloc( info.uncompressed_size + 1 ) ) ) {
			return "out of memory";
		}
		if ( unzOpenCurrentFile( zip ) == UNZ_OK ) {
			n = info.uncompressed_size ? unzReadCurrentFile( zip, data, info.uncompressed_size ) : 0;
			unzCloseCurrentFile( zip );
		}
		if ( n != ( int )info.uncompressed_size || Upd_Crc32( 0, data, n ) != ( info.crc & 0xFFFFFFFFul ) ) {
			err = "damaged zip";
		} else {
			err = Upd_Stage( st, rel, data, n );
		}
		free( data );
	}
	if ( skipped ) {
		Com_Printf( "mod update: %i files of the release are not for the mod's folder, left out\n", skipped );
	}
	return err;
}


/*
The release goes in as a player would unpack it: every file of the zip (those in <mod folder>/ when it has that folder,
all of them when not) to the same place below the mod's folder, pk3s and everything else. A pk3 release is that one
file. What is new or differs is written as <path>.update beside its place, and FS_UPDATE_LIST names them: files.c puts
them in place at the next start, before any pk3 is opened (FS_ApplyPendingUpdates).
*/
static const char *Upd_InstallMod( updJob_t *u )
{
	updModStage_t st;
	char path[MAX_OSPATH], folder[MAX_OSPATH + 1];
	const char *err = NULL;

	if ( Q_stricmp( u->gameDir, FS_GetCurrentGameDir() ) ) {
		return "another mod runs now, check again";
	}
	Com_Memset( &st, 0, sizeof( st ) );
	Upd_Folder( st.dir, sizeof( st.dir ), u->pakPath );

	if ( !Q_stricmp( COM_GetExtension( u->asset ), "pk3" ) ) {
		err = Upd_Stage( &st, u->asset, u->buf, ( int )u->len );
	} else {
		unzFile zip;

		Com_sprintf( path, sizeof( path ), "%s%cmod_update.zip", st.dir, PATH_SEP );
		zip = Upd_OpenZip( path, u->buf, u->len );
		if ( !zip ) {
			return "cannot write to the mod's folder (is it writable?)";
		}
		Com_sprintf( folder, sizeof( folder ), "%s/", u->gameDir );
		err = Upd_StageZip( &st, zip, Upd_ZipHasFolder( zip, folder ) ? folder : "" );
		unzClose( zip );
		remove( path );
	}

	if ( !err && !st.written ) {
		err = "the release has nothing that differs from what is installed";
	}
	if ( !err ) {
		Com_sprintf( path, sizeof( path ), "%s%c%s", st.dir, PATH_SEP, FS_UPDATE_LIST );
		if ( !Upd_WriteFile( path, st.list, st.listLen ) ) {
			err = "cannot write to the mod's folder (is it writable?)";
		}
	}
	if ( err && st.list ) {
		char *line, *end;
		for ( line = st.list; ( end = strchr( line, '\n' ) ) != NULL; line = end + 1 ) {
			*end = '\0';
			if ( Upd_ModPath( path, sizeof( path ), st.dir, line, qfalse ) ) {
				Q_strcat( path, sizeof( path ), ".update" );
				remove( path );
			}
		}
	} else if ( !err ) {
		Com_Printf( "mod update: %i files waiting in %s for the next start\n", st.written, st.dir );
	}
	free( st.list );
	return err;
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


static void Upd_InitJob( updJob_t *u, const char *repo, const char *repoHelp, const char *checkHelp )
{
	const char *prefix = u->prefix;

	u->state = Cvar_Get( va( "%s_state", prefix ), "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( va( "%s_latest", prefix ), "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( va( "%s_progress", prefix ), "0", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( va( "%s_error", prefix ), "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	u->check = Cvar_Get( va( "%s_check", prefix ), "1", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( u->check, checkHelp );
	u->repoVar = Cvar_Get( va( "%s_repo", prefix ), repo, CVAR_ARCHIVE_ND );
	Cvar_SetDescription( u->repoVar, repoHelp );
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
		"GitHub repository (owner/name) the running mod takes its updates from; empty = the one its " UPD_DESCRIPTOR " names. Only releases signed by the mod's key are installed.",
		"Let the menu look for a new release of the mod (mod_checkupdate auto); 0 = only when asked." );
	Cvar_Get( "mod_update_version", "", CVAR_ROM | CVAR_NOTABCOMPLETE );

	Cvar_Get( "odfe_version", ODFE_VERSION_STRING, CVAR_ROM | CVAR_NOTABCOMPLETE );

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
		updMod.haveLatest = qfalse;
		Upd_SetState( &updMod, "" );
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
	Cvar_Get( "odfe_update_state", "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( "odfe_update_error", "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( "mod_update_state", "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( "mod_update_error", "", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_Get( "odfe_version", ODFE_VERSION_STRING, CVAR_ROM | CVAR_NOTABCOMPLETE );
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
