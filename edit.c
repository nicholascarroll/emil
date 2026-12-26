/* Copyright (c) 2021 chameleon, 2026 Nicholas Carroll.
 * SPDX-License-Identifier: MIT */
#include "edit.h"
#include "adjust.h"
#include "buffer.h"
#include "message.h"
#include "emil.h"
#include "history.h"
#include "keymap.h"
#include "motion.h"
#include "dbuf.h"
#include "mutate.h"
#include "prompt.h"
#include "region.h"
#include "transform.h"
#include "undo.h"
#include "unicode.h"
#include "util.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* Character insertion */

/* Insert 'len' bytes of 'text' 'times' times at point, recording undo,
 * and leave point after the insertion. */
static void insertRepeat(struct buffer *buf, const uint8_t *text, int len,
			 int times) {
	int ex, ey;

	if (times == 1) {
		mutateInsertChar(buf, buf->cx, buf->cy, text, len, &ex, &ey);
	} else {
		struct dbuf d = DBUF_INIT;
		for (int i = 0; i < times; i++)
			dbuf_append(&d, text, len);
		mutateInsert(buf, buf->cx, buf->cy, d.buf, d.len, &ex, &ey);
		dbuf_free(&d);
	}
	buf->cx = ex;
	buf->cy = ey;
}

void insertUnicode(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;
	insertRepeat(E.buf, E.unicode, E.nunicode, UARG_COUNT(count));
}

/* Insert 'c' 'count' times at point, recording undo.  This is the
 * undoable typing path. */
void selfInsert(struct buffer *bufr, int c, int count) {
	if (rejectIfReadOnly(bufr))
		return;

	bufr->mark_active = 0;

	if (count <= 0)
		count = 1;

	uint8_t byte = (uint8_t)c;
	insertRepeat(bufr, &byte, 1, count);
}

/* Line operations */

void insertNewline(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	const uint8_t nl = '\n';
	insertRepeat(E.buf, &nl, 1, UARG_COUNT(count));
}

void openLine(int count) {
	if (count <= 0)
		count = 1;

	for (int i = 0; i < count; i++) {
		int ccx = E.buf->cx;
		int ccy = E.buf->cy;
		insertNewline(1);
		E.buf->cx = ccx;
		E.buf->cy = ccy;
	}
}

void insertNewlineAndIndent(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	if (count <= 0)
		count = 1;

	for (int j = 0; j < count; j++) {
		insertNewline(1);
		erow *prev = &E.buf->row[E.buf->cy - 1];
		int i = 0;
		while (i < prev->size && (prev->chars[i] == ' ' ||
					  prev->chars[i] == KEY_CTRL('i'))) {
			uint8_t c = prev->chars[i];
			int ex, ey;
			mutateInsertChar(E.buf, E.buf->cx, E.buf->cy, &c, 1,
					 &ex, &ey);
			E.buf->cx = ex;
			E.buf->cy = ey;
			prev = &E.buf->row[E.buf->cy - 1];
			i++;
		}
	}
}

/* Indentation */

void unindent(int rept) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	struct erow *row = &E.buf->row[E.buf->cy];

	/* Calculate size of unindent */
	/* NB: trunc is bounded by the NUL terminator at chars[size],
	 * which always mismatches '\t'. */
	int times = UARG_COUNT(rept);
	int trunc = 0;
	for (int i = 0; i < times; i++) {
		if (row->chars[trunc] != '\t')
			break;
		trunc++;
	}

	if (trunc == 0)
		return;

	mutateDelete(E.buf, 0, E.buf->cy, trunc, E.buf->cy);

	/* If the cursor sat inside the removed indentation (cx < trunc),
	 * the unconditional subtraction drove cx negative, and any
	 * subsequent row->chars[cx] access read out of bounds. */
	E.buf->cx -= trunc;
	if (E.buf->cx < 0)
		E.buf->cx = 0;
}

/* Character deletion */

