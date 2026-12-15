#pragma once

/*
 * Memory reads a stall report makes for a game's profile: what a waiting
 * thread's registers lead to, a few pointers deep. The expressions, like
 * the addresses in them, live only in the game profile (game.ini), never in
 * runtime code.
 *
 *   stall_dump = <module>+0x<offset> <register><steps>:0x<size>
 *
 * The thread is the one whose game lr at its svc (stall.c) is
 * <module>+<offset>. The value starts as that register, as the game had it
 * at its svc; each step then is "+0x<n>" or "-0x<n>" (add) or ">" (load the
 * 8-byte word at the value). The register is x0..x30 or sp; at a svc and at
 * a game_log call only x19..x28 are known, at a probe (o2n/gamelog.h) all.
 * The report shows <size> bytes at the result: up to O2N_PEEK_SIZE_MAX in
 * the log, as words; a larger size (up to
 * O2N_PEEK_FILE_MAX) goes to stall-dumps.bin in the log folder
 * and the log names its record.
 * Example: "main+0x1234 x22+0x10>>:0x38" reads the word at x22 + 0x10,
 * the word that one points at, and dumps 0x38 bytes there.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/patch.h"

#define O2N_PEEK_MAX 16
#define O2N_PEEK_STEPS 8
#define O2N_PEEK_SIZE_MAX 0x100u    /* logged as words */
#define O2N_PEEK_FILE_MAX 0x100000u /* written to stall-dumps.bin */
#define O2N_PEEK_TEXT_MAX 64

typedef struct {
    bool load;   /* ">": load the word at the value */
    int64_t add; /* otherwise: add this */
} O2nPeekStep;

#define O2N_PEEK_REG_SP 31

typedef struct {
    char module[O2N_PATCH_MODULE_MAX];
    uint32_t offset; /* the game lr that picks the thread */
    uint8_t reg;     /* 0..30, or O2N_PEEK_REG_SP */
    uint8_t nsteps;
    O2nPeekStep step[O2N_PEEK_STEPS];
    uint32_t size; /* 8..O2N_PEEK_FILE_MAX, a multiple of 8 */
    char text[O2N_PEEK_TEXT_MAX]; /* the expression, for the log */
} O2nPeek;

/* Parses the value of one stall_dump line. False on any syntax error. */
bool o2n_peek_parse(const char *value, O2nPeek *out);

/* True when the peek's register is one of the x19..x28 a svc or a game_log
   call keeps. */
static inline bool o2n_peek_callee_saved(const O2nPeek *p)
{
    return p->reg >= 19 && p->reg <= 28;
}

/* A test on a value, for a probe (game.ini probe_if, o2n/gamelog.h):
 *
 *   <module>+0x<offset> <register><steps>[&0x<mask>] <op> 0x<value>
 *
 * with the register and steps as above and op one of == != >= < (unsigned,
 * after the mask). The space before op is required. */
enum { O2N_PEEK_OP_EQ, O2N_PEEK_OP_NE, O2N_PEEK_OP_GE, O2N_PEEK_OP_LT };

typedef struct {
    O2nPeek at; /* module, offset, register and steps; size and text unused */
    uint64_t mask;
    uint64_t value;
    uint8_t op;
    char text[O2N_PEEK_TEXT_MAX]; /* the test, for the log */
} O2nPeekCond;

/* A value a probe logs (game.ini probe_values, o2n/gamelog.h):
 *
 *   <module>+0x<offset> <register><steps>
 *
 * with the register and steps as above; size unused, text the expression.
 * False on any syntax error. */
bool o2n_peek_parse_value(const char *value, O2nPeek *out);

/* Parses the value of one probe_if line. False on any syntax error. */
bool o2n_peek_parse_cond(const char *value, O2nPeekCond *out);

/* Reads the 8-byte word at addr into *out; false if it is not readable. */
typedef bool (*O2nPeekRead)(void *ctx, uint64_t addr, uint64_t *out);

/* Runs the steps from reg_value. Sets *addr to the result. False when a load
   failed; *failed_step is then its index. */
bool o2n_peek_eval(const O2nPeek *p, uint64_t reg_value, O2nPeekRead read, void *ctx,
                   uint64_t *addr, uint32_t *failed_step);

/* Evaluates the test from reg_value. False when a load failed. */
bool o2n_peek_cond_eval(const O2nPeekCond *c, uint64_t reg_value, O2nPeekRead read, void *ctx,
                        bool *result);
