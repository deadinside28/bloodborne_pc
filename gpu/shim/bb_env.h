// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the port's environment variables (BB_*), read through here only. Every name is listed,
// with what it does, in bb_env_vars.def next to this file (docs/ENVIRONMENT.md is made from it by
// scripts/env_vars.py; tests/test_env_vars.py fails on a name read here and missing there, or listed
// there and read nowhere). C and C++.
#ifndef BB_ENV_H
#define BB_ENV_H

#include <stdlib.h>
#include <string.h>

/// The variable's text, or NULL when it is not set.
static inline const char* bb_env(const char* name) {
    return getenv(name);
}

/// Set and starting with '1' (BB_X=1).
static inline int bb_env_on(const char* name) {
    const char* value = getenv(name);
    return value && value[0] == '1';
}

/// Set and starting with '0' (BB_X=0: a feature on by default switched off).
static inline int bb_env_off(const char* name) {
    const char* value = getenv(name);
    return value && value[0] == '0';
}

/// BB_SHADER_V2 with its default applied: unset or empty is "on" (the v2 translator draws);
/// "0" and "off" select "off"; any other value is returned as it is.
static inline const char* bb_shader_v2_mode(void) {
    const char* value = bb_env("BB_SHADER_V2");
    if (!value || !value[0]) {
        return "on";
    }
    if (strcmp(value, "0") == 0 || strcmp(value, "off") == 0) {
        return "off";
    }
    return value;
}

/// BB_V2_READY's value, as the Ready code reads it. Default ON (`BB_ENV_READY_ON`) when unset;
/// `0`/`off`/`false` disables it; `verify`, `measure`, `full` keep their meanings.
typedef enum BbEnvReadyMode {
    BB_ENV_READY_OFF = 0,
    BB_ENV_READY_ON,
    BB_ENV_READY_VERIFY,
    BB_ENV_READY_MEASURE,
    BB_ENV_READY_FULL,
} BbEnvReadyMode;

static inline BbEnvReadyMode bb_env_ready_mode(void) {
    const char* value = bb_env("BB_V2_READY");
    if (!value || !value[0]) {
        return BB_ENV_READY_ON;
    }
    if (strcmp(value, "0") == 0 || strcmp(value, "off") == 0 || strcmp(value, "false") == 0) {
        return BB_ENV_READY_OFF;
    }
    if (value[0] == '1' || strcmp(value, "on") == 0 || strcmp(value, "true") == 0) {
        return BB_ENV_READY_ON;
    }
    if (strcmp(value, "verify") == 0) {
        return BB_ENV_READY_VERIFY;
    }
    if (strcmp(value, "measure") == 0) {
        return BB_ENV_READY_MEASURE;
    }
    if (strcmp(value, "full") == 0) {
        return BB_ENV_READY_FULL;
    }
    return BB_ENV_READY_OFF;
}

/// The variable as a number (decimal, or hex after 0x), or `fallback` when it is not set or empty.
static inline long long bb_env_int(const char* name, long long fallback) {
    const char* value = getenv(name);
    if (!value || !value[0]) {
        return fallback;
    }
    const int hex = value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
    return strtoll(value, NULL, hex ? 16 : 10);
}

/// The variable as a decimal fraction, or `fallback` when it is not set or empty.
static inline double bb_env_float(const char* name, double fallback) {
    const char* value = getenv(name);
    return value && value[0] ? strtod(value, NULL) : fallback;
}

#endif
