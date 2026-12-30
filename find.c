/* Copyright (c) 2021 chameleon, 2026 Nicholas Carroll.
 * SPDX-License-Identifier: MIT */
#include "find.h"
#include "buffer.h"
#include "display.h"
#include "emil.h"
#include "message.h"
#include "history.h"
#include "keymap.h"
#include "prompt.h"
#include "region.h"
#include "transform.h"
#include "undo.h"
#include "unicode.h"
#include "util.h"
#include <regex.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* File-scope state for the replace family.  These are effectively
 * closure variables for transformerReplaceString, which is passed as
 * a function pointer to transformRegion (signature: uint8_t *(*)(uint8_t *),
 * no user-data slot).  Keeping them static confines the symbol.
 */
static uint8_t *replace_orig;
static uint8_t *replace_repl;

static int regex_mode = 0;

static int initial_direction = 1;

/* Where the current interactive search was started.  Incremental search
 * moves the cursor on every keystroke, so the cursor cannot serve as the
 * point a fresh search runs from: by the second character it has already
 * drifted to the first character's match.  searchInteractive records the
 * real starting point here and findCallback searches from it whenever the
 * pattern changes. */
static int search_origin_cx = 0;
static int search_origin_cy = 0;

/* Set when a pass found nothing. */
static int search_failing = 0;

/* Row of the current search's last match, or -1 before its first.  A
 * C-s / C-r repeat resumes from here.  It belongs to one search only:
 * searchInteractive resets it, because a row carried over from an
 * earlier search may not exist in this buffer. */
static int search_last_match = -1;

/* Compiled-pattern cache for regexSearch. The one live regex_t is 
 * intentionally left allocated at exit. */
static char *re_cache_pat = NULL;
static regex_t re_cache;
static int re_cache_ok = 0;

/* glibc regcomp's memory use explodes on long runs of these. */
static int hasOperatorRun(const uint8_t *p) {
	for (; p[0] && p[1] && p[2]; p++)
		if (p[0] == p[1] && p[1] == p[2] && strchr("^*+?", p[0]))
			return 1;
	return 0;
}

/* Compile 'pattern' if it is not already the cached one.  Returns
 * nonzero when the cached pattern is usable.*/
static int regexCacheEnsure(const uint8_t *pattern) {
	if (!re_cache_pat || strcmp(re_cache_pat, (const char *)pattern) != 0) {
		if (re_cache_pat) {
			if (re_cache_ok)
				regfree(&re_cache);
			free(re_cache_pat);
		}
		re_cache_pat = xstrdup((const char *)pattern);
		re_cache_ok = !hasOperatorRun(pattern) &&
			      regcomp(&re_cache, (const char *)pattern,
				      REG_EXTENDED | REG_NEWLINE) == 0;
	}
	return re_cache_ok;
}

/* On a match, *match_len receives the byte length actually matched.
 *
 * `eflags` is the caller's, not inferred here.  regexSearch() receives
 * a bare pointer and cannot tell whether it addresses the start of a
 * row or a slice of one.
 *
 * POSIX treats the first byte of the subject as a line beginning
 * unless REG_NOTBOL is passed.
 * e.g.
 * subject "xfoo bar" from column 1 matches `^foo`, and does not with
 * REG_NOTBOL.*/
static uint8_t *regexSearch(uint8_t *text, uint8_t *pattern, int *match_len,
			    int eflags) {
	*match_len = 0;
	if (!pattern || !text || pattern[0] == '\0') {
		return NULL;
	}

	if (!regexCacheEnsure(pattern))
		return NULL;

	regmatch_t match[1];
	if (regexec(&re_cache, (const char *)text, 1, match, eflags) == 0) {
		*match_len = (int)(match[0].rm_eo - match[0].rm_so);
		return text + match[0].rm_so;
	}

	return NULL;
}

/* Replace all occurrences of 'rep' in 'text' with 'with'.
 * Returns a newly allocated string.  Caller frees. */
