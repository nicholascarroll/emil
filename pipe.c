/* Copyright (c) 2021 chameleon, 2026 Nicholas Carroll.
 * SPDX-License-Identifier: MIT */

#include "util.h"

#ifndef EMIL_DISABLE_SHELL

/* Feature test macros must precede all system headers so that
 * fileno, fdopen, kill etc. are declared on strict platforms
 * (OpenIndiana / Solaris). */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200112L
#endif
#ifdef __sun
#ifndef __EXTENSIONS__
#define __EXTENSIONS__ 1
#endif
#endif

#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "buffer.h"
#include "dbuf.h"
#include "emil.h"
#include "mutate.h"
#include "display.h"
#include "message.h"
#include "fileio.h"
#include "pipe.h"
#include "prompt.h"
#include "region.h"
#include "emil_subprocess.h"
#include "unicode.h"
#include "util.h"
#include <errno.h>

static const uint8_t *cmd;

/* Interrupt source watched during a running command.  The editor
 * uses the terminal (STDIN_FILENO); tests substitute their own
 * pipe via pipeCommandCaptureIntr, and -1 disables interruption. */
static int pipe_intr_fd = STDIN_FILENO;

/* 1 if the most recent transformerPipeCmd run was cancelled (as
 * opposed to failing).  Read by pipeCommandCaptureIntr. */
static int pipe_last_canceled;

/* 1 while the editor (not a test) is running a command, so the pump
 * may write status messages to the screen. */
static int pipe_interactive;

/* The terminal while a command runs.*/
static int intr_pipe[2] = { -1, -1 };

static void handleCommandSigint(int sig) {
	(void)sig;
	int saved = errno;
	uint8_t g = 0x07;
	IGNORE_RETURN(write(intr_pipe[1], &g, 1));
	errno = saved;
}

struct cmd_terminal {
	struct termios saved;
	struct sigaction old_int;
	int active;
};

static void closeIntrPipe(void) {
	for (int i = 0; i < 2; i++) {
		if (intr_pipe[i] >= 0)
			close(intr_pipe[i]);
		intr_pipe[i] = -1;
	}
}

/* Returns the fd to watch for C-g, or -1 if the terminal could not be
 * handed over (the caller then falls back to reading it directly). */
static int releaseTerminal(struct cmd_terminal *ct) {
	ct->active = 0;
	if (pipe(intr_pipe) == -1) {
		intr_pipe[0] = intr_pipe[1] = -1;
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		fcntl(intr_pipe[i], F_SETFD, FD_CLOEXEC);
		fcntl(intr_pipe[i], F_SETFL, O_NONBLOCK);
	}
	if (tcgetattr(STDIN_FILENO, &ct->saved) == -1) {
		closeIntrPipe();
		return -1;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handleCommandSigint;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0; /* no SA_RESTART: let select() see EINTR */
	if (sigaction(SIGINT, &sa, &ct->old_int) == -1) {
		closeIntrPipe();
		return -1;
	}

#ifdef _POSIX_VDISABLE
	cc_t off = _POSIX_VDISABLE;
#else
	long v = fpathconf(STDIN_FILENO, _PC_VDISABLE);
	cc_t off = (cc_t)(v == -1 ? 0 : v);
#endif
	struct termios t = ct->saved;
	t.c_lflag |= ISIG;
	t.c_cc[VINTR] = 0x07; /* C-g */
	t.c_cc[VQUIT] = off;
	t.c_cc[VSUSP] = off;
#ifdef VDSUSP
	t.c_cc[VDSUSP] = off;
#endif
	if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == -1) {
		sigaction(SIGINT, &ct->old_int, NULL);
		closeIntrPipe();
		return -1;
	}
	ct->active = 1;
	return intr_pipe[0];
}

static void reclaimTerminal(struct cmd_terminal *ct) {
	if (!ct->active)
		return;
	/* Turn ISIG off before restoring the old SIGINT disposition, so
	 * no C-g can arrive while SIGINT is at its default (fatal). */
	IGNORE_RETURN(tcsetattr(STDIN_FILENO, TCSANOW, &ct->saved));
	IGNORE_RETURN(tcflush(STDIN_FILENO, TCIFLUSH)); /* drop type-ahead */
	sigaction(SIGINT, &ct->old_int, NULL);
	closeIntrPipe();
	ct->active = 0;
}

