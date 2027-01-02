// SPDX-License-Identifier: BSD-2-Clause-Patent
// pam_baldur_faceid.c: macOS OpenPAM module for sudo_local 2D front-camera convenience auth.
// Always fails safe (PAM_IGNORE) on SSH, unenrolled users, camera busy, or timeout so password fallback never breaks.
#define PAM_SM_AUTH
#include <security/pam_appl.h>
#include <security/pam_modules.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static const char *kHelperBin = "/usr/local/bin/baldur-faceid";
static const char *kStoreDir = "/Library/Application Support/BaldurFaceID";

static int validUser(const char *u)
{
  if (!u || !u[0] || strlen(u) > 64 || u[0] == '.') return 0;
  for (const char *p = u; *p; ++p) {
    const char c = *p;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
      return 0;
    }
  }
  return 1;
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
  (void)flags;
  (void)argc;
  (void)argv;

  // Never block remote SSH sessions waiting for the local tablet camera.
  if (getenv("SSH_CONNECTION") || getenv("SSH_CLIENT") || getenv("SSH_TTY")) {
    return PAM_IGNORE;
  }

  const char *user = NULL;
  if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !validUser(user)) {
    return PAM_IGNORE;
  }

  // Fast path: skip immediately if helper or user's enrolled face template does not exist.
  if (access(kHelperBin, X_OK) != 0) return PAM_IGNORE;
  char tplPath[256];
  int n = snprintf(tplPath, sizeof(tplPath), "%s/%s.json", kStoreDir, user);
  if (n <= 0 || (size_t)n >= sizeof(tplPath)) return PAM_IGNORE;
  struct stat st;
  if (stat(tplPath, &st) != 0 || !S_ISREG(st.st_mode)) return PAM_IGNORE;

  // Spawn baldur-faceid verify out-of-process so Vision/IOKit/ObjC never load into sudo's process.
  char *const childArgv[] = {
    (char *)kHelperBin,
    (char *)"verify",
    (char *)"--user",
    (char *)user,
    (char *)"--quiet",
    NULL
  };

  pid_t pid = -1;
  if (posix_spawn(&pid, kHelperBin, NULL, NULL, childArgv, environ) != 0 || pid <= 0) {
    return PAM_IGNORE;
  }

  // Hard 4-second ceiling on helper wait so sudo can never hang even if the camera stalls.
  int status = 0;
  for (int elapsedMs = 0; elapsedMs < 4000; elapsedMs += 25) {
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return PAM_SUCCESS;
      return PAM_IGNORE;
    }
    if (r < 0 && errno != EINTR) return PAM_IGNORE;
    usleep(25000);
  }

  kill(pid, SIGKILL);
  (void)waitpid(pid, &status, 0);
  return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
  (void)pamh;
  (void)flags;
  (void)argc;
  (void)argv;
  return PAM_SUCCESS;
}
