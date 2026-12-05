#ifndef DIRETTA_BUILD_INFO_H
#define DIRETTA_BUILD_INFO_H

// Build metadata is supplied by the Makefile for production artifacts.  The
// fallbacks keep direct host-only compilation deterministic and safe.
#ifndef DIRETTA_DAEMON_VERSION
#define DIRETTA_DAEMON_VERSION "unknown"
#endif

#ifndef DIRETTA_SDK_PACKAGE_VERSION
#define DIRETTA_SDK_PACKAGE_VERSION "unknown"
#endif

#ifndef DIRETTA_SDK_RELEASE_NO
#define DIRETTA_SDK_RELEASE_NO 0
#endif

#ifndef DIRETTA_SDK_VARIANT
#define DIRETTA_SDK_VARIANT "unknown"
#endif

#ifndef DIRETTA_SDK_NOLOG
#define DIRETTA_SDK_NOLOG 0
#endif

#endif  // DIRETTA_BUILD_INFO_H