/* stderr bytes kept for the status line; the rest is drained. */
#define STDERR_KEEP 4096

/* Pump 'input' into sp's stdin while draining its stdout into 'out'
 * and its stderr into 'err' (the first STDERR_KEEP bytes; 'err' may
 * be NULL to discard it all), using select() so no side can deadlock
 * on a full pipe (~64 KB).  Closes and NULLs
 * sp->stdin_file once input is exhausted so the child sees EOF (and
 * join/destroy don't close it again).  'input' may be NULL for
 * commands that take no stdin.
 *
 * If intr_fd >= 0 it is watched for C-g (0x07); any other byte is
 * consumed and discarded (type-ahead during a synchronous command
 * is dropped, as in Emacs).
 *
 *   1st C-g: SIGINT to the child's process group, stop feeding
 *            stdin, keep draining until the pipes reach EOF.
 *   2nd C-g: SIGKILL to the group (for children that ignore or
 *            trap SIGINT).
 *   3rd C-g: abandon the pipes entirely (a child unkillable even
 *            by SIGKILL is in uninterruptible sleep on a dead
 *            filesystem; the editor must not be wedged by it).
 *
 * Returns 0 if the command ran to completion, nonzero (the stage
 * reached) if cancelled. */
static int pumpSubprocessIO(struct subprocess_s *sp, uint8_t *input,
			    struct dbuf *out, struct dbuf *err, int intr_fd) {
	int in_fd = sp->stdin_file ? fileno(sp->stdin_file) : -1;
	int out_fd = sp->stdout_file ? fileno(sp->stdout_file) : -1;
	int err_fd = sp->stderr_file ? fileno(sp->stderr_file) : -1;

	size_t in_len = input ? strlen((char *)input) : 0;
	size_t in_off = 0;

	if (in_fd >= 0)
		fcntl(in_fd, F_SETFL, O_NONBLOCK);

	int out_open = (out_fd >= 0);
	int err_open = (err_fd >= 0);
	int cancel_stage = 0;

	while (out_open || err_open || (cancel_stage == 0 && in_off < in_len)) {
		/* Nothing left to write (or cancelled): close stdin
		 * so the child sees EOF. */
		if (sp->stdin_file && (cancel_stage > 0 || in_off >= in_len)) {
			fclose(sp->stdin_file);
			sp->stdin_file = NULL;
			in_fd = -1;
		}

		fd_set rfds, wfds;
		FD_ZERO(&rfds);
		FD_ZERO(&wfds);
		int maxfd = -1;
		if (out_open) {
			FD_SET(out_fd, &rfds);
			if (out_fd > maxfd)
				maxfd = out_fd;
		}
		if (err_open) {
			FD_SET(err_fd, &rfds);
			if (err_fd > maxfd)
				maxfd = err_fd;
		}
		if (intr_fd >= 0) {
			FD_SET(intr_fd, &rfds);
			if (intr_fd > maxfd)
				maxfd = intr_fd;
		}
		int want_write =
			(cancel_stage == 0 && in_fd >= 0 && in_off < in_len);
		if (want_write) {
			FD_SET(in_fd, &wfds);
			if (in_fd > maxfd)
				maxfd = in_fd;
		}
		if (maxfd < 0)
			break;

		if (select(maxfd + 1, &rfds, want_write ? &wfds : NULL, NULL,
			   NULL) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		uint8_t io[4096];
		if (intr_fd >= 0 && FD_ISSET(intr_fd, &rfds)) {
			ssize_t n = read(intr_fd, io, sizeof(io));
			if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
				; /* retry next iteration */
			} else if (n <= 0) {
				intr_fd = -1; /* source gone: stop watching */
			} else {
				for (ssize_t i = 0; i < n; i++) {
					if (io[i] != 0x07) /* not C-g */
						continue;
					cancel_stage++;
					if (cancel_stage == 1) {
						subprocess_signal(sp, SIGINT);
						if (pipe_interactive) {
							setStatusMessage(
								"Interrupt sent — C-g again to force kill.");
							refreshScreen();
						}
					} else if (cancel_stage == 2) {
						subprocess_signal(sp, SIGKILL);
					}
				}
				if (cancel_stage >= 3)
					break; /* abandon unkillable child */
			}
		}
		if (out_open && FD_ISSET(out_fd, &rfds)) {
			ssize_t n = read(out_fd, io, sizeof(io));
			if (n > 0)
				dbuf_append(out, io, (int)n);
			else if (n < 0 && (errno == EINTR || errno == EAGAIN))
				; /* interrupted: retry next iteration */
			else
				out_open = 0;
		}
		if (err_open && FD_ISSET(err_fd, &rfds)) {
			/* Keep the start; drain the rest so the child never blocks. */
			ssize_t n = read(err_fd, io, sizeof(io));
			if (n > 0 && err && err->len < STDERR_KEEP) {
				int room = STDERR_KEEP - err->len;
				dbuf_append(err, io, n < room ? (int)n : room);
			} else if (n < 0 && (errno == EINTR || errno == EAGAIN))
				; /* interrupted: retry next iteration */
			else if (n <= 0)
				err_open = 0;
		}
		if (want_write && FD_ISSET(in_fd, &wfds)) {
			ssize_t n =
				write(in_fd, input + in_off, in_len - in_off);
			if (n > 0)
				in_off += (size_t)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				in_off = in_len; /* child closed stdin
						  * (SIGPIPE is ignored) */
		}
	}

	if (sp->stdin_file) {
		fclose(sp->stdin_file);
		sp->stdin_file = NULL;
	}
	return cancel_stage;
}

