/* Copyright (c) 2026 Nicholas Carroll. SPDX-License-Identifier: 0BSD */
#ifndef EMIL_COMPLETION_H
#define EMIL_COMPLETION_H

#include "emil.h"

void resetCompletionState(struct completionState *state);
/* TAB completion.  With one_word set, extend only to the next hyphen. */
void handleMinibufferCompletion(struct buffer *minibuf, enum promptType type,
				int one_word);
void cycleCompletion(struct buffer *minibuf, int direction);
int listAmbiguousBufferName(struct buffer *minibuf);

/* TAB completion in the shell prompt. */
void handleShellCompletion(struct buffer *minibuf);
void closeCompletionsBuffer(void);
/* Page the *Completions* popup.  Returns 0, doing nothing, unless 'cmd'
 * is a paging command and the popup is showing. */
int scrollCompletionsPopup(int cmd);
/* M-/ : complete the filename before point.  'again' is set when the
 * last command was this one too, and lists an ambiguous name. */
void completeFilename(struct buffer *buf, int again);
void replaceMinibufferText(struct buffer *minibuf, const char *text);

#endif