static uint8_t *strReplace(uint8_t *text, const uint8_t *rep,
			   const uint8_t *with) {
	uint8_t *ins;
	uint8_t *tmp;
	size_t len_rep;
	size_t len_with;
	size_t len_front;
	size_t count;

	if (!text || !rep)
		return NULL;
	len_rep = strlen((const char *)rep);
	if (len_rep == 0)
		return NULL;
	if (!with)
		with = (const uint8_t *)"";
	len_with = strlen((const char *)with);

	/* Count occurrences */
	ins = text;
	for (count = 0;
	     (tmp = (uint8_t *)strstr((const char *)ins, (const char *)rep));
	     ++count) {
		ins = tmp + len_rep;
	}

	/* Compute result size with overflow check */
	size_t text_len = strlen((const char *)text);
	size_t result_size;
	if (len_with > len_rep) {
		size_t diff = len_with - len_rep;
		if (count > 0 && diff > (SIZE_MAX - text_len - 1) / count)
			return NULL;
		result_size = text_len + diff * count + 1;
	} else if (len_with < len_rep) {
		size_t diff = len_rep - len_with;
		if (diff * count > text_len)
			return NULL;
		result_size = text_len - diff * count + 1;
	} else {
		result_size = text_len + 1;
	}

	uint8_t *result = xmalloc(result_size);
	tmp = result;

	while (count--) {
		ins = (uint8_t *)strstr((const char *)text, (const char *)rep);
		len_front = ins - text;
		memcpy(tmp, text, len_front);
		tmp += len_front;
		size_t remaining = result_size - (tmp - result);
		int written = snprintf((char *)tmp, remaining, "%s", with);
		if (written >= 0 && (size_t)written < remaining) {
			tmp += written;
		}
		text += len_front + len_rep;
	}
	size_t final_remaining = result_size - (tmp - result);
	snprintf((char *)tmp, final_remaining, "%s", text);
	return result;
}

/*** Interactive search ***/

/* Set for the duration of a fuzzy search. */
static int fuzzy_mode = 0;

/* The unaccented letter for each of U+00C0-U+017F, or '.' if none. */
static const char unaccented[] = "aaaaaa.ceeeeiiii.nooooo.ouuuuy.."
				 "aaaaaa.ceeeeiiii.nooooo.ouuuuy.y"
				 "aaaaaaccccccccddddeeeeeeeeeegggg"
				 "gggghhhhiiiiiiiiii..jjkk.llllll."
				 ".llnnnnnn...oooooo..rrrrrrssssss"
				 "ssttttttuuuuuuuuuuuuwwyyyzzzzzz.";

/* The form in which a fuzzy search compares a codepoint. */
static int fuzzyFold(int cp) {
	if (cp >= 0xC0 && cp <= 0x17F && unaccented[cp - 0xC0] != '.')
		return unaccented[cp - 0xC0];
	/* Every quote mark, single or double, straight or curly. */
	if (cp == '"' || (cp >= 0x2018 && cp <= 0x201F))
		return '\'';
	/* Hyphens, en and em dashes, and the minus sign. */
	if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212)
		return '-';
	/* Tab and the other Unicode spaces. */
	if (cp == '\t' || cp == 0xA0 || cp == 0x1680 ||
	    (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F ||
	    cp == 0x3000)
		return ' ';
	return codepointToLower(cp);
}

/* 'cp' is a folded codepoint, so this covers every kind of dash. */
static int isJoiner(int cp) {
	return cp == '_' || cp == '-';
}

/* The combining accents, as in decomposed text. */
static int isAccent(int cp) {
	return cp >= 0x300 && cp <= 0x36F;
}

/* Characters a fuzzy search passes over: combining accents, soft hyphen,
 * zero-width space and joiners, word joiner and byte order mark. */
static int isInvisible(int cp) {
	return isAccent(cp) || cp == 0xAD || (cp >= 0x200B && cp <= 0x200D) ||
	       cp == 0x2060 || cp == 0xFEFF;
}

/* En and em dashes, which "--" also stands for. */
static int isLongDash(int cp) {
	return cp == 0x2013 || cp == 0x2014;
}

