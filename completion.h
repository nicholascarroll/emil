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
void replaceMinibufferText(struct buffer *minibuf, const char *text);

#endif