void delChar(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		if (E.buf->cy == E.buf->numrows - 1 &&
		    E.buf->cx == E.buf->row[E.buf->cy].size)
			return;

		erow *row = &E.buf->row[E.buf->cy];
		if (E.buf->cx == row->size) {
			/* Deleting the row separator joins the next row
			 * onto this one. */
			mutateDeleteChar(E.buf, E.buf->cx, E.buf->cy, 0,
					 E.buf->cy + 1);
		} else {
			/* A truncated sequence at the end of the row is only
			 * as long as what's left of the row. */
			int n = utf8_nBytes(row->chars[E.buf->cx]);
			if (n > row->size - E.buf->cx)
				n = row->size - E.buf->cx;
			mutateDeleteChar(E.buf, E.buf->cx, E.buf->cy,
					 E.buf->cx + n, E.buf->cy);
		}
	}
}

void backSpace(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	if (E.buf->mark_active && !markInvalidBuf(E.buf)) {
		if (E.buf->rectangle_mode) {
			killRectangle();
			E.buf->rectangle_mode = 0;
		} else {
			deleteRange(E.buf, E.buf->cx, E.buf->cy, E.buf->markx,
				    E.buf->marky, 0);
		}
		E.buf->mark_active = 0;
		return;
	}

	E.buf->mark_active = 0;
	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		if (E.buf->cy == 0 && E.buf->cx == 0)
			return;

		erow *row = &E.buf->row[E.buf->cy];
		if (E.buf->cx > 0) {
			/* Walk back over any UTF-8 continuation bytes so
			 * the whole character is one deletion. */
			int to = E.buf->cx;
			int from = to;
			do {
				from--;
			} while (from > 0 && utf8_isCont(row->chars[from]));
			mutateDeleteChar(E.buf, from, E.buf->cy, to, E.buf->cy);
			E.buf->cx = from;
		} else {
			/* Joining onto the previous row deletes the
			 * separator between them. */
			int prevy = E.buf->cy - 1;
			int prevx = E.buf->row[prevy].size;
			mutateDeleteChar(E.buf, prevx, prevy, 0, E.buf->cy);
			E.buf->cx = prevx;
			E.buf->cy = prevy;
		}
	}
}

/* Word transformations */

void wordTransform(int times, uint8_t *(*transformer)(uint8_t *)) {
	times = UARG_COUNT(times);
	int icx = E.buf->cx;
	int icy = E.buf->cy;
	int ex = icx;
	int ey = icy;
	for (int i = 0; i < times; i++) {
		forwardWordEnd(E.buf, &ex, &ey);
	}
	/* No word ahead: nothing to transform. */
	if (ex == icx && ey == icy)
		return;
	transformRange(E.buf, icx, icy, ex, ey, transformer);
}

/* M-- variant: transform the word before point.*/
static void wordTransformBackward(uint8_t *(*transformer)(uint8_t *)) {
	int icx = E.buf->cx;
	int icy = E.buf->cy;
	int sx = icx, sy = icy;
	backwardWordEnd(E.buf, &sx, &sy);
	if (sx == icx && sy == icy)
		return; /* no word before point */
	transformRange(E.buf, sx, sy, icx, icy, transformer);
}

static void caseWord(int uarg, uint8_t *(*transformer)(uint8_t *)) {
	if (uarg == UARG_REVERSE)
		wordTransformBackward(transformer);
	else
		wordTransform(uarg, transformer);
}

void upcaseWord(int uarg) {
	caseWord(uarg, transformerUpcase);
}

void downcaseWord(int uarg) {
	caseWord(uarg, transformerDowncase);
}

void capitalCaseWord(int uarg) {
	caseWord(uarg, transformerCapitalCase);
}

/* Word deletion */

static void deleteByWord(int count,
			 void (*boundary)(struct buffer *, int *, int *)) {
	if (rejectIfReadOnly(E.buf))
		return;
	E.buf->mark_active = 0;
	int startx = E.buf->cx;
	int starty = E.buf->cy;
	int endx = startx;
	int endy = starty;
	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		int nx = endx;
		int ny = endy;
		boundary(E.buf, &nx, &ny);
		if (nx == endx && ny == endy)
			break;
		endx = nx;
		endy = ny;
	}
	if (endx == startx && endy == starty)
		return;
	deleteRange(E.buf, startx, starty, endx, endy, 1);
}

void deleteWord(int count) {
	deleteByWord(count, forwardWordEnd);
}

void backspaceWord(int count) {
	deleteByWord(count, backwardWordEnd);
}

/* Character/word transposition */

