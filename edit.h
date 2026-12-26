/* Copyright (c) 2026 Nicholas Carroll. SPDX-License-Identifier: 0BSD */
#ifndef EMIL_EDIT_H
#define EMIL_EDIT_H

#include "emil.h"
#include "motion.h"

/* Character insertion */
void selfInsert(struct buffer *bufr, int c, int count);
void insertUnicode(int count);

/* Line operations */
void insertNewline(int count);
void openLine(int count);
void insertNewlineAndIndent(int count);

/* Indentation */
void unindent(int rept);

/* Character deletion */
void delChar(int count);
void backSpace(int count);

/* Word transformations */
void wordTransform(int times, uint8_t *(*transformer)(uint8_t *));
void upcaseWord(int uarg);
void downcaseWord(int uarg);
void capitalCaseWord(int uarg);

/* Word deletion */
void deleteWord(int count);
void backspaceWord(int count);

/* Character/word transposition */
void transposeWords(int uarg);
void transposeChars(int uarg);

/* Line operations */
void killLine(int count);
void killLineBackwards(void);

/* Kill/mark operations */
void killSexp(int count);
void killParagraph(int count);
void markParagraph(void);

void transposeLines(int uarg);
void transposeSentences(void);
void transposeParagraphs(void);

void zapToChar(int uarg);
void zapUpToChar(int uarg);

void insertCharHex(void);

void quit(void);

#endif