/* A folded codepoint that is a letter or digit.  Beyond ASCII this is
 * anything outside the Latin-1, general and CJK punctuation and symbols. */
static int isWordChar(int cp) {
	if (cp < 0x80)
		return (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9');
	return cp >= 0xC0 && cp != 0xD7 && cp != 0xF7 &&
	       !(cp >= 0x2000 && cp <= 0x2BFF) &&
	       !(cp >= 0x3000 && cp <= 0x303F) &&
	       !(cp >= 0xFF00 && cp <= 0xFF0F);
}

static int isDigit(int cp) {
	return cp >= '0' && cp <= '9';
}

/* Offset of the first character at or after 'i' that is not invisible.
 * Joiners there are passed over too if they may be left out: 'prev', the
 * character before them, and the one after them are letters or digits,
 * and not both digits.  A 'prev' of 0 keeps them. */
static int skipIgnored(const uint8_t *s, int i, int prev) {
	while (s[i] && isInvisible((int)utf8Decode(s, i)))
		i += utf8_charLen(s, i);
	if (!isWordChar(prev))
		return i;

	int k = i, next = 0;
	while (s[k]) {
		int cp = (int)utf8Decode(s, k);
		next = fuzzyFold(cp);
		if (!isInvisible(cp) && !isJoiner(next))
			break;
		k += utf8_charLen(s, k);
	}
	if (!s[k] || !isWordChar(next) || (isDigit(prev) && isDigit(next)))
		return i;
	return k;
}

/* Space next to one of these folded codepoints is optional.  '_' counts
 * as part of a word. */
static int isPunct(int cp) {
	return cp != 0 && cp != ' ' && cp != '_' && !isWordChar(cp);
}

/* Offset past any run of blanks, and invisible characters, at 'i'. */
static int skipBlanks(const uint8_t *s, int i) {
	while (s[i] && fuzzyFold((int)utf8Decode(s, i)) == ' ')
		i = skipIgnored(s, i + utf8_charLen(s, i), 0);
	return i;
}

/* Bytes of 'text' that 'query' fuzzily matches from its start, or 0. */
static int fuzzyMatch(const uint8_t *text, const uint8_t *query) {
	int i = 0, j = 0;
	/* The last character matched, which decides whether the joiners
	 * after it may be left out. */
	int prev = 0;

	while (query[i]) {
		i = skipIgnored(query, i, 0);
		/* Not at j == 0: a match starts on a visible character. */
		if (j > 0)
			j = skipIgnored(text, j, 0);

		/* Blanks in the text that the query leaves out, next to
		 * punctuation.  Only if what follows them is wanted. */
		int next = fuzzyFold((int)utf8Decode(query, i));
		if (prev && next && next != ' ' &&
		    (isPunct(prev) || isPunct(next))) {
			int k = skipBlanks(text, j);
			if (k > j &&
			    fuzzyFold((int)utf8Decode(text, k)) == next) {
				j = k;
				prev = ' ';
			}
		}

		/* "--" on one side matches a long dash on the other.  This
		 * comes before joiners are skipped, which would lose it. */
		if (query[i] == '-' && query[i + 1] == '-' &&
		    isLongDash((int)utf8Decode(text, j))) {
			i += 2;
			j += utf8_charLen(text, j);
			prev = '-';
			continue;
		}
		if (text[j] == '-' && text[j + 1] == '-' &&
		    isLongDash((int)utf8Decode(query, i))) {
			i += utf8_charLen(query, i);
			j += 2;
			prev = '-';
			continue;
		}

		/* A joiner with a space after it in the text has to be
		 * matched, not passed over: "a-b" finds "a- b". */
		int keep = isJoiner(next) && text[j] &&
			   fuzzyFold((int)utf8Decode(text, j)) == next &&
			   skipBlanks(text, j + utf8_charLen(text, j)) >
				   j + utf8_charLen(text, j);
		i = skipIgnored(query, i, keep ? 0 : prev);
		if (!query[i])
			break;
		int want = fuzzyFold((int)utf8Decode(query, i));
		i += utf8_charLen(query, i);

		/* A joiner the query still has is matched as is. */
		if (j > 0 && want != ' ' && !isJoiner(want))
			j = skipIgnored(text, j, prev);

		if (want == ' ') {
			/* Any run of blanks matches any other, and next to
			 * punctuation it matches none at all. */
			while (query[i] &&
			       fuzzyFold((int)utf8Decode(query, i)) == ' ')
				i += utf8_charLen(query, i);
			int after = fuzzyFold((int)utf8Decode(query, i));
			int k = skipBlanks(text, j);
			if (k == j &&
			    !(prev && (isPunct(prev) || isPunct(after))))
				return 0;
			j = k;
		} else {
			if (!text[j] ||
			    fuzzyFold((int)utf8Decode(text, j)) != want)
				return 0;
			j += utf8_charLen(text, j);
		}
		prev = want;
	}
	/* Accents on the last letter belong to the match. */
	while (j > 0 && text[j] && isAccent((int)utf8Decode(text, j)))
		j += utf8_charLen(text, j);
	return j;
}

/* First match of a plain (non-regex) query in 'text', or NULL. */
static uint8_t *plainSearch(uint8_t *text, const uint8_t *query,
			    int *match_len) {
	if (!fuzzy_mode) {
		*match_len = (int)strlen((const char *)query);
		return (uint8_t *)strstr((const char *)text,
					 (const char *)query);
	}
	for (; *text; text++) {
		if (utf8_isCont(*text))
			continue;
		*match_len = fuzzyMatch(text, query);
		if (*match_len)
			return text;
	}
	return NULL;
}

/* Last match on 'row' that begins strictly before byte offset 'limit',
 * or NULL if there is none.
 *
 * Backward search needs the match *before* point, but the only search
 * primitives available scan forward, so walk forward collecting
 * candidates and keep the last one that still starts before the limit.
 * Advancing by a single byte rather than by the match length keeps
 * overlapping matches (searching "aa" in "aaa") reachable.*/
static uint8_t *searchRowBackward(erow *row, uint8_t *query, int limit,
				  int regex, int *match_len) {
	if (limit <= 0)
		return NULL;

	uint8_t *best = NULL;
	int best_len = 0;
	uint8_t *p = row->chars;
	uint8_t *end = row->chars + row->size;

	while (p <= end) {
		int mlen = 0;
		uint8_t *match;
		if (regex) {
			/* p advances past each match, so every restart
			 * but the first is mid-row.*/
			match = regexSearch(p, query, &mlen,
					    p > row->chars ? REG_NOTBOL : 0);
		} else {
			match = plainSearch(p, query, &mlen);
		}
		if (match == NULL)
			break;
		if (match - row->chars >= limit)
			break;
		best = match;
		best_len = mlen;
		p = match + 1;
	}

	if (best)
		*match_len = best_len;
	return best;
}

/* Put cursor on a match and record its extent for highlighting. */
static void placeMatch(struct buffer *bufr, int rowidx, uint8_t *match,
		       int mlen) {
	erow *row = &bufr->row[rowidx];
	bufr->cy = rowidx;
	bufr->cx = match - row->chars;
	while (bufr->cx > 0 && utf8_isCont(row->chars[bufr->cx]))
		bufr->cx--;
	bufr->match_len = mlen + (int)(match - row->chars) - bufr->cx;
	scroll();
	bufr->match = 1;
}

void findCallback(struct buffer *bufr, uint8_t *query, int key) {
	static int direction = 1;

	if (bufr->query != query) {
		free(bufr->query);
		bufr->query = query ? (uint8_t *)xstrdup((const char *)query) :
				      NULL;
	}
	bufr->match = 0;
	bufr->match_len = 0;

	/* Only a repeat that follows a failed pass may wrap round the end
	 * of the buffer. */
	int allow_wrap = 0;

	/* editorPrompt handles C-g, C-c and RET itself and never passes
	 * them here; searchInteractive resets the per-search state. */
	if (key == KEY_CTRL('s')) {
		direction = 1;
		allow_wrap = search_failing;
	} else if (key == KEY_CTRL('r')) {
		direction = -1;
		allow_wrap = search_failing;
	} else {
		/* The pattern changed: re-search from the origin, and
		 * without wrapping, however the previous pass ended. */
		search_last_match = -1;
		direction = initial_direction;
		search_failing = 0;
	}

	if (!query || strlen((const char *)query) == 0) {
		return;
	}

	/* editorPrompt rebuilds the status line from the prompt
	 * on every pass, so preserve_message is needed to
	 * keep this visible; the pattern is echoed back into the
	 * message so what was typed stays on screen. */
	if (regex_mode && !regexCacheEnsure(query)) {
		setStatusMessage("Invalid regexp: %s", query);
		if (E.minibuf)
			E.minibuf->completionState.preserve_message = 1;
		return;
	}

	/* "Fresh" means the pattern just changed (the first character
	 * typed, or any subsequent edit to it) as opposed to a C-s / C-r
	 * repeat, which keeps the pattern and steps to the next match. */
	int fresh = (search_last_match == -1);

	/* A fresh search runs from the search origin; a repeat resumes from
	 * the cursor, which is sitting on the previous match, and that is
	 * what makes it step forward.  Seeding a fresh search from the
	 * cursor instead would let the starting point creep forward as the
	 * pattern grows, and would not come back when a character is
	 * deleted from the pattern. */
	int from_cy = fresh ? search_origin_cy : bufr->cy;
	int from_cx = fresh ? search_origin_cx : bufr->cx;

	int current = search_last_match;
	if (current < 0) {
		/* Seeded from the cursor's row for both directions: -1
		 * here restarts the row-stepping loop below at row 0, so
		 * C-s would scan from the top instead of from point. */
		current = from_cy;
	}
	if (current >= 0 && current < bufr->numrows) {
		erow *row = &bufr->row[current];
		uint8_t *match;
		int mlen = 0;
		if (direction == -1) {
			/* Backward: the previous match on this row.  Running
			 * the forward search here regardless of direction is
			 * what makes C-r move forward past point. */
			match = searchRowBackward(row, query, from_cx,
						  regex_mode, &mlen);
		} else if (fresh ? (from_cx >= row->size) :
				   (from_cx + 1 >= row->size)) {
			match = NULL;
		} else {
			/* A fresh forward search accepts a match beginning
			 * at point.  A repeat has to start after it or C-s
			 * would keep re-finding the match it is already on.*/
			int start = fresh ? from_cx : from_cx + 1;
			if (regex_mode) {
				match = regexSearch(&(row->chars[start]), query,
						    &mlen,
						    start > 0 ? REG_NOTBOL : 0);
			} else {
				match = plainSearch(&(row->chars[start]), query,
						    &mlen);
			}
		}
		if (match) {
			search_last_match = current;
			placeMatch(bufr, current, match, mlen);
		}
	}

	for (int i = 0; !bufr->match && i < bufr->numrows; i++) {
		current += direction;
		/* Range tests, not equality: a seed row that is not in
		 * this buffer must stop or wrap here, never index it. */
		if (current < 0) {
			/* Ran off the top. */
			if (!allow_wrap)
				break;
			current = bufr->numrows - 1;
		} else if (current >= bufr->numrows) {
			/* Ran off the bottom. */
			if (!allow_wrap)
				break;
			current = 0;
		}

		erow *row = &bufr->row[current];
		uint8_t *match;
		int mlen = 0;
		if (direction == -1) {
			/* Stepping backward, so the nearest match on an
			 * earlier row is its *last* one. */
			match = searchRowBackward(row, query, row->size,
						  regex_mode, &mlen);
		} else if (regex_mode) {
			/* Whole row, so byte 0 of the subject really is
			 * the line beginning: no REG_NOTBOL. */
			match = regexSearch(row->chars, query, &mlen, 0);
		} else {
			match = plainSearch(row->chars, query, &mlen);
		}
		if (match) {
			search_last_match = current;
			placeMatch(bufr, current, match, mlen);
		}
	}

	/* Report the outcome.  editorPrompt rewrites the status line from
	 * the prompt on every pass, so preserve_message is what keeps
	 * this on screen. */
	if (bufr->match) {
		if (allow_wrap) {
			setStatusMessage("Wrapped %sI-search: %s",
					 fuzzy_mode ? "fuzzy " : "", query);
			if (E.minibuf)
				E.minibuf->completionState.preserve_message = 1;
		}
		search_failing = 0;
	} else {
		/* Cursor stays where it is, on the last sucessful match.*/
		setStatusMessage("Failing %sI-search: %s",
				 fuzzy_mode ? "fuzzy " : "", query);
		if (E.minibuf)
			E.minibuf->completionState.preserve_message = 1;
		search_failing = 1;
	}
}

static void searchInteractive(int direction, int regex, int fuzzy,
			      const char *prompt_fmt) {
	/* One search at a time.  editorPrompt refuses a nested prompt,
	 * but only after the assignments below would already have
	 * overwritten the running search's state with the minibuffer's.
	 * Inside a search prompt C-M-s / C-M-r are repeats (prompt.c),
	 * so this is reached only by other routes, such as a keyboard
	 * macro run from inside the prompt. */
	if (E.buf == E.minibuf) {
		setStatusMessage(
			"Command attempted to use minibuffer while in minibuffer");
		E.minibuf->completionState.preserve_message = 1;
		return;
	}

	setMarkSilent();
	regex_mode = regex;
	fuzzy_mode = fuzzy;
	initial_direction = direction;
	search_failing = 0;
	search_last_match = -1;
	int saved_cx = E.buf->cx;
	int saved_cy = E.buf->cy;
	search_origin_cx = saved_cx;
	search_origin_cy = saved_cy;

	uint8_t *query = editorPrompt(prompt_fmt, PROMPT_SEARCH, findCallback);

	free(E.buf->query);
	E.buf->query = NULL;
	regex_mode = 0;
	fuzzy_mode = 0;
	if (query) {
		free(query);
	} else {
		E.buf->cx = saved_cx;
		E.buf->cy = saved_cy;
	}
}

void editorFind(int uarg) {
	searchInteractive(1, 0, uarg != 0,
			  uarg ? "Fuzzy search (C-g to cancel): " :
				 "Search (C-g to cancel): ");
}

void reverseFind(int uarg) {
	searchInteractive(-1, 0, uarg != 0,
			  uarg ? "Reverse fuzzy search (C-g to cancel): " :
				 "Reverse search (C-g to cancel): ");
}

void regexFind(void) {
	searchInteractive(1, 1, 0, "Regex search (C-g to cancel): ");
}

void backwardRegexFind(void) {
	searchInteractive(-1, 1, 0, "Reverse regex search (C-g to cancel): ");
}

/*** Replace ***/

/* Transformer callback for transformRegion.  Uses file-scope
 * replace_orig / replace_repl as the search/replace pair. */
static uint8_t *transformerReplaceString(uint8_t *input) {
	return strReplace(input, replace_orig, replace_repl);
}

/* Find the next occurrence of 'needle' in the buffer, starting from
 * (E.buf->cx, E.buf->cy).  When skip_current is set, the match at
 * the current cursor position is skipped (used after a replacement
 * to advance past the just-replaced site).
 *
 * On match: sets E.buf->cx/cy to match start, sets markx/marky to
 * match end (so transformRegion can operate on the match), returns 1.
 * On no match: returns 0; cursor is at end of buffer. */
static int findNextMatch(uint8_t *needle, int skip_current) {
	int ox = E.buf->cx;
	int oy = E.buf->cy;
	int needle_len = strlen((const char *)needle);

	E.buf->match = 0;
	E.buf->match_len = 0;

	while (E.buf->cy < E.buf->numrows) {
		erow *row = &E.buf->row[E.buf->cy];
		uint8_t *match = (uint8_t *)strstr(
			(const char *)&(row->chars[E.buf->cx]),
			(const char *)needle);
		if (match) {
			int mx = match - row->chars;
			if (skip_current && mx == ox && E.buf->cy == oy) {
				E.buf->cx = mx + 1;
				continue;
			}
			E.buf->cx = mx;
			while (E.buf->cx > 0 &&
			       utf8_isCont(row->chars[E.buf->cx]))
				E.buf->cx--;
			E.buf->match_len = needle_len +
					   (int)(match - row->chars) -
					   E.buf->cx;
			E.buf->marky = E.buf->cy;
			E.buf->markx = mx + needle_len;
			scroll();
			E.buf->match = 1;
			return 1;
		}
		E.buf->cx = 0;
		E.buf->cy++;
	}
	return 0;
}

void replaceString(void) {
	uint8_t *saved_orig = replace_orig;
	uint8_t *saved_repl = replace_repl;

	replace_orig = editorPrompt("Replace: ", PROMPT_REPLACE, NULL);
	if (replace_orig == NULL) {
		setStatusMessage("Canceled replace-string.");
		replace_orig = saved_orig;
		replace_repl = saved_repl;
		return;
	}

	/* The prompt reaches the terminal raw: sanitise the pattern. */
	size_t olen = strlen((const char *)replace_orig), psz = 3 * olen + 20;
	char *esc = xmalloc(psz), *prompt = xmalloc(psz);
	utf8SanitizeLine(replace_orig, olen, esc, psz);
	snprintf(prompt, psz, "Replace %s with: ", esc);
	free(esc);
	replace_repl = editorPrompt(prompt, PROMPT_REPLACE, NULL);
	free(prompt);
	if (replace_repl == NULL) {
		free(replace_orig);
		setStatusMessage("Canceled replace-string.");
		replace_orig = saved_orig;
		replace_repl = saved_repl;
		return;
	}

	transformRegion(transformerReplaceString);

	free(replace_orig);
	free(replace_repl);
	replace_orig = saved_orig;
	replace_repl = saved_repl;
}

/* The y/n loop's "Query replacing X with Y:", sanitised.  Caller frees. */
static char *qrStatusPrompt(void) {
	size_t olen = strlen((const char *)replace_orig);
	size_t rlen = strlen((const char *)replace_repl);
	size_t sz = 3 * (olen + rlen) + 32;
	char *o = xmalloc(sz), *r = xmalloc(sz), *prompt = xmalloc(sz);
	utf8SanitizeLine(replace_orig, olen, o, sz);
	utf8SanitizeLine(replace_repl, rlen, r, sz);
	snprintf(prompt, sz, "Query replacing %s with %s: ", o, r);
	free(o);
	free(r);
	return prompt;
}

void queryReplace(void) {
	uint8_t *saved_orig = replace_orig;
	uint8_t *saved_repl = replace_repl;

	for (;;) {
		replace_orig =
			editorPrompt("Query replace: ", PROMPT_REPLACE, NULL);
		if (replace_orig == NULL) {
			setStatusMessage("Canceled query-replace.");
			replace_orig = saved_orig;
			replace_repl = saved_repl;
			return;
		}
		if (replace_orig[0] != '\0')
			break;
		free(replace_orig);
	}

	if (strchr((const char *)replace_orig, '\n')) {
		free(replace_orig);
		setStatusMessage("query-replace cannot match across lines");
		replace_orig = saved_orig;
		replace_repl = saved_repl;
		return;
	}

	/* Cap the displayed search string to 78 chars.  The prompt is a
	 * plain prefix (see editorPrompt), so no percent escaping is
	 * needed. */
	char prompt_buf[192];
	snprintf(prompt_buf, sizeof(prompt_buf),
		 "Query replace %.78s with: ", replace_orig);
	replace_repl = editorPrompt(prompt_buf, PROMPT_REPLACE, NULL);
	if (replace_repl == NULL) {
		free(replace_orig);
		setStatusMessage("Canceled query-replace.");
		replace_orig = saved_orig;
		replace_repl = saved_repl;
		return;
	}

	/* Status prompt shown during the y/n loop */
	char *prompt = qrStatusPrompt();

	int savedMx = E.buf->markx;
	int savedMy = E.buf->marky;
	struct undo *first = E.buf->undo;
	E.buf->query = replace_orig;
	int currentIdx = windowFocusedIdx();
	struct window *currentWindow = E.windows[currentIdx];

	if (!findNextMatch(replace_orig, 0))
		goto QR_CLEANUP;

	for (;;) {
		int c = promptKey(prompt);
		switch (c) {
		case -1:
			if (E.playback)
				goto QR_CLEANUP;
			break;
		case ' ':
		case 'y':
			transformRegion(transformerReplaceString);
			if (!findNextMatch(replace_orig, 1))
				goto QR_CLEANUP;
			break;
		case KEY_CTRL('h'):
		case KEY_BACKSPACE:
		case KEY_DEL:
		case 'n':
			E.buf->cx++;
			if (!findNextMatch(replace_orig, 1))
				goto QR_CLEANUP;
			break;
		case '\r':
		case 'q':
		case 'N':
		case KEY_CTRL('g'):
			goto QR_CLEANUP;
		case '.':
			transformRegion(transformerReplaceString);
			goto QR_CLEANUP;
		case '!':
		case 'Y':
			/* numrows >= 1 (#105): the end of the buffer is
			 * always the end of a real row. */
			E.buf->marky = E.buf->numrows - 1;
			E.buf->markx = E.buf->row[E.buf->marky].size;
			transformRegion(transformerReplaceString);
			goto QR_CLEANUP;
		case 'u':
			/* Only undo replacements made in THIS session */
			if (E.buf->undo != first) {
				/* Undo returns the cursor to where the
				 * replacement was made: the match's start.
				 * Mark its end, as findNextMatch does. */
				doUndo(E.buf, 1);
				E.buf->markx =
					E.buf->cx +
					strlen((const char *)replace_orig);
				E.buf->marky = E.buf->cy;
			}
			break;
		case 'U':
			if (E.buf->undo != first) {
				while (E.buf->undo != first &&
				       doUndo(E.buf, 1) == UNDO_DONE)
					;
				E.buf->markx =
					E.buf->cx +
					strlen((const char *)replace_orig);
				E.buf->marky = E.buf->cy;
			}
			break;
		case KEY_CTRL('r'): {
			char rprompt[192];
			snprintf(rprompt, sizeof(rprompt),
				 "Replace this %.78s with: ", replace_orig);
			uint8_t *newStr =
				editorPrompt(rprompt, PROMPT_REPLACE, NULL);
			if (newStr != NULL) {
				uint8_t *tmp = replace_repl;
				replace_repl = newStr;
				transformRegion(transformerReplaceString);
				free(newStr);
				replace_repl = tmp;
				if (!findNextMatch(replace_orig, 1))
					goto QR_CLEANUP;
			}
			/* Rebuild status prompt */
			free(prompt);
			prompt = qrStatusPrompt();
			break;
		}
		case 'e':
		case 'E': {
			char eprompt[192];
			snprintf(eprompt, sizeof(eprompt),
				 "Query replace %.78s with: ", replace_orig);
			uint8_t *newStr =
				editorPrompt(eprompt, PROMPT_REPLACE, NULL);
			if (newStr != NULL) {
				free(replace_repl);
				replace_repl = newStr;
				transformRegion(transformerReplaceString);
				if (!findNextMatch(replace_orig, 1))
					goto QR_CLEANUP;
			}
			free(prompt);
			prompt = qrStatusPrompt();
			break;
		}
		case KEY_CTRL('l'):
			recenter(currentWindow);
			break;
		}
	}

QR_CLEANUP:
	clearStatusMessage();
	E.buf->query = NULL;
	E.buf->markx = savedMx;
	E.buf->marky = savedMy;
	free(replace_orig);
	free(replace_repl);
	replace_orig = saved_orig;
	replace_repl = saved_repl;
	free(prompt);
}
