/*
 * A child process for a C test of something that ends the process (an abort, a fault): agc_test_child. Apart from
 * test_support.h, as <sys/wait.h> declares `wait`, a name that tests use. POSIX only.
 */
#ifndef AGC_TEST_CHILD_H
#define AGC_TEST_CHILD_H

#include <assert.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

/* Runs RUN(ARG) in a child process, which then exits 0. What the child wrote to stderr goes to TEXT (CAP bytes with
   the end), and the result is its wait status. */
static inline int agc_test_child(void (*run)(void *arg), void *arg, char *text, size_t cap) {
  int out[2];
  assert(pipe(out) == 0);
  fflush(NULL);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    dup2(out[1], 2);
    run(arg);
    _exit(0);
  }
  close(out[1]);
  size_t n = 0;
  ssize_t got;
  while (n < cap - 1 && (got = read(out[0], text + n, cap - 1 - n)) > 0) n += (size_t)got;
  text[n] = 0;
  close(out[0]);
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  return status;
}

#endif
