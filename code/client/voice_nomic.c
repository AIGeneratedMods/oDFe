/*
===========================================================================
Voice chat without a microphone: for a build that has no way to open one (neither
WASAPI nor SDL). The others are still heard.
===========================================================================
*/

#include "voice_local.h"

qboolean VoiceIn_Open( const char *device ) {
	return qfalse;
}

void VoiceIn_Close( void ) {
}

int VoiceIn_Rate( void ) {
	return VOICE_RATE;
}

int VoiceIn_Read( float *out, int max ) {
	return 0;
}

int VoiceIn_Devices( char *out, int size ) {
	out[0] = '\0';
	return -1;		// no microphone input at all
}
