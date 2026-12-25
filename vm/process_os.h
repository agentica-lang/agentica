/*
 * The rules of command search that differ between systems: what is a path,
 * how PATH splits, which files may run, which names are refused; and whether
 * a child's stdout pipe can be read at once beside libuv. Port interface:
 * plain strings and descriptors, no VM values. Implemented by process_posix.c
 * and process_windows.c. Windows: `\` and drives in paths, `;` and quoted PATH
 * entries, only `.exe` and `.com` (no PATHEXT: `.bat` and `.cmd` need the
 * implicit shell `cmd.exe`), no name with a trailing dot or space or a `:`
 * that is not a drive (an alternate data stream), and no read beside libuv.
 */
#ifndef AGC_PROCESS_OS_H
#define AGC_PROCESS_OS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* True when the command names a path, which is not searched in PATH. */
bool agc_proc_is_path(const char *command, size_t size);

/* False for a command the system would read as another name (see above). */
bool agc_proc_name_ok(const char *command, size_t size);

/* The next nonempty entry of a PATH list. *cursor is the rest of the list
   (NULL at the end); *dir and *size give the entry, without quotes. */
bool agc_proc_next_dir(const char **cursor, const char **dir, size_t *size);

/* True when a file with this name may run as it is. */
bool agc_proc_suffix_ok(const char *path);

/* NULL-terminated suffixes to try, in order, on a name that has none that
   suffix_ok accepts. Empty on systems where every name may run. */
const char *const *agc_proc_suffixes(void);

/* The order of two environment variable names, as qsort and memcmp give it: 0 exactly when they are the same
   variable. Byte for byte on POSIX; on Windows the names as UTF-16, ignoring case as the system does (libuv's
   make_program_env sorts the child's block the same way). The VM sorts with it to find two names of one variable. */
int agc_proc_env_name_compare(const char *a, size_t asize, const char *b, size_t bsize);

/* True where two names that differ only in case are one variable (Windows), so a map may not hold both. */
bool agc_proc_env_case_blind(void);

/* True where agc_proc_read_now can read a pipe that libuv watches. On Windows libuv's overlapped read owns the pipe,
   so nothing is read beside it. */
bool agc_proc_drains(void);

/* True where a child can start in its own process group and a stop signals the whole group (POSIX). Windows has no
   process groups that a signal reaches: there a child started with `pgroup` is stopped alone. */
bool agc_proc_groups(void);

/* True where a stop of our own child that the system refuses for want of permission (libuv's UV_EPERM) means that the
   child is already exiting (Windows). TerminateProcess fails with ERROR_ACCESS_DENIED, which libuv gives as UV_EPERM,
   on a process that has terminated
   (https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-terminateprocess), and
   our handle, from CreateProcess, has PROCESS_ALL_ACCESS, so permission is never what is missing
   (https://learn.microsoft.com/en-us/windows/win32/procthread/process-security-and-access-rights). On POSIX an EPERM
   is a real refusal. */
bool agc_proc_denied_stop_is_exit(void);

/* True where a refused signal to a group (UV_EPERM) can mean that its processes have ended and only wait to be reaped
   (macOS): kill(2) leaves zombies out there, and gives EPERM when no process of the group was left to signal. Linux
   signals a zombie, so an EPERM is a real refusal. */
bool agc_proc_denied_group_may_be_exit(void);

/* True where a child can run on a pseudo-terminal (Linux and macOS). */
bool agc_proc_ptys(void);

/* Starts PATH with ARGV and ENV (never NULL), in CWD when not NULL, on a new pseudo-terminal of ROWS x COLS: a new
   session whose controlling terminal is the pty, which is also its stdin, stdout and stderr. On success FDS holds two
   descriptors of the master (close-on-exec, the caller's: one to read, one to write) and *PID the child. Returns 0 or
   a negated system error number, also when the exec fails. */
int agc_proc_pty_spawn(const char *path, char *const *argv, char *const *env, const char *cwd, int rows, int cols,
                       int fds[2], int *pid);

/* Reaps PID if it has exited, never waiting: true then, with *CODE its exit status or *SIGNAL the signal that ended
   it (the other 0). This and agc_proc_pty_spawn exist only where agc_proc_ptys is true. */
bool agc_proc_reap(int pid, int *code, int *signal);

/* Sets the window size of the pty whose master is FD, which sends the child SIGWINCH: 0 or a negated error number. */
int agc_proc_pty_resize(intptr_t fd, int rows, int cols);

/* Returned by agc_proc_read_now when the pipe holds nothing now. */
#define AGC_PROC_NOTHING INT64_MIN

/* One read of what the pipe holds now, never waiting: the bytes read, 0 at the end, AGC_PROC_NOTHING when nothing is
   there (always on Windows), or the system error number negated. fd is the pipe's descriptor (uv_os_fd_t). */
int64_t agc_proc_read_now(intptr_t fd, uint8_t *buf, size_t len);

/* The bytes that the pipe holds now, taking none (0 when the system cannot tell). fd as for agc_proc_read_now; on
   Windows an overlapped one, since a look at another waits for the read in progress. */
size_t agc_proc_held(intptr_t fd);

#endif
