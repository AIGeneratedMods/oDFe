/*
===========================================================================
Voice chat's microphone with SDL: a capture device in queue mode

Read from the main thread as it is needed (SDL_DequeueAudio, no callback). SDL gives it
as asked: 48 kHz, mono, float.
===========================================================================
*/

#ifdef USE_LOCAL_HEADERS
#	include "SDL.h"
#else
#	include <SDL.h>
#endif

#include "../client/voice_local.h"

static SDL_AudioDeviceID	vinDevice;
static qboolean				vinSubsystem;


void VoiceIn_Close( void ) {
	if ( vinDevice ) {
		SDL_CloseAudioDevice( vinDevice );
		vinDevice = 0;
	}
	if ( vinSubsystem ) {
		SDL_QuitSubSystem( SDL_INIT_AUDIO );
		vinSubsystem = qfalse;
	}
}


qboolean VoiceIn_Open( const char *device ) {
	SDL_AudioSpec want, have;
	const char *name = NULL, *s;
	int i, count;

	VoiceIn_Close();

	if ( SDL_InitSubSystem( SDL_INIT_AUDIO ) != 0 ) {
		return qfalse;
	}
	vinSubsystem = qtrue;

	if ( device && device[0] ) {
		count = SDL_GetNumAudioDevices( SDL_TRUE );
		for ( i = 0; i < count; i++ ) {
			s = SDL_GetAudioDeviceName( i, SDL_TRUE );
			if ( s && Q_stristr( s, device ) ) {
				name = s;
				break;
			}
		}
		if ( !name ) {
			VoiceIn_Close();
			return qfalse;
		}
	}

	SDL_zero( want );
	want.freq = VOICE_RATE;
	want.format = AUDIO_F32SYS;
	want.channels = 1;
	want.samples = 512;
	want.callback = NULL;		// queued: SDL_DequeueAudio

	vinDevice = SDL_OpenAudioDevice( name, SDL_TRUE, &want, &have, 0 );
	if ( !vinDevice ) {
		VoiceIn_Close();
		return qfalse;
	}
	SDL_PauseAudioDevice( vinDevice, 0 );
	return qtrue;
}


int VoiceIn_Rate( void ) {
	return VOICE_RATE;
}


int VoiceIn_Read( float *out, int max ) {
	if ( !vinDevice || max <= 0 ) {
		return 0;
	}
	if ( SDL_GetAudioDeviceStatus( vinDevice ) == SDL_AUDIO_STOPPED ) {
		return -1;		// unplugged
	}
	return (int)( SDL_DequeueAudio( vinDevice, out, max * sizeof( float ) ) / sizeof( float ) );
}



// adds a device's name to a list of them, one a line; qfalse once it is full
static qboolean VoiceIn_AddName( char *out, int size, int *len, const char *name ) {
	int n = (int)strlen( name );

	if ( *len + n + 2 > size ) {
		return qfalse;
	}
	while ( *name ) {
		// (one a line: nothing of a name may end its line)
		out[ (*len)++ ] = ( (unsigned char)*name < ' ' ) ? ' ' : *name;
		name++;
	}
	out[ (*len)++ ] = '\n';
	out[ *len ] = '\0';
	return qtrue;
}

int VoiceIn_Devices( char *out, int size ) {
	qboolean init = qfalse;
	int i, count, len = 0, found = 0;

	out[0] = '\0';
	if ( !SDL_WasInit( SDL_INIT_AUDIO ) ) {
		if ( SDL_InitSubSystem( SDL_INIT_AUDIO ) != 0 ) {
			return 0;
		}
		init = qtrue;
	}
	count = SDL_GetNumAudioDevices( SDL_TRUE );
	for ( i = 0; i < count; i++ ) {
		const char *s = SDL_GetAudioDeviceName( i, SDL_TRUE );
		if ( s && s[0] && VoiceIn_AddName( out, size, &len, s ) ) {
			found++;
		}
	}
	if ( init ) {
		SDL_QuitSubSystem( SDL_INIT_AUDIO );
	}
	return found;
}
