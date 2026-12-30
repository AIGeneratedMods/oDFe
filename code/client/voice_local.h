/*
===========================================================================
Voice chat: what its client parts share (cl_voice.c, snd_voice.c and the microphone's
backends, win32/win_voice.c and sdl/sdl_voice.c)
===========================================================================
*/

#ifndef VOICE_LOCAL_H
#define VOICE_LOCAL_H

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../qcommon/voice.h"

#define VOICE_STREAMS		( MAX_CLIENTS + 1 )		// one for each talker, the last for the microphone test
#define VOICE_TEST_STREAM	MAX_CLIENTS

//
// a resampler from one rate to another (snd_voice.c): a windowed sinc, so voice keeps
// what it has under the lower rate's limit and gets nothing folded back above it
//
typedef struct voiceResampler_s voiceResampler_t;

voiceResampler_t *VoiceResampler_Create( int inRate, int outRate );
void	VoiceResampler_Free( voiceResampler_t *rs );
void	VoiceResampler_Reset( voiceResampler_t *rs );
// takes all of in[]; returns the samples written to out[], at most outMax (the rest is lost)
int		VoiceResampler_Run( voiceResampler_t *rs, const float *in, int inCount, float *out, int outMax );
// the most samples Run can give for inCount samples
int		VoiceResampler_MaxOut( const voiceResampler_t *rs, int inCount );

//
// the microphone (win32/win_voice.c with WASAPI, sdl/sdl_voice.c with SDL)
//
qboolean VoiceIn_Open( const char *device );	// "" the system's default for voice
void	VoiceIn_Close( void );
int		VoiceIn_Rate( void );					// samples a second of what Read gives
int		VoiceIn_Read( float *out, int max );	// mono, -1..1; returns the count, 0 when none
int		VoiceIn_Devices( char *out, int size );		// the microphones' names, one a line; their count, -1: no input

#endif // VOICE_LOCAL_H