static void reportShellResult(int status, int out_len, const struct dbuf *err) {
	int elen = err->len;
	while (elen > 0 &&
	       (err->buf[elen - 1] == '\n' || err->buf[elen - 1] == '\r'))
		elen--;

	if (elen > 0) {
		char text[sizeof(E.statusmsg) - 32];
		size_t used = utf8SanitizeLine(err->buf, (size_t)elen, text,
					       sizeof(text) - 3);
		if (used < (size_t)elen)
			emil_strlcat(text, "...", sizeof(text));
		if (status != 0)
			setStatusMessage("Exit %d: %s", status, text);
		else
			setStatusMessage("%s", text);
		return;
	}

	if (out_len == 0) {
		if (status == 0)
			setStatusMessage(
				"(Shell command succeeded with no output)");
		else
			setStatusMessage(
				"(Shell command failed with code %d and no output)",
				status);
		return;
	}

	if (status != 0)
		setStatusMessage("Shell command exited with status %d", status);
	else
		setStatusMessage("Read %d bytes", out_len);
}

/* Output refused as not being text, kept until it has been offered to a
 * file, and the line the first fault is on. */
static struct dbuf refused = DBUF_INIT;
static int refused_line;
static int refused_nul;

/* 1-based line of the first invalid UTF-8 in 's', or 0 if it is valid.
 * A newline is never part of a longer sequence, so lines can be
 * checked one at a time. */
static int invalidUTF8Line(const uint8_t *s, int len) {
	int line = 1;
	for (int i = 0; i < len; line++) {
		const uint8_t *nl = memchr(s + i, '\n', (size_t)(len - i));
		int n = nl ? (int)(nl - (s + i)) + 1 : len - i;
		if (!utf8_validate(s + i, n))
			return line;
		i += n;
	}
	return 0;
}

static void reportRefused(void) {
	setStatusMessage(refused_nul ? "Shell output contains null bytes" :
				       "Shell output contains invalid UTF-8");
}

/* Returns 0 if all of 'refused' reached the file. */
static int writeRefused(const char *name) {
	char *path = expandTilde(name);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	free(path);
	if (fd == -1)
		return -1;
	int failed = writeAll(fd, refused.buf, (size_t)refused.len) == -1;
	if (close(fd) == -1)
		failed = 1;
	return failed ? -1 : 0;
}

