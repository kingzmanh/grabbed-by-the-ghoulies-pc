/* Build shim for the DSP56300 semantics (xemu, GPL-2) inside the MSVC runtime. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <ctype.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
typedef long long ssize_t;   /* 64-bit like the gcc build: dsp_dma compares it against unsigned sizes */
#define likely(x) (x)
#define unlikely(x) (x)
static inline uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void stl_le_p(void *p, uint32_t v) { memcpy(p, &v, 4); }
#define trace_event_get_state(x) 0
#define trace_dsp_read_peripheral(...) do {} while (0)
#define trace_dsp_write_peripheral(...) do {} while (0)
#define trace_dsp56k_execute_instruction(...) do {} while (0)
#define trace_dsp56k_execute_instruction_disasm(...) do {} while (0)