/* M-- M-t */
static void transposeWordsBackward(void) {
	/* Checked here, not just in transformRange: the point
	 * repositioning below must not run against a refused edit. */
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;
	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	int icx = E.buf->cx, icy = E.buf->cy;

	/* W2 = word ending at or before point. */
	int s2x = icx, s2y = icy;
	backwardWordEnd(E.buf, &s2x, &s2y);
	if (s2x == icx && s2y == icy) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* W1 = word before W2. */
	int s1x = s2x, s1y = s2y;
	backwardWordEnd(E.buf, &s1x, &s1y);
	if (s1x == s2x && s1y == s2y) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* End of W2. */
	int e2x = s2x, e2y = s2y;
	forwardWordEnd(E.buf, &e2x, &e2y);

	transformRange(E.buf, s1x, s1y, e2x, e2y, transformerTransposeWords);

	/* Point after the dragged word, which is now the first word of
	 * the transformed region. */
	E.buf->cx = s1x;
	E.buf->cy = s1y;
	forwardWordEnd(E.buf, &E.buf->cx, &E.buf->cy);
}

void transposeWords(int uarg) {
	if (uarg == UARG_REVERSE) {
		transposeWordsBackward();
		return;
	}

	E.buf->mark_active = 0;
	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	if (E.buf->cx == 0 && E.buf->cy == 0) {
		setStatusMessage("Beginning of buffer");
		return;
	} else if (E.buf->cy == E.buf->numrows - 1 &&
		   E.buf->cx == E.buf->row[E.buf->cy].size) {
		setStatusMessage("End of buffer");
		return;
	}

	int startcx = E.buf->cx, startcy = E.buf->cy;
	int endcx = E.buf->cx, endcy = E.buf->cy;
	backwardWordEnd(E.buf, &startcx, &startcy);
	forwardWordEnd(E.buf, &endcx, &endcy);
	if ((startcx == E.buf->cx && E.buf->cy == startcy) ||
	    (endcx == E.buf->cx && E.buf->cy == endcy)) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	transformRange(E.buf, startcx, startcy, endcx, endcy,
		       transformerTransposeWords);
}

/* M-- C-t */
static void transposeCharsBackward(void) {
	/* Checked here, not just in transformRange: the point
	 * repositioning below must not run against a refused edit. */
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;
	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	erow *row = &E.buf->row[E.buf->cy];

	/* Need two characters before point on this line. */
	if (E.buf->cx == 0) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* Start of the character before point... */
	int c2x = E.buf->cx - 1;
	while (c2x > 0 && utf8_isCont(row->chars[c2x]))
		c2x--;
	if (c2x == 0) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* ...and of the character before that. */
	int c1x = c2x - 1;
	while (c1x > 0 && utf8_isCont(row->chars[c1x]))
		c1x--;

	transformRange(E.buf, c1x, E.buf->cy, E.buf->cx, E.buf->cy,
		       transformerTransposeChars);

	/* Point lands after the dragged character, which is now first in
	 * the transformed range.  Re-read the row: the replace may have
	 * reallocated its chars. */
	row = &E.buf->row[E.buf->cy];
	E.buf->cx = c1x + utf8_nBytes(row->chars[c1x]);
}

void transposeChars(int uarg) {
	if (uarg == UARG_REVERSE) {
		transposeCharsBackward();
		return;
	}

	E.buf->mark_active = 0;
	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	erow *row = &E.buf->row[E.buf->cy];

	/* If nothing after point, back up one character. */
	if (E.buf->cx >= row->size) {
		if (E.buf->cx == 0) {
			/* Empty line */
			setStatusMessage("Cannot transpose here");
			return;
		}
		E.buf->cx--;
		while (E.buf->cx > 0 && utf8_isCont(row->chars[E.buf->cx]))
			E.buf->cx--;
	}

	/* Need a character before and after point. */
	if (E.buf->cx == 0 || E.buf->cx >= row->size) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* Find the start of the character before point. */
	int startx = E.buf->cx - 1;
	while (startx > 0 && utf8_isCont(row->chars[startx]))
		startx--;

	/* Find the end of the character after point. */
	int endx = E.buf->cx + utf8_nBytes(row->chars[E.buf->cx]);
	if (endx > row->size)
		endx = row->size; /* truncated sequence at the end of the row */

	transformRange(E.buf, startx, E.buf->cy, endx, E.buf->cy,
		       transformerTransposeChars);
}

