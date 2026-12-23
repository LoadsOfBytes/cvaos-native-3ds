/* The port's version (semantic versioning; CHANGELOG.md): on the title
 * screen, in the log and in the .3dsx. The Makefile reads it from here.
 * A release is the commit tagged v<version>. */
#ifndef CVAOS_VERSION_H
#define CVAOS_VERSION_H

#define CVAOS_VERSION "0.1.2"

/* as shown: a development build is marked */
#ifdef CVAOS_DEV
#define CVAOS_VERSION_SHOWN CVAOS_VERSION "-dev"
#else
#define CVAOS_VERSION_SHOWN CVAOS_VERSION
#endif

#endif
