/*
  Minimal compatibility shim for MSVC, force-included with /FI by the build
  (see CMakeLists.txt). It exists so the sources can keep using the POSIX
  spellings they already use everywhere else instead of growing an #ifdef at
  every call site.

  MSVC has no <strings.h>: strcasecmp/strncasecmp are _stricmp/_strnicmp.
  A wrapper header named strings.h would be the other option, but it would
  shadow the real one on MinGW and on any MSVC user who has one, and would
  quietly change behaviour for code that includes it expecting more than the
  two functions. Macros are narrower.
*/
#ifndef SDLOP_MSVC_COMPAT_H
#define SDLOP_MSVC_COMPAT_H

#if defined(_MSC_VER)

#include <string.h>

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif

#endif /* _MSC_VER */

#endif /* SDLOP_MSVC_COMPAT_H */
