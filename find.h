/* Copyright (c) 2021 chameleon, 2026 Nicholas Carroll.
 * SPDX-License-Identifier: MIT */
#ifndef EMIL_FIND_H
#define EMIL_FIND_H
#include "emil.h"
#include <stdint.h>
void findCallback(struct buffer *bufr, uint8_t *query, int key);
void editorFind(int uarg);
void reverseFind(int uarg);
void regexFind(void);
void backwardRegexFind(void);
void replaceString(void);
void queryReplace(void);
#endif
