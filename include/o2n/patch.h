#pragma once

/*
 * Word patches from a game's private profile: the per-game changes to game
 * code that the runtime cannot derive, such as a size the Switch 1 cannot
 * provide, or a trap on a silent failure path. The values live only in the
 * private profile (pushed to the card's game.ini), never in runtime code.
 *
 * One line per word:
 *   patch = <module>+0x<offset> 0x<old word> 0x<new word> [note]
 * The offset is from the module's start and must fall in its text. The word
 * there must be the old word, after the rewriter and hooks have run. Otherwise
 * the boot refuses, so a patch never lands on code it was not written for.
 *
 * A patch can belong to a named option set, which the player turns on or off
 * in the settings app (o2n/config.h):
 *   patch = @<option> <module>+0x<offset> 0x<old word> 0x<new word> [note]
 *
 * Code that does not fit in place goes in the profile's code cave: fresh
 * words the runtime sets aside in its patch area, module "cave", offsets from
 * the cave's start, old word 0x0 (the cave starts zeroed, 16-byte aligned).
 * A new word can be a branch whose distance is only known at boot:
 *   b:<module>+0x<offset>  or  bl:<module>+0x<offset>
 * (module "cave" too); the boot encodes it from the patch's own address.
 *
 * A module the game loads at run time with nn::ro is "nro<n>" (o2n/nro.h):
 * its patches are checked and applied when it loads, its branch words
 * encoded then. A call (bl:) from it beyond a branch's reach (ldr:ro may
 * place it gigabytes from the cave) goes through a veneer in its patch area
 * (ldr x16, br x16), only where the patch replaces a call. A boot module's
 * patch cannot branch into such a module.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define O2N_PATCH_MAX 512
#define O2N_PATCH_MODULE_MAX 16
#define O2N_PATCH_NOTE_MAX 64
#define O2N_PATCH_CAVE "cave"
#define O2N_PATCH_CAVE_MAX 0x4000u /* bytes */

/* A patch's new word: the word itself, or a branch to encode at boot. */
enum { O2N_PATCH_WORD = 0, O2N_PATCH_B = 1, O2N_PATCH_BL = 2 };

typedef struct {
    char module[O2N_PATCH_MODULE_MAX];
    uint32_t offset;
    uint32_t old_word;
    uint32_t new_word;
    char note[O2N_PATCH_NOTE_MAX];
    /* The option set the patch belongs to (o2n/config.h, game.ini "option"):
       0 = none, the patch always applies; k = the k-th option, applied only
       when that option is on. Set by the game.ini parser, not by
       o2n_patch_parse. */
    uint8_t option;
    /* O2N_PATCH_B / O2N_PATCH_BL: new_word is encoded at boot as a branch to
       target+target_offset (o2n_patch_branch); new_word is 0 until then. */
    uint8_t branch;
    char target[O2N_PATCH_MODULE_MAX];
    uint32_t target_offset;
} O2nPatch;

/* True for "nro<n>", a module loaded at run time (n: decimal digits). */
bool o2n_patch_is_nro(const char *module);

/* Moves the patches of nro<n> modules from patches[0..*count) to
   out[0..cap), keeping the order of both lists, and lowers *count. Returns
   how many moved, or -1 (nothing moved) when out has no room for them. */
int o2n_patch_split_nro(O2nPatch *patches, uint32_t *count, O2nPatch *out, uint32_t cap);

/* Parses the value of one patch line. False on any syntax error. */
bool o2n_patch_parse(const char *value, O2nPatch *out);
/* Parses a line that names a function by its first word, with no new word:
 *   <module>+0x<offset> 0x<first word> [note]
 * (game.ini game_log, see o2n/gamelog.h). new_word is 0. */
bool o2n_patch_parse_entry(const char *value, O2nPatch *out);

/* The cave the patches need: the end of the furthest word they patch or
   branch to in module "cave", in bytes (0: none). */