/* Let the user keep output that cannot be shown, exactly as it came. */
static void offerRefused(void) {
	reportRefused();
	/* A macro must not stop to ask. */
	if (E.recording || E.playback)
		return;

	char msg[128];
	snprintf(msg, sizeof(msg), "%s (line %d). Write to file? (y or n)",
		 refused_nul ? "Output has null bytes" : "Output is not UTF-8",
		 refused_line);
	const char *prompt = "Write output to: ";
	int asking = confirmYN(msg);
	while (asking) {
		char *name = (char *)editorPrompt(prompt, PROMPT_FILES, NULL);
		if (name == NULL || name[0] == '\0') {
			asking = 0;
		} else if (confirmOverwrite(name)) {
			if (writeRefused(name) == 0) {
				setStatusMessage("Wrote %d bytes to %s",
						 refused.len, name);
				free(name);
				return;
			}
			prompt = "Cannot write there. Write output to: ";
		}
		free(name);
	}
	reportRefused();
}

static uint8_t *transformerPipeCmd(uint8_t *input) {
	dbuf_free(&refused);
	pipe_last_canceled = 0;
	/* Using sh -c lets us use pipes and stuff and takes care of quoting. */
	const char *command_line[4] = { "/bin/sh", "-c", (const char *)cmd,
					NULL };
	struct subprocess_s subprocess;
	int result = subprocess_create(command_line,
				       subprocess_option_inherit_environment,
				       &subprocess);
	if (result) {
		setStatusMessage(
			"Shell command failed: unable to create subprocess");
		return NULL;
	}
	/* Pump region text in and command output out concurrently;
	 * see pumpSubprocessIO for why this must be interleaved.
	 * pipe_intr_fd (the terminal in the editor) is watched so C-g
	 * cancels a long-running command without losing the session. */
	struct dbuf d = DBUF_INIT;
	struct dbuf e = DBUF_INIT;
	struct cmd_terminal ct = { .active = 0 };
	int intr_fd = pipe_intr_fd;
	if (intr_fd == STDIN_FILENO) {
		int fd = releaseTerminal(&ct);
		if (fd >= 0)
			intr_fd = fd;
	}
	pipe_interactive = (pipe_intr_fd == STDIN_FILENO);
	int canceled =
		(pumpSubprocessIO(&subprocess, input, &d, &e, intr_fd) != 0);
	pipe_interactive = 0;
	reclaimTerminal(&ct);

	pipe_last_canceled = canceled;
	if (canceled) {
		/* Reap without blocking. */
		for (int i = 0; i < 20; i++) {
			if (subprocess_tryjoin(&subprocess, NULL) != 0)
				break;
			struct timeval nap = { 0, 100000 };
			select(0, NULL, NULL, NULL, &nap);
		}
		subprocess_destroy(&subprocess);
		dbuf_free(&d);
		dbuf_free(&e);
		setStatusMessage("Canceled.");
		return NULL;
	}

	/* Join process */
	int sub_ret;
	if (subprocess_join(&subprocess, &sub_ret) != 0) {
		setStatusMessage(
			"Shell command failed: error waiting for subprocess");
		subprocess_destroy(&subprocess);
		dbuf_free(&d);
		dbuf_free(&e);
		return NULL;
	}

	/* A failing command still returns what it wrote to stdout. */
	reportShellResult(sub_ret, d.len, &e);
	dbuf_free(&e);
	subprocess_destroy(&subprocess);

	/* Reject output containing NUL bytes or invalid UTF-8.*/
	if (d.len > 0) {
		const uint8_t *nul = memchr(d.buf, '\0', (size_t)d.len);
		refused_nul = nul != NULL;
		refused_line = refused_nul ? 1 : invalidUTF8Line(d.buf, d.len);
		for (const uint8_t *p = d.buf; nul && p < nul; p++)
			refused_line += *p == '\n';
		if (refused_line) {
			refused = d;
			reportRefused();
			return NULL;
		}
	}
	return dbuf_detach(&d, NULL);
}

/* Run 'command' through /bin/sh -c with optional 'input' on stdin,
 * returning captured stdout (caller frees, NULL on spawn failure).
 * Thin wrapper over the static transformerPipeCmd for testing.*/