/* Line operations */
void transposeLines(int uarg) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	int backward = (uarg == UARG_REVERSE);
	int times = UARG_COUNT(uarg); /* 1 for both plain and M-- */

	/* Final empty row is not a real line. */
	int last_real = E.buf->numrows - 1;
	if (last_real >= 0 && E.buf->row[last_real].size == 0)
		last_real--;

	if (last_real < 1) {
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* The line we drag is always the one before point. */
	int drag_y = E.buf->cy - 1;
	if (drag_y < 0) {
		setStatusMessage("Beginning of buffer");
		return;
	}
	if (E.buf->cy > last_real) {
		/* Point on the final empty row: treat as end of last real line. */
		drag_y = last_real - 1;
		if (drag_y < 0) {
			setStatusMessage("Cannot transpose here");
			return;
		}
	}

	int start_y, end_y; /* inclusive range that will be rewritten */
	if (!backward) {
		/* Move drag_y forward past `times` lines. */
		end_y = drag_y + times;
		if (end_y > last_real) {
			setStatusMessage("End of buffer");
			return;
		}
		start_y = drag_y;
	} else {
		/* Move drag_y backward past `times` lines. */
		start_y = drag_y - times;
		if (start_y < 0) {
			setStatusMessage("Beginning of buffer");
			return;
		}
		end_y = drag_y;
	}

	/*
	 * Region = [start of start_y .. start of (end_y+1)).
	 * After the replace the dragged line sits at the far end of the
	 * range (forward) or at the near end (backward).
	 */
	int a_y = drag_y;	/* the line being dragged */
	int b_start_y, b_end_y; /* the block it swaps with */

	if (!backward) {
		b_start_y = drag_y + 1;
		b_end_y = end_y + 1; /* exclusive */
	} else {
		b_start_y = start_y;
		b_end_y = drag_y; /* exclusive */
	}

	int a_len, b_len;
	uint8_t *a_text = collectRegionText(E.buf, 0, a_y, 0, a_y + 1, &a_len);
	uint8_t *b_text =
		collectRegionText(E.buf, 0, b_start_y, 0, b_end_y, &b_len);

	int repl_len = a_len + b_len;
	uint8_t *repl = xmalloc(repl_len + 1);
	if (!backward) {
		/* block then dragged line */
		memcpy(repl, b_text, b_len);
		memcpy(repl + b_len, a_text, a_len);
	} else {
		/* dragged line then block */
		memcpy(repl, a_text, a_len);
		memcpy(repl + a_len, b_text, b_len);
	}
	repl[repl_len] = 0;

	int region_start_y = start_y;
	int region_end_y = end_y + 1;
	if (region_end_y > E.buf->numrows - 1)
		region_end_y = E.buf->numrows - 1;

	int ex, ey;
	mutateReplace(E.buf, 0, region_start_y, 0, region_end_y, repl, repl_len,
		      0, &ex, &ey);

	/* Point after the dragged line in its new place (Emacs). */
	if (!backward)
		E.buf->cy = start_y + times + 1;
	else
		E.buf->cy = start_y + 1;
	if (E.buf->cy >= E.buf->numrows)
		E.buf->cy = E.buf->numrows - 1;
	E.buf->cx = 0;

	free(a_text);
	free(b_text);
	free(repl);
}

void killLine(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		if (bufferIsEmpty(E.buf))
			return;

		erow *row = &E.buf->row[E.buf->cy];

		if (E.buf->cx == row->size) {
			/* At end of logical line: join with next line */
			delChar(1);
		} else if (E.buf->word_wrap) {
			/* Kill to end of visual sub-line */
			int display_col = charsToDisplayColumn(row, E.buf->cx);
			int current_subline, sub_col;
			cursorScreenLine(row, display_col, E.screencols,
					 &current_subline, &sub_col);
			int start_byte, end_byte;
			sublineBounds(row, E.screencols, current_subline,
				      &start_byte, &end_byte);
			if (E.buf->cx >= end_byte) {
				/* At end of sub-line: delete forward one
				 * char to pull next sub-line content up */
				delChar(1);
			} else {
				deleteRange(E.buf, E.buf->cx, E.buf->cy,
					    end_byte, E.buf->cy, 1);
			}
		} else {
			/* Kill to end of logical line */
			deleteRange(E.buf, E.buf->cx, E.buf->cy, row->size,
				    E.buf->cy, 1);
		}
	}
}

