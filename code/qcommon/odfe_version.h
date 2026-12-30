/*
The version of oDFe. The updater (cl_update.c) compares it with the release tags vMAJOR.MINOR.PATCH on GitHub: raise it
before a release, which is made by running the build workflow by hand with this version (.github/workflows/build.yml).
*/

#ifndef __ODFE_VERSION_H
#define __ODFE_VERSION_H

#define ODFE_VERSION_MAJOR		1
#define ODFE_VERSION_MINOR		0
#define ODFE_VERSION_PATCH		0

#define ODFE_STR2( x )			#x
#define ODFE_STR( x )			ODFE_STR2( x )
#define ODFE_VERSION_STRING		ODFE_STR( ODFE_VERSION_MAJOR ) "." ODFE_STR( ODFE_VERSION_MINOR ) "." ODFE_STR( ODFE_VERSION_PATCH )

/*
Ed25519 public keys (64 hex digits) the engine's releases are signed with: an update is installed only when
<asset>.sig of the release is a signature of "<asset> <version> <sha512 of asset in hex>" by one of them.
ODFE_UPDATE_KEY signs the releases. ODFE_RECOVERY_KEY, whose private half is kept offline, signs only a release that
brings a new ODFE_UPDATE_KEY, when that one was lost or stolen. All zeros: not used (both: no engine update).
*/
#define ODFE_UPDATE_KEY			"7616648094fd7e37b8e9fd4ce4d22463c79529f79afa72391c1aff0017fb24b0"
#define ODFE_RECOVERY_KEY		"d1efaada929b0ec2ef5112d775e3b07784edf0f00b658d84c61f363f77fc8590"

#endif