uint8_t *pipeCommandCapture(const uint8_t *command, uint8_t *input) {
	return pipeCommandCaptureIntr(command, input, -1, NULL);
}

/* As pipeCommandCapture, but watching intr_fd for C-g cancellation.
 * *out_canceled (if non-NULL) is set to 1 when the command was
 * cancelled, 0 otherwise. */
uint8_t *pipeCommandCaptureIntr(const uint8_t *command, uint8_t *input,
				int intr_fd, int *out_canceled) {
	int saved_intr = pipe_intr_fd;
	pipe_intr_fd = intr_fd;
	cmd = command;
	uint8_t *out = transformerPipeCmd(input);
	cmd = NULL;
	pipe_intr_fd = saved_intr;
	if (out_canceled)
		*out_canceled = pipe_last_canceled;
	return out;
}

uint8_t *editorPipe(int useRegion) {
	cmd = NULL;
	int replaceRegion = E.uarg;
	E.uarg = 0;
	uint8_t *owned = editorPrompt("Shell: ", PROMPT_SHELL, NULL);
	cmd = owned;

	if (owned == NULL) {
		setStatusMessage("Canceled shell command.");
	} else if (useRegion) {
		if (replaceRegion) {
			transformRegion(transformerPipeCmd);
			// unmark region
			E.buf->markx = -1;
			E.buf->marky = -1;
			free(owned);
			return NULL;
		} else {
			// 1. Extract the selected region
			if (markInvalid()) {
				setStatusMessage("Mark invalid.");
				free(owned);
				return NULL;
			}

			copyRegion(); // E.kill.str now holds the selected text

			// 2. Pass the extracted text to transformerPipeCmd
			uint8_t *result = transformerPipeCmd(E.kill.str);

			free(owned);
			return result;
		}
	} else {
		uint8_t *result = transformerPipeCmd(NULL);
		free(owned);
		return result;
	}

	free(owned);
	return NULL;
}

/* Singleton buffer: clear any content left over from the previous
 * run and reset cursor/mark so stale positions don't dangle past the
 * new content, then show it in a window. */
static void showOutputBuffer(const char *name, const uint8_t *data, size_t len,
			     int read_only) {
	struct buffer *buf = findOrCreateSpecialBuffer(name);
	struct mutateRebuild rebuild = mutateRebuildBegin(buf);
	buf->cx = 0;
	buf->cy = 0;
	buf->markx = -1;
	buf->marky = -1;
	buf->mark_active = 0;
	if (read_only)
		buf->read_only = 1;

	bufferLoadBlob(buf, data, len, 0);
	mutateRebuildEnd(buf, &rebuild);
	if (len > 0)
		markBufferDirty(buf);
	updateBuffer(buf);

	int existing = findBufferWindow(buf);
	if (existing >= 0) {
		int curIdx = windowFocusedIdx();
		if (existing != curIdx) {
			struct window *cur = E.windows[curIdx];
			cur->cx = cur->buf->cx;
			cur->cy = cur->buf->cy;
			cur->focused = 0;
			E.windows[existing]->focused = 1;
		}
		E.buf = buf;
		synchronizeBufferCursor(buf, E.windows[existing]);
	} else {
		int idx = windowFocusedIdx();
		E.windows[idx]->buf = buf;
		E.buf = buf;
	}
	refreshScreen();
}

void pipeCmd(int useRegion) {
	uint8_t *pipeOutput = editorPipe(useRegion);
	if (refused.len > 0) {
		offerRefused();
		dbuf_free(&refused);
	}
	if (pipeOutput != NULL && pipeOutput[0] == '\0') {
		/* Nothing on stdout: leave the windows alone. */
		free(pipeOutput);
		return;
	}
	if (pipeOutput != NULL) {
		size_t outputLen = strlen((char *)pipeOutput);

		showOutputBuffer("*Shell Output*", pipeOutput, outputLen, 0);
		free(pipeOutput);
	}
}