void killLineBackwards(void) {
	E.buf->mark_active = 0;
	if (E.buf->cx == 0) {
		return;
	}

	deleteRange(E.buf, 0, E.buf->cy, E.buf->cx, E.buf->cy, 1);
}

void quit(void) {
	if (E.playback) {
		setStatusMessage("Not available during macro");
		return;
	}
	if (E.recording) {
		E.recording = 0;
	}
	// Check all buffers for unsaved changes, except the special buffers
	struct buffer *current = E.headbuf;
	int hasUnsavedChanges = 0;
	while (current != NULL) {
		if (current->dirty && current->filename != NULL &&
		    !current->special_buffer) {
			hasUnsavedChanges = 1;
			break;
		}
		current = current->next;
	}

	if (hasUnsavedChanges) {
		if (confirmYN(
			    "There are unsaved changes. Really quit? (y or n)"))
			exit(0);
	} else {
		exit(0);
	}
}

/* Kill sexp (C-M-k) */

void killSexp(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		int endx = E.buf->cx;
		int endy = E.buf->cy;
		const char *errmsg = NULL;

		if (bufferForwardSexpEnd(E.buf, &endx, &endy, &errmsg) < 0) {
			setStatusMessage("%s", errmsg);
			return;
		}
		if (endx == E.buf->cx && endy == E.buf->cy)
			return;
		deleteRange(E.buf, E.buf->cx, E.buf->cy, endx, endy, 1);
	}
}

/* Kill paragraph (M-k) */

void killParagraph(int count) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	int times = UARG_COUNT(count);
	for (int i = 0; i < times; i++) {
		int endx = E.buf->cx;
		int endy = E.buf->cy;
		forwardParaBoundary(E.buf, &endx, &endy);
		if (endx == E.buf->cx && endy == E.buf->cy)
			return;
		deleteRange(E.buf, E.buf->cx, E.buf->cy, endx, endy, 1);
	}
}

/* Mark paragraph (M-h): Emacs behavior: put point at beginning of
 * paragraph, mark at end. */

void markParagraph(void) {
	/* Find paragraph end for the mark */
	int endx = E.buf->cx;
	int endy = E.buf->cy;
	forwardParaBoundary(E.buf, &endx, &endy);

	/* Find paragraph start for point */
	int startx = E.buf->cx;
	int starty = E.buf->cy;
	backwardParaBoundary(E.buf, &startx, &starty);

	E.buf->markx = endx;
	E.buf->marky = endy;
	E.buf->mark_active = 1;
	E.buf->cx = startx;
	E.buf->cy = starty;

	setStatusMessage("Mark set.");
}

