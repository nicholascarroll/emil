/* Copyright (c) 2021 chameleon, 2026 Nicholas Carroll.
 * SPDX-License-Identifier: MIT */
#ifndef EMIL_TRANSFORM_H
#define EMIL_TRANSFORM_H
#include <stdint.h>

struct config;
struct buffer;

/* Lowercase form of an ASCII or Latin (U+00C0-U+017F) codepoint; others
 * are returned unchanged.  Both forms have the same UTF-8 length. */
int codepointToLower(int cp);

uint8_t *transformerUpcase(uint8_t *);
uint8_t *transformerDowncase(uint8_t *);
uint8_t *transformerCapitalCase(uint8_t *);
uint8_t *transformerTransposeWords(uint8_t *);
uint8_t *transformerTransposeChars(uint8_t *);
#endif