void diffBufferWithFile(void) {
	struct buffer *bufr = E.buf;
	if (bufr->filename == NULL) {
		setStatusMessage("Buffer has no file");
		return;
	}

	if (!bufr->dirty && !bufr->external_mod) {
		setStatusMessage("Buffer matches file");
		return;
	}

	/* Write the current buffer contents to a temp file.
	 * Use TMPDIR/TMP/TEMP for portability (MSYS2, etc). */
	const char *td = getenv("TMPDIR");
	if (!td || !*td)
		td = getenv("TMP");
	if (!td || !*td)
		td = getenv("TEMP");
	if (!td || !*td)
		td = "/tmp";
	size_t tdlen = strlen(td);
	/* td + "/emil-diff-XXXXXX" + NUL */
	char *tmpname = xmalloc(tdlen + 18);
	memcpy(tmpname, td, tdlen);
	memcpy(tmpname + tdlen, "/emil-diff-XXXXXX", 18); /* includes NUL */
	int fd = mkstemp(tmpname);
	if (fd == -1) {
		free(tmpname);
		setStatusMessage("Diff failed: cannot create temp file");
		return;
	}

	size_t buflen;
	char *bufstr = rowsToString(bufr, &buflen);
	size_t total = 0;
	while (total < buflen) {
		ssize_t n = write(fd, bufstr + total, buflen - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			unlink(tmpname);
			free(tmpname);
			free(bufstr);
			setStatusMessage("Diff failed: write error");
			return;
		}
		total += n;
	}
	close(fd);
	free(bufstr);

	/* Run diff directly, no shell. Avoids filename quoting issues.*/
	char *iopath = expandTilde(bufr->filename);
	const char *command_line[5] = { "diff", "-u", iopath, tmpname, NULL };
	struct subprocess_s subprocess;
	int result =
		subprocess_create(command_line,
				  subprocess_option_inherit_environment |
					  subprocess_option_search_user_path,
				  &subprocess);
	if (result) {
		unlink(tmpname);
		free(tmpname);
		free(iopath);
		setStatusMessage("Diff failed: cannot create subprocess");
		return;
	}
	free(iopath);

	/* diff takes no stdin, but its stdout must be drained BEFORE
	 * joining: a diff larger than the pipe capacity (~64 KB) blocks
	 * the child on write, and waitpid never returns. */
	struct dbuf d = DBUF_INIT;
	pumpSubprocessIO(&subprocess, NULL, &d, NULL, -1);

	int sub_ret = -1;
	subprocess_join(&subprocess, &sub_ret);

	int output_len;
	char *output = (char *)dbuf_detach(&d, &output_len);

	subprocess_destroy(&subprocess);
	unlink(tmpname);
	free(tmpname);
	if (!utf8_validate((const uint8_t *)output, output_len)) {
		setStatusMessage("Diff output contains invalid UTF-8");
		free(output);
		return;
	}

	/* diff returns 0 = identical, 1 = differences, 2 = error */
	if (sub_ret == 0) {
		free(output);
		setStatusMessage("No differences");
		return;
	}

	if (sub_ret >= 2 || output_len == 0) {
		free(output);
		setStatusMessage("Diff failed (exit status %d)", sub_ret);
		return;
	}

	showOutputBuffer("*Diff*", (const uint8_t *)output, (size_t)output_len,
			 1);
	free(output);
}

#else /* EMIL_DISABLE_SHELL */

#include "emil.h"
#include "message.h"

void pipeCmd(int useRegion) {
	(void)useRegion; /* unused parameter */
	setStatusMessage("Shell integration disabled at build time.");
}

void diffBufferWithFile(void) {
	setStatusMessage("Shell integration disabled at build time.");
}

uint8_t *pipeCommandCapture(const uint8_t *command, uint8_t *input) {
	(void)command;
	(void)input;
	setStatusMessage("Shell integration disabled at build time.");
	return NULL;
}

uint8_t *pipeCommandCaptureIntr(const uint8_t *command, uint8_t *input,
				int intr_fd, int *out_canceled) {
	(void)command;
	(void)input;
	(void)intr_fd;
	if (out_canceled)
		*out_canceled = 0;
	setStatusMessage("Shell integration disabled at build time.");
	return NULL;
}

#endif /* EMIL_DISABLE_SHELL */
