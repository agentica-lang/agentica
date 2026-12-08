/*
 * The POSIX side of System.os: the sysname that uname(2) gives. It fails
 * when uname fails or the name does not fit the buffer.
 * Adapter for system_os.h.
 */
#ifndef _WIN32
#include "system_os.h"

#include <string.h>
#include <sys/utsname.h>

bool agc_system_sysname(char *out, size_t size) {
  struct utsname info;
  if (uname(&info) == -1 || strlen(info.sysname) >= size) return false;
  strcpy(out, info.sysname);
  return true;
}
#endif
