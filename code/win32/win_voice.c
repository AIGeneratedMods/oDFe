/*
===========================================================================
Voice chat's microphone on Windows: WASAPI capture in shared mode

Read from the main thread, as it is needed (no thread of its own): the device keeps
200 ms, the game takes it every frame. What it gives is made mono float at the device's
rate; cl_voice.c resamples it to 48 kHz when that is not it.
===========================================================================
*/

#include "../client/voice_local.h"
#include "win_local.h"

#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propidl.h>

#define VOICEIN_BUFFER_HNS	2000000		// 200 ms, in 100 ns units

static const GUID voice_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID voice_IID_IMMDeviceEnumerator = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID voice_IID_IAudioClient = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID voice_IID_IAudioCaptureClient = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };
static const GUID voice_SubtypeFloat = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID voice_SubtypePCM = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const PROPERTYKEY voice_PKEY_FriendlyName = { { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14 };

static struct {
	qboolean				comInit;
	IMMDeviceEnumerator		*enumerator;
	IMMDevice				*device;
	IAudioClient			*client;
	IAudioCaptureClient		*capture;
	WAVEFORMATEX			*format;
	qboolean				isFloat;
	int						bits;
	int						channels;
	int						rate;
} vin;


static qboolean VoiceIn_Com( void ) {
	HRESULT hr;

	if ( vin.comInit ) {
		return qtrue;
	}
	hr = CoInitialize( NULL );
	if ( hr == S_OK || hr == S_FALSE ) {
		vin.comInit = qtrue;
		return qtrue;
	}
	return hr == RPC_E_CHANGED_MODE;	// usable, but not ours to uninitialize
}


static void VoiceIn_Uncom( void ) {
	if ( vin.comInit ) {
		CoUninitialize();
		vin.comInit = qfalse;
	}
}


// a device's name, in UTF-8
static void VoiceIn_DeviceName( IMMDevice *dev, char *name, int size ) {
	IPropertyStore *props = NULL;
	PROPVARIANT pv;

	name[0] = '\0';
	if ( dev->lpVtbl->OpenPropertyStore( dev, STGM_READ, &props ) != S_OK ) {
		return;
	}
	PropVariantInit( &pv );
	if ( props->lpVtbl->GetValue( props, &voice_PKEY_FriendlyName, &pv ) == S_OK && pv.vt == VT_LPWSTR && pv.pwszVal ) {
		if ( !WideCharToMultiByte( CP_UTF8, 0, pv.pwszVal, -1, name, size, NULL, NULL ) ) {
			name[0] = '\0';
		}
	}
	PropVariantClear( &pv );
	props->lpVtbl->Release( props );
}


// the active capture device whose name has want in it
static IMMDevice *VoiceIn_FindDevice( const char *want ) {
	IMMDeviceCollection *list = NULL;
	IMMDevice *dev, *found = NULL;
	char name[ 256 ];
	UINT count = 0, i;

	if ( vin.enumerator->lpVtbl->EnumAudioEndpoints( vin.enumerator, eCapture, DEVICE_STATE_ACTIVE, &list ) != S_OK ) {
		return NULL;
	}
	list->lpVtbl->GetCount( list, &count );
	for ( i = 0; i < count && !found; i++ ) {
		dev = NULL;
		if ( list->lpVtbl->Item( list, i, &dev ) != S_OK || !dev ) {
			continue;
		}
		VoiceIn_DeviceName( dev, name, sizeof( name ) );
		if ( name[0] && Q_stristr( name, want ) ) {
			found = dev;
		} else {
			dev->lpVtbl->Release( dev );
		}
	}
	list->lpVtbl->Release( list );
	return found;
}


void VoiceIn_Close( void ) {
	if ( vin.client ) {
		vin.client->lpVtbl->Stop( vin.client );
	}
	if ( vin.capture ) {
		vin.capture->lpVtbl->Release( vin.capture );
	}
	if ( vin.client ) {
		vin.client->lpVtbl->Release( vin.client );
	}
	if ( vin.format ) {
		CoTaskMemFree( vin.format );
	}
	if ( vin.device ) {
		vin.device->lpVtbl->Release( vin.device );
	}
	if ( vin.enumerator ) {
		vin.enumerator->lpVtbl->Release( vin.enumerator );
	}
	vin.capture = NULL;
	vin.client = NULL;
	vin.format = NULL;
	vin.device = NULL;
	vin.enumerator = NULL;
	VoiceIn_Uncom();
}


qboolean VoiceIn_Open( const char *device ) {
	const WAVEFORMATEXTENSIBLE *ext;
	HRESULT hr;

	VoiceIn_Close();

	if ( !VoiceIn_Com() ) {
		return qfalse;
	}
	if ( CoCreateInstance( &voice_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &voice_IID_IMMDeviceEnumerator, (void **)&vin.enumerator ) != S_OK ) {
		vin.enumerator = NULL;
		goto fail;
	}

	if ( device && device[0] ) {
		vin.device = VoiceIn_FindDevice( device );
	} else if ( vin.enumerator->lpVtbl->GetDefaultAudioEndpoint( vin.enumerator, eCapture, eCommunications, &vin.device ) != S_OK
		&& vin.enumerator->lpVtbl->GetDefaultAudioEndpoint( vin.enumerator, eCapture, eConsole, &vin.device ) != S_OK ) {
		vin.device = NULL;
	}
	if ( !vin.device ) {
		goto fail;
	}

	if ( vin.device->lpVtbl->Activate( vin.device, &voice_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&vin.client ) != S_OK ) {
		vin.client = NULL;
		goto fail;
	}
	if ( vin.client->lpVtbl->GetMixFormat( vin.client, &vin.format ) != S_OK || !vin.format ) {
		vin.format = NULL;
		goto fail;
	}

	// what the samples are
	vin.channels = vin.format->nChannels;
	vin.rate = vin.format->nSamplesPerSec;
	vin.bits = vin.format->wBitsPerSample;
	if ( vin.format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ) {
		vin.isFloat = qtrue;
	} else if ( vin.format->wFormatTag == WAVE_FORMAT_PCM ) {
		vin.isFloat = qfalse;
	} else if ( vin.format->wFormatTag == WAVE_FORMAT_EXTENSIBLE && vin.format->cbSize >= sizeof( WAVEFORMATEXTENSIBLE ) - sizeof( WAVEFORMATEX ) ) {
		ext = (const WAVEFORMATEXTENSIBLE *)vin.format;
		if ( !memcmp( &ext->SubFormat, &voice_SubtypeFloat, sizeof( GUID ) ) ) {
			vin.isFloat = qtrue;
		} else if ( !memcmp( &ext->SubFormat, &voice_SubtypePCM, sizeof( GUID ) ) ) {
			vin.isFloat = qfalse;
		} else {
			goto fail;
		}
	} else {
		goto fail;
	}
	if ( vin.channels < 1 || vin.rate < 8000 || vin.rate > 192000
		|| ( vin.isFloat && vin.bits != 32 ) || ( !vin.isFloat && vin.bits != 16 && vin.bits != 24 && vin.bits != 32 )
		|| vin.format->nBlockAlign != vin.channels * vin.bits / 8 ) {
		goto fail;
	}

	hr = vin.client->lpVtbl->Initialize( vin.client, AUDCLNT_SHAREMODE_SHARED, 0, VOICEIN_BUFFER_HNS, 0, vin.format, NULL );
	if ( hr != S_OK ) {
		goto fail;
	}
	if ( vin.client->lpVtbl->GetService( vin.client, &voice_IID_IAudioCaptureClient, (void **)&vin.capture ) != S_OK ) {
		vin.capture = NULL;
		goto fail;
	}
	if ( vin.client->lpVtbl->Start( vin.client ) != S_OK ) {
		goto fail;
	}
	return qtrue;

fail:
	VoiceIn_Close();
	return qfalse;
}


int VoiceIn_Rate( void ) {
	return vin.rate;
}


static float VoiceIn_Sample( const byte *p ) {
	if ( vin.isFloat ) {
		float f;
		Com_Memcpy( &f, p, sizeof( f ) );
		return f == f ? f : 0.0f;	// not a number: none
	}
	switch ( vin.bits ) {
	case 16: return (short)( p[0] | ( p[1] << 8 ) ) * ( 1.0f / 32768.0f );
	case 24: return (int)( ( p[0] << 8 ) | ( p[1] << 16 ) | ( (unsigned)p[2] << 24 ) ) * ( 1.0f / 2147483648.0f );
	default: return (int)( p[0] | ( p[1] << 8 ) | ( p[2] << 16 ) | ( (unsigned)p[3] << 24 ) ) * ( 1.0f / 2147483648.0f );
	}
}


int VoiceIn_Read( float *out, int max ) {
	const int bytes = vin.bits / 8;
	UINT32 packet, frames, i;
	DWORD flags;
	BYTE *data;
	HRESULT hr;
	int done = 0, c;
	float sum;

	if ( !vin.capture ) {
		return 0;
	}

	for ( ;; ) {
		hr = vin.capture->lpVtbl->GetNextPacketSize( vin.capture, &packet );
		if ( hr != S_OK ) {
			return hr == AUDCLNT_E_DEVICE_INVALIDATED ? -1 : done;
		}
		if ( packet == 0 || ( done && done + (int)packet > max ) ) {
			return done;
		}
		hr = vin.capture->lpVtbl->GetBuffer( vin.capture, &data, &frames, &flags, NULL, NULL );
		if ( hr == AUDCLNT_S_BUFFER_EMPTY ) {
			return done;
		}
		if ( hr != S_OK ) {
			return hr == AUDCLNT_E_DEVICE_INVALIDATED ? -1 : done;
		}
		for ( i = 0; i < frames; i++ ) {
			if ( done >= max ) {
				break;		// a packet larger than all of out[]: the rest is lost
			}
			if ( flags & AUDCLNT_BUFFERFLAGS_SILENT ) {
				out[ done++ ] = 0.0f;
				continue;
			}
			sum = 0.0f;
			for ( c = 0; c < vin.channels; c++ ) {
				sum += VoiceIn_Sample( data + ( i * vin.channels + c ) * bytes );
			}
			out[ done++ ] = sum / vin.channels;
		}
		vin.capture->lpVtbl->ReleaseBuffer( vin.capture, frames );
	}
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
	IMMDeviceEnumerator *en = NULL;
	IMMDeviceCollection *list = NULL;
	IMMDevice *dev;
	char name[ 256 ];
	UINT count = 0, i;
	int len = 0, found = 0;
	qboolean com;

	out[0] = '\0';
	com = !vin.comInit;
	if ( com && !VoiceIn_Com() ) {
		return 0;
	}
	if ( CoCreateInstance( &voice_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &voice_IID_IMMDeviceEnumerator, (void **)&en ) == S_OK ) {
		if ( en->lpVtbl->EnumAudioEndpoints( en, eCapture, DEVICE_STATE_ACTIVE, &list ) == S_OK ) {
			list->lpVtbl->GetCount( list, &count );
			for ( i = 0; i < count; i++ ) {
				dev = NULL;
				if ( list->lpVtbl->Item( list, i, &dev ) == S_OK && dev ) {
					VoiceIn_DeviceName( dev, name, sizeof( name ) );
					if ( name[0] && VoiceIn_AddName( out, size, &len, name ) ) {
						found++;
					}
					dev->lpVtbl->Release( dev );
				}
			}
			list->lpVtbl->Release( list );
		}
		en->lpVtbl->Release( en );
	}
	if ( com && !vin.client ) {
		VoiceIn_Uncom();
	}
	return found;
}