void transposeParagraphs(void) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	/*
	 * Layout:  ... [A] gap [B] ...
	 * After:   ... [B] gap [A] ...  with point after both.
	 *
	 * Paragraph boundaries are empty rows (isParaBoundary).
	 * backwardParaBoundary / forwardParaBoundary land on the
	 * empty row that separates paragraphs (or buffer ends).
	 */

	/* Start of paragraph A (empty row before it, or row 0). */
	int a_start_x = 0, a_start_y = E.buf->cy;
	backwardParaBoundary(E.buf, &a_start_x, &a_start_y);

	/* If we landed on a boundary row that is not the start of the
	 * buffer, the paragraph content begins on the next row. */
	if (a_start_y > 0 || isParaBoundary(&E.buf->row[a_start_y])) {
		if (a_start_y < E.buf->numrows - 1 &&
		    isParaBoundary(&E.buf->row[a_start_y]))
			a_start_y++;
	}
	a_start_x = 0;

	/* End of A / start of gap: empty row after A. */
	int a_end_x = 0, a_end_y = a_start_y;
	forwardParaBoundary(E.buf, &a_end_x, &a_end_y);

	/* No following paragraph. */
	if (a_end_y >= E.buf->numrows - 1 &&
	    (a_end_y == a_start_y ||
	     (a_end_y == E.buf->numrows - 1 && E.buf->row[a_end_y].size == 0 &&
	      a_start_y == a_end_y))) {
		setStatusMessage("End of buffer");
		return;
	}

	/* Start of B: skip the gap (one or more empty rows). */
	int b_start_y = a_end_y;
	while (b_start_y < E.buf->numrows &&
	       isParaBoundary(&E.buf->row[b_start_y]))
		b_start_y++;
	if (b_start_y >= E.buf->numrows || (b_start_y == E.buf->numrows - 1 &&
					    E.buf->row[b_start_y].size == 0)) {
		setStatusMessage("End of buffer");
		return;
	}

	/* End of B: next boundary (or last row). */
	int b_end_x = 0, b_end_y = b_start_y;
	forwardParaBoundary(E.buf, &b_end_x, &b_end_y);

	/* Collect A, gap, B. */
	int a_len, gap_len, b_len;
	uint8_t *a_text = collectRegionText(E.buf, a_start_x, a_start_y, 0,
					    a_end_y, &a_len);
	uint8_t *gap_text =
		collectRegionText(E.buf, 0, a_end_y, 0, b_start_y, &gap_len);
	uint8_t *b_text =
		collectRegionText(E.buf, 0, b_start_y, 0, b_end_y, &b_len);

	if (a_len == 0 || b_len == 0) {
		free(a_text);
		free(gap_text);
		free(b_text);
		setStatusMessage("Cannot transpose here");
		return;
	}

	/* Replacement: B + gap + A */
	int repl_len = b_len + gap_len + a_len;
	uint8_t *repl = xmalloc(repl_len + 1);
	memcpy(repl, b_text, b_len);
	memcpy(repl + b_len, gap_text, gap_len);
	memcpy(repl + b_len + gap_len, a_text, a_len);
	repl[repl_len] = 0;

	int ex, ey;
	mutateReplace(E.buf, a_start_x, a_start_y, 0, b_end_y, repl, repl_len,
		      0, &ex, &ey);

	/* Point after both paragraphs (on the boundary that now follows A). */
	E.buf->cx = 0;
	E.buf->cy = ey;
	if (E.buf->cy >= E.buf->numrows)
		E.buf->cy = E.buf->numrows - 1;

	free(a_text);
	free(gap_text);
	free(b_text);
	free(repl);
}

void transposeSentences(void) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	if (bufferIsEmpty(E.buf)) {
		setStatusMessage("Buffer is empty");
		return;
	}

	/* Sentence A: before point */
	int a_start_x = E.buf->cx, a_start_y = E.buf->cy;
	if (backwardSentenceStart(E.buf, &a_start_x, &a_start_y) < 0) {
		setStatusMessage("Beginning of buffer");
		return;
	}

	/* Sentence B end: forward from point */
	int b_end_x = E.buf->cx, b_end_y = E.buf->cy;
	if (forwardSentenceEnd(E.buf, &b_end_x, &b_end_y) < 0) {
		setStatusMessage("End of buffer");
		return;
	}

	/* Sentence A end / B start: forward from A start */
	int a_end_x = a_start_x, a_end_y = a_start_y;
	forwardSentenceEnd(E.buf, &a_end_x, &a_end_y);

	/* Collect the three segments: A, gap, B */
	int a_len, gap_len, b_len;
	uint8_t *a_text = collectRegionText(E.buf, a_start_x, a_start_y,
					    a_end_x, a_end_y, &a_len);
	/* The gap is the newline if A ends its line, otherwise up to two
	 * spaces (none after e.g. a CJK full stop). */
	erow *row = &E.buf->row[a_end_y];
	if (a_end_x >= row->size) {
		gap_len = 1;
	} else {
		gap_len = 0;
		while (gap_len < 2 && a_end_x + gap_len < row->size &&
		       row->chars[a_end_x + gap_len] == ' ')
			gap_len++;
	}

	uint8_t *b_text = collectRegionText(E.buf, a_end_x, a_end_y, b_end_x,
					    b_end_y, &b_len);

	/* Move the gap from the start of B to the end */
	if (gap_len > 0 && b_len >= gap_len) {
		uint8_t *tmp = xmalloc(b_len);

		memcpy(tmp, b_text, gap_len);
		memmove(b_text, b_text + gap_len, b_len - gap_len);
		memcpy(b_text + b_len - gap_len, tmp, gap_len);

		free(tmp);
	}

	/* Collect old text for entire range */
	/* Build replacement: B + A */
	int repl_len = b_len + a_len;
	uint8_t *repl = xmalloc(repl_len + 1);
	memcpy(repl, b_text, b_len);
	memcpy(repl + b_len, a_text, a_len);
	repl[repl_len] = 0;

	int ex, ey;
	mutateReplace(E.buf, a_start_x, a_start_y, b_end_x, b_end_y, repl,
		      repl_len, 0, &ex, &ey);

	E.buf->cx = ex;
	E.buf->cy = ey;

	free(a_text);
	free(b_text);
	free(repl);
}