uint32_t o2n_patch_cave_bytes(const O2nPatch *patches, uint32_t count);

/*
 * Code lines: a run of cave words on one line, for code assembled from a
 * source (scripts/o2n_cave.py), so a routine does not take one patch line
 * per instruction:
 *   code = cave+0x<offset> <word> [<word> ...]
 * A word is 0x<hex> or a branch b:/bl:<module>+0x<offset>, encoded at boot
 * like a patch's. Code words are always written, whatever the options: the
 * patches that branch into them belong to the options. A code word may not
 * be set twice, nor share its place with a patch of module cave.
 */
#define O2N_CODE_WORDS (O2N_PATCH_CAVE_MAX / 4)
#define O2N_CODE_LINE_WORDS 16 /* words on one code line, at most */
#define O2N_CODE_BRANCH_MAX 32

typedef struct {
    uint32_t word[O2N_CODE_WORDS];
    uint8_t set[O2N_CODE_WORDS / 8]; /* a bit per word: set by a code line */
    uint32_t bytes;                  /* the end of the furthest code word */
    uint32_t count;                  /* words set */
    /* The branch words, as patches of module cave (old word 0, the word 0
       until boot encodes it). */
    O2nPatch branch[O2N_CODE_BRANCH_MAX];
    uint32_t branch_count;
} O2nCode;

/* Parses the value of one code line into code. False, with code unchanged,
   on a syntax error, a word outside the cave or set before, more than
   O2N_CODE_LINE_WORDS words, or too many branches. */
bool o2n_code_parse(const char *value, O2nCode *code);

/* True when code sets the cave word at byte offset off. */
bool o2n_code_has(const O2nCode *code, uint32_t off);

/* The index of the first patch of module cave whose word a code line also
   sets, or -1 when there is none. */
int o2n_code_clash(const O2nCode *code, const O2nPatch *patches, uint32_t count);

/* Encodes a B (link false) or BL at `site` to `target`. False when either is
   not 4-aligned or the target is out of reach (+-128 MiB). */
bool o2n_patch_branch(uint64_t site, uint64_t target, bool link, uint32_t *word);

/* The runtime address of a module's text (or of the cave), its size in
   *size; 0 if there is none. */
typedef uint64_t (*O2nPatchTextFn)(void *ctx, const char *module, uint32_t *size);

/* Encodes the new word of every branch patch (O2N_PATCH_B, O2N_PATCH_BL) in
   patches[0..count), from the addresses text() gives. Returns 0, or -1 with
   err set when a site or target has no code or the target is out of reach. */
int o2n_patch_branches(O2nPatch *patches, uint32_t count, O2nPatchTextFn text, void *ctx,
                       char *err, size_t errsz);

/* Applies the patches of module `name` to its image (segments at their
   memory offsets from image): a patch must lie in its text (the first
   text_size bytes) or its read-only data (ro_size bytes at ro_off), where
   game tables live. Checks every one of them before writing any. Sets
   applied[i] for each patch it applied. Returns the number applied, or -1
   with err set. */
int o2n_patch_apply(uint8_t *image, size_t text_size, size_t ro_off, size_t ro_size,
                    const char *name, const O2nPatch *patches, uint32_t count, bool *applied,
                    char *err, size_t errsz);

/* The cave's size in bytes: the end of its furthest patch word, patch
   branch target or code word (0: no cave). */
uint32_t o2n_cave_need(const O2nCode *code, const O2nPatch *patches, uint32_t count);

/* Writes the code words into the cave (cave_bytes long, its words still 0
   where code goes) and its branch words, encoded from the addresses text()
   gives as o2n_patch_branches does. Returns 0, or -1 with err set. */
int o2n_code_place(const O2nCode *code, uint32_t *cave, uint32_t cave_bytes, O2nPatchTextFn text,
                   void *ctx, char *err, size_t errsz);