/* Greedy means delete up to and including the character entered
 * at the prompt. Otherwise, only up to. */
static void zap(int greedy, int uarg) {
	if (rejectIfReadOnly(E.buf))
		return;

	E.buf->mark_active = 0;

	int reverse = (uarg == UARG_REVERSE);
	int times = UARG_COUNT(uarg);

	const char *prompt;
	if (greedy) {
		prompt = "Zap to char: ";
	} else {
		prompt = "Zap up to char: ";
	}

	int c = promptKey(prompt);

	/* The target is compared byte-for-byte against buffer content, so
	 * it has to be a single ASCII byte.*/
	if (c != '\t' && (c < ' ' || c > '~')) {
		setStatusMessage("%snot a character", prompt);
		return;
	} else {
		setStatusMessage("%s%c", prompt, c);
	}

	int cx = E.buf->cx, cy = E.buf->cy;
	int found = 0;

	if (reverse) {
		/* Scan backward starting at the char just before point. */
		for (int sy = cy; sy >= 0; sy--) {
			erow *row = &E.buf->row[sy];
			int start = (sy == cy) ? cx - 1 : row->size - 1;
			for (int x = start; x >= 0; x--) {
				if (row->chars[x] != (uint8_t)c)
					continue;
				/* Up-to with the target right behind point
				 * would delete nothing: skip past it. */
				if (!greedy && sy == cy && x == cx - 1)
					continue;
				if (++found < times)
					continue;
				int startx = greedy ? x : x + 1;
				/* deleteRange orders the points and leaves
				 * the cursor at the start of the range. */
				deleteRange(E.buf, startx, sy, cx, cy, 1);
				return;
			}
		}
	} else {
		for (int sy = cy; sy < E.buf->numrows; sy++) {
			erow *row = &E.buf->row[sy];
			int start = (sy == cy) ? cx : 0;
			for (int x = start; x < row->size; x++) {
				if (row->chars[x] != (uint8_t)c)
					continue;
				/* Skip past the target if it's at point */
				if (!greedy && x == cx && sy == cy)
					continue;
				if (++found < times)
					continue;
				/* Kill up to and/or including this char */
				deleteRange(E.buf, cx, cy, x + greedy, sy, 1);
				return;
			}
		}
	}

	setStatusMessage("'%c' not found", c);
}

/* Delete up to and INCLUDING the character*/
void zapToChar(int uarg) {
	zap(1, uarg);
}
/* Delete up to and NOT including the character*/
void zapUpToChar(int uarg) {
	zap(0, uarg);
}

/* Insert Unicode codepoint hex */
void insertCharHex(void) {
	/* Open the minibuffer prompt for input */
	uint8_t *buf = editorPrompt("Enter Unicode codepoint (hex): U+",
				    PROMPT_PLAIN, NULL);

	/* User pressed Ctrl-G to cancel */
	if (buf == NULL)
		return;

	/* User pressed Enter without typing anything */
	if (buf[0] == '\0') {
		free(buf);
		return;
	}

	/* Parse the hex string (e.g., "1F600" or "03B1") */
	uint32_t cp = strtoul((char *)buf, NULL, 16);
	free(buf); // Free the minibuffer result immediately

	if (cp == 0) {
		setStatusMessage("Invalid hex code");
		return;
	}

	/* Encode to UTF-8 */
	uint8_t utf8[5] = {
		0
	}; // FIXED: uint8_t instead of char to satisfy utf8Encode
	int len = utf8Encode(cp, utf8);

	if (len == 0) {
		setStatusMessage("Invalid codepoint");
		return;
	}

	memcpy(E.unicode, utf8, len);
	E.nunicode = len;

	insertUnicode(1);
}
