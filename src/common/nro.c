/* Modules loaded at run time with nn::ro: see o2n/nro.h. */
#include "o2n/nro.h"

#include "o2n/config.h"
#include "o2n/log.h"
#include "o2n/util.h"

#define NRO_HEADER_SIZE 0x80u
#define DT_NULL 0
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_STRSZ 10
#define DT_SYMENT 11

static int fail(char *err, size_t errsz, const char *msg, uint64_t a, uint64_t b)
{
    if (err && errsz) {
        o2n_snprintf(err, errsz, msg, (unsigned long long)a, (unsigned long long)b);
    }
    return -1;
}

/* The dynamic symbol tables, from MOD0's dynamic section: offsets into the
   ro segment. Left 0 when anything is missing (the module then gets no
   hooks; nothing else needs them). */
static void dynamic_tables(const uint8_t *img, uint64_t size, O2nNsoHeader *h)
{
    uint32_t mod0 = o2n_rd32(img + 4);
    if ((uint64_t)mod0 + 8 > size || (mod0 & 3) || /* in any segment (one game's: ro) */
        o2n_memcmp(img + mod0, "MOD0", 4) != 0) {
        return;
    }
    int64_t dyn = (int64_t)mod0 + (int32_t)o2n_rd32(img + mod0 + 4);
    uint64_t symtab = 0, strtab = 0, strsz = 0, syment = 24, hash = 0;
    for (int64_t at = dyn; at >= 0 && (uint64_t)at + 16 <= size && at < dyn + 0x1000 * 16;
         at += 16) {
        uint64_t tag = o2n_rd64(img + at), val = o2n_rd64(img + at + 8);
        if (tag == DT_NULL) {
            break;
        }
        switch (tag) {
        case DT_HASH:
            hash = val;
            break;
        case DT_STRTAB:
            strtab = val;
            break;
        case DT_SYMTAB:
            symtab = val;
            break;
        case DT_STRSZ:
            strsz = val;
            break;
        case DT_SYMENT:
            syment = val;
            break;
        }
    }
    uint64_t nsym = 0;
    if (hash && hash + 8 <= size) {
        nsym = o2n_rd32(img + hash + 4); /* nchain: one entry per symbol */
    } else if (strtab > symtab && syment) {
        nsym = (strtab - symtab) / syment;
    }
    uint64_t ro = h->seg[1].mem_off, ro_end = ro + h->seg[1].size;
    if (syment != 24 || !nsym || symtab < ro || symtab + nsym * 24 > ro_end || strtab < ro ||
        strtab + strsz > ro_end) {
        return;
    }
    h->dynsym_off = (uint32_t)(symtab - ro);
    h->dynsym_size = (uint32_t)(nsym * 24);
    h->dynstr_off = (uint32_t)(strtab - ro);
    h->dynstr_size = (uint32_t)strsz;
}

int o2n_nro_parse(const uint8_t *img, uint64_t nro_size, uint64_t bss_size, O2nNro *out,
                  char *err, size_t errsz)
{
    o2n_memset(out, 0, sizeof(*out));
    if (nro_size < NRO_HEADER_SIZE) {
        return fail(err, errsz, "image of 0x%llx bytes is smaller than an NRO header", nro_size,
                    0);
    }
    if (o2n_memcmp(img + 0x10, "NRO0", 4) != 0) {
        return fail(err, errsz, "no NRO0 magic", 0, 0);
    }
    uint64_t size = o2n_rd32(img + 0x18);
    if (O2N_ALIGN_UP(size, O2N_RO_PAGE) != nro_size) {
        return fail(err, errsz, "the header's size 0x%llx does not match the image's 0x%llx", size,
                    nro_size);
    }
    O2nNsoHeader *h = &out->hdr;
    uint64_t at = 0;
    for (int k = 0; k < 3; k++) {
        uint32_t off = o2n_rd32(img + 0x20 + 8 * k), sz = o2n_rd32(img + 0x24 + 8 * k);
        if (off != at || (off & (O2N_RO_PAGE - 1))) {
            return fail(err, errsz, "segment %llu at 0x%llx: segments must follow each other "
                        "from 0, page-aligned", (uint64_t)k, off);
        }
        h->seg[k].file_off = h->seg[k].mem_off = off;
        h->seg[k].size = h->seg[k].file_size = sz;
        at = (uint64_t)off + sz;
    }
    if (at != size || h->seg[0].size == 0) {
        return fail(err, errsz, "the segments end at 0x%llx, the image at 0x%llx", at, size);
    }
    h->bss_size = o2n_rd32(img + 0x38);
    if (O2N_ALIGN_UP((uint64_t)h->bss_size, O2N_RO_PAGE) > bss_size) {
        return fail(err, errsz, "the module needs 0x%llx bytes of bss, the buffer has 0x%llx",
                    h->bss_size, bss_size);
    }
    o2n_memcpy(h->module_id, img + 0x40, 32);
    out->image_size = nro_size;
    dynamic_tables(img, size, h);
    return 0;
}

int o2n_nrr_parse(const uint8_t *nrr, uint64_t size, uint32_t *table, uint32_t *count, char *err,
                  size_t errsz)
{
    if (size < 0x4d0 && !(size >= 0x350 && nrr[5] != 1)) {
        return fail(err, errsz, "NRR of 0x%llx bytes is smaller than its header", size, 0);
    }
    if (o2n_memcmp(nrr, "NRR0", 4) != 0) {
        return fail(err, errsz, "no NRR0 magic", 0, 0);
    }
    uint32_t at = nrr[5] == 1 ? 0x4c0 : 0x340;
    *table = o2n_rd32(nrr + at);
    *count = o2n_rd32(nrr + at + 4);
    if (*table < at + 8 || (uint64_t)*table + (uint64_t)*count * 32 > size) {
        return fail(err, errsz, "hash table at 0x%llx with %llu hashes lies outside the NRR",
                    *table, *count);
    }
    return 0;
}

uint32_t o2n_ro_register(O2nRo *ro, const O2nRoOps *ops, uint64_t addr, uint64_t size, char *err,
                         size_t errsz)
{
    if (!addr || (addr & (O2N_RO_PAGE - 1)) || addr + size < addr) {
        fail(err, errsz, "NRR address 0x%llx is not page-aligned", addr, 0);
        return O2N_RO_RC_INVALID_ADDRESS;
    }
    if (!size || (size & (O2N_RO_PAGE - 1))) {
        fail(err, errsz, "NRR size 0x%llx is not a whole number of pages", size, 0);
        return O2N_RO_RC_INVALID_SIZE;
    }
    /* Lazy memory: a reclaim may have given back zero pages of it. */
    if (ops->commit(ops->ctx, addr, size) != 0 || !ops->readable(ops->ctx, addr, size)) {
        fail(err, errsz, "NRR at 0x%llx (0x%llx bytes) is not readable", addr, size);
        return O2N_RO_RC_INVALID_ADDRESS;
    }
    uint32_t table, count;
    if (o2n_nrr_parse((const uint8_t *)(uintptr_t)addr, size, &table, &count, err, errsz) != 0) {
        return O2N_RO_RC_INVALID_NRR;
    }
    for (uint32_t k = 0; k < O2N_RO_MAX_NRR; k++) {
        if (!ro->nrr[k].size) {
            ro->nrr[k].addr = addr;
            ro->nrr[k].size = size;
            fail(err, errsz, "%llu hash(es)", count, 0);
            return 0;
        }
    }
    fail(err, errsz, "already %llu NRRs registered", O2N_RO_MAX_NRR, 0);
    return O2N_RO_RC_TOO_MANY_NRR;
}

uint32_t o2n_ro_unregister(O2nRo *ro, uint64_t addr)
{
    for (uint32_t k = 0; k < O2N_RO_MAX_NRR; k++) {
        if (ro->nrr[k].size && ro->nrr[k].addr == addr) {
            ro->nrr[k].addr = ro->nrr[k].size = 0;
            return 0;
        }
    }
    return O2N_RO_RC_NOT_REGISTERED;
}

/* True if a registered NRR (still readable) lists the hash. */
static bool registered(const O2nRo *ro, const O2nRoOps *ops, const uint8_t hash[32])
{
    for (uint32_t k = 0; k < O2N_RO_MAX_NRR; k++) {
        const O2nRoNrr *n = &ro->nrr[k];
        uint32_t table, count;
        if (!n->size || ops->commit(ops->ctx, n->addr, n->size) != 0 ||
            !ops->readable(ops->ctx, n->addr, n->size)) {
            continue;
        }
        const uint8_t *p = (const uint8_t *)(uintptr_t)n->addr;
        if (o2n_nrr_parse(p, n->size, &table, &count, NULL, 0) != 0) {
            continue;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (o2n_memcmp(p + table + 32 * (uint64_t)i, hash, 32) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* Commit and map one source range at dst, trying again when the map fails
   (a reclaim may have taken zero pages back in between). */
static uint32_t map_range(const O2nRoOps *ops, uint64_t dst, uint64_t src, uint64_t size,
                          uint32_t *retries)
{
    uint32_t rc = 0;
    for (uint32_t t = 0; t < O2N_RO_MAP_TRIES; t++) {
        if (t) {
            ++*retries;
            rc = ops->commit(ops->ctx, src, size);
            if (rc) {
                return rc;
            }
        }
        rc = ops->map(ops->ctx, dst, src, size);
        if (!rc) {
            return 0;
        }
    }
    return rc;
}

static void hex_hash(const uint8_t h[32], char out[17])
{
    static const char x[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[2 * i] = x[h[i] >> 4];
        out[2 * i + 1] = x[h[i] & 15];
    }
    out[16] = 0;
}

static uint32_t count_named(const O2nPatch *list, uint32_t count, const char *name)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        n += o2n_strcmp(list[i].module, name) == 0;
    }
    return n;
}

/* The game_log hooks and probes of module `name` (o2n/gamelog.h), each
   with its index in its list: the number installed, or -1 with err set. */
static int install_entries(const O2nRo *ro, const char *name, uint8_t *img, uint64_t text,
                           uint64_t base, O2nRewriteTarget *t, char *err, size_t errsz)
{
    int n = 0;
    for (int probe = 0; probe < 2; probe++) {
        const char *what = probe ? "probe" : "game_log";
        const O2nPatch *list = probe ? ro->probe : ro->game_log;
        uint32_t count = probe ? ro->probe_count : ro->game_log_count;
        uint64_t target = probe ? ro->probe_target : ro->game_log_target;
        for (uint32_t i = 0; i < count; i++) {
            const O2nPatch *g = &list[i];
            if (o2n_strcmp(g->module, name) != 0) {
                continue;
            }
            if (g->offset >= text) {
                o2n_snprintf(err, errsz, "%s %s+0x%x: not in its text", what, name, g->offset);
                return -1;
            }
            uint32_t w = o2n_rd32(img + g->offset);
            if (w != g->old_word) {
                o2n_snprintf(err, errsz, "%s %s+0x%x: the word there is 0x%08x, not 0x%08x",
                             what, name, g->offset, w, g->old_word);
                return -1;
            }
            char why[112];
            bool ok = probe ? o2n_hook_install_probe_at(img, text, base, t, g->offset, i, target,
                                                        why, sizeof(why))
                            : o2n_hook_install_at(img, text, base, t, g->offset, i, target, why,
                                                  sizeof(why));
            if (!ok) {
                o2n_snprintf(err, errsz, "%s %s+0x%x: %s", what, name, g->offset, why);
                return -1;
            }
            O2N_INFO("%s %s+0x%x: installed (%s)", what, name, g->offset,
                     g->note[0] ? g->note : "no note");
            n++;
        }
    }
    return n;
}

/* Where o2n_patch_branches finds code while a module loads: the module
   itself (not yet in ro->mod), the modules loaded before it, then the boot
   modules and the cave (ro->text). */
typedef struct {
    const O2nRo *ro;
    const char *name;
    uint64_t base;
    uint32_t text;
} RoText;

static uint64_t ro_text(void *ctx, const char *module, uint32_t *size)
{
    const RoText *t = ctx;
    if (o2n_strcmp(module, t->name) == 0) {
        *size = t->text;
        return t->base;
    }
    for (int k = 0; k < O2N_RO_MAX_NRO; k++) {
        const O2nRoModule *m = &t->ro->mod[k];
        if (m->base && o2n_strcmp(m->name, module) == 0) {
            *size = (uint32_t)m->text_size;
            return m->base;
        }
    }
    return t->ro->text ? t->ro->text(t->ro->text_ctx, module, size) : 0;
}

/* The profile patches of module `name`, on its image as rewritten and
   hooked (the module will run at base): the number applied, or -1 with err
   set and none applied. One module may hold every word boot's planner
   allows (O2N_PATCH_USE_MAX: patch lines and scene size words). ldr:ro is
   served on one thread, so the copies whose branch words are encoded live
   in static memory. */
static O2nPatch g_ro_use[O2N_PATCH_USE_MAX];
static bool g_ro_applied[O2N_PATCH_USE_MAX];

/* Words a far call's veneer takes in the patch area: an alignment nop at
   most, ldr x16, br x16, then the target's address (two words). */
#define FAR_VENEER_WORDS 5u

/* The profile's calls (bl:) out of module `name` into other code: each may
   need a veneer when that code lies out of a branch's reach. */
static uint32_t count_far_calls(const O2nRo *ro, const char *name)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < ro->patch_count; i++) {
        const O2nPatch *p = &ro->patches[i];
        n += o2n_strcmp(p->module, name) == 0 && p->branch == O2N_PATCH_BL &&
             o2n_strcmp(p->target, name) != 0;
    }
    return n;
}

/* A call (bl:) whose target is out of reach (the cave or a boot module, when
   ldr:ro placed the module gigabytes away) goes through a veneer in the
   module's patch area, which every word of its text reaches: ldr x16 with
   the target's address, br x16. x30 still holds the return address, so the
   code called returns with ret. Only where the patch replaces a call: x16
   (IP0 in AAPCS64, which linker veneers use the same way) is free across a
   call, not at any other instruction. A plain branch (b:) gets none: it
   stays an error. Such a patch becomes a plain word. */
static int far_calls(O2nPatch *use, uint32_t n, const RoText *rt, O2nRewriteTarget *t,
                     char *err, size_t errsz)
{
    for (uint32_t i = 0; i < n; i++) {
        O2nPatch *p = &use[i];
        if (p->branch != O2N_PATCH_BL || o2n_strcmp(p->target, rt->name) == 0) {
            continue;
        }
        uint32_t tsize = 0;
        uint64_t tgt = ro_text((void *)rt, p->target, &tsize);
        if (!tgt || p->target_offset >= tsize || p->offset >= rt->text) {
            continue; /* o2n_patch_branches says what is wrong */
        }
        uint64_t site = rt->base + p->offset, dest = tgt + p->target_offset;
        uint32_t w;
        if (o2n_patch_branch(site, dest, true, &w)) {
            continue; /* in reach: encoded as it is */
        }
        if ((p->old_word & 0xfc000000u) != 0x94000000u) {
            o2n_snprintf(err, errsz, "patch %s+0x%x: bl:%s+0x%x is out of reach, and a veneer "
                         "needs a call there (x16 free)", p->module, p->offset, p->target,
                         p->target_offset);
            return -1;
        }
        /* The address word 8-aligned for the ldr. */
        uint32_t at = t->patch_used + ((t->patch_used + 2) & 1);
        if (at + 4 > t->patch_cap) {
            o2n_snprintf(err, errsz, "patch %s+0x%x: no room for a veneer to %s+0x%x", p->module,
                         p->offset, p->target, p->target_offset);
            return -1;
        }
        uint64_t vaddr = t->patch_addr + (uint64_t)at * 4;
        if (!o2n_patch_branch(site, vaddr, true, &w)) {
            o2n_snprintf(err, errsz, "patch %s+0x%x: its veneer is out of reach", p->module,
                         p->offset);
            return -1;
        }
        if (at != t->patch_used) {
            t->patch[t->patch_used] = 0xd503201fu; /* nop */
        }
        t->patch[at] = 0x58000050u;     /* ldr x16, #8 */
        t->patch[at + 1] = 0xd61f0200u; /* br x16 */
        t->patch[at + 2] = (uint32_t)dest;
        t->patch[at + 3] = (uint32_t)(dest >> 32);
        t->patch_used = at + 4;
        p->branch = O2N_PATCH_WORD;
        p->new_word = w;
    }
    return 0;
}

static int apply_patches(const O2nRo *ro, const char *name, uint8_t *img, const O2nNro *nro,
                         uint64_t base, O2nRewriteTarget *t, char *err, size_t errsz)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < ro->patch_count; i++) {
        if (o2n_strcmp(ro->patches[i].module, name) == 0) {
            if (n == O2N_PATCH_USE_MAX) {
                o2n_snprintf(err, errsz, "more than %u patch words for this module", n);
                return -1;
            }
            g_ro_use[n++] = ro->patches[i];
        }
    }
    if (!n) {
        return 0;
    }
    const uint64_t text = nro->hdr.seg[0].size;
    RoText rt = {ro, name, base, (uint32_t)text};
    if (far_calls(g_ro_use, n, &rt, t, err, errsz) < 0 ||
        o2n_patch_branches(g_ro_use, n, ro_text, &rt, err, errsz) < 0) {
        return -1;
    }
    o2n_memset(g_ro_applied, 0, sizeof(g_ro_applied));
    return o2n_patch_apply(img, text, nro->hdr.seg[1].mem_off, nro->hdr.seg[1].size, name,
                           g_ro_use, n, g_ro_applied, err, errsz);
}

uint32_t o2n_ro_map(O2nRo *ro, const O2nRoOps *ops, uint64_t nro_addr, uint64_t nro_size,
                    uint64_t bss_addr, uint64_t bss_size, uint64_t *out, O2nRoLoadInfo *info,
                    char *err, size_t errsz)
{
    o2n_memset(info, 0, sizeof(*info));
    info->slot = -1;
    *out = 0;
    const uint64_t pm = O2N_RO_PAGE - 1;
    if (!nro_addr || (nro_addr & pm) || nro_addr + nro_size < nro_addr ||
        (bss_size && (!bss_addr || (bss_addr & pm) || bss_addr + bss_size < bss_addr))) {
        fail(err, errsz, "image at 0x%llx or bss at 0x%llx is not page-aligned", nro_addr,
             bss_addr);
        return O2N_RO_RC_INVALID_ADDRESS;
    }
    if (!nro_size || (nro_size & pm) || (bss_size & pm)) {
        fail(err, errsz, "image size 0x%llx or bss size 0x%llx is not a whole number of pages",
             nro_size, bss_size);
        return O2N_RO_RC_INVALID_SIZE;
    }
    int slot = -1;
    for (int k = 0; k < O2N_RO_MAX_NRO && slot < 0; k++) {
        if (!ro->mod[k].base) {
            slot = k;
        }
    }
    if (slot < 0) {
        fail(err, errsz, "already %llu modules loaded", O2N_RO_MAX_NRO, 0);
        return O2N_RO_RC_TOO_MANY_NRO;
    }

    ops->hold(ops->ctx, nro_addr, nro_size, bss_addr, bss_size);
    uint32_t rc = ops->commit(ops->ctx, nro_addr, nro_size);
    if (!rc && bss_size) {
        rc = ops->commit(ops->ctx, bss_addr, bss_size);
    }
    if (rc) {
        fail(err, errsz, "mapping the game's lazy memory under the image or bss failed (0x%llx)",
             rc, 0);
        goto out_hold;
    }
    if (!ops->plain(ops->ctx, nro_addr, nro_size) ||
        (bss_size && !ops->plain(ops->ctx, bss_addr, bss_size))) {
        fail(err, errsz, "the image (0x%llx) or bss (0x%llx) is not plain read-write memory",
             nro_addr, bss_addr);
        rc = O2N_RO_RC_INVALID_ADDRESS;
        goto out_hold;
    }
    uint8_t *img = (uint8_t *)(uintptr_t)nro_addr;
    O2nNro nro;
    if (o2n_nro_parse(img, nro_size, bss_size, &nro, err, errsz) != 0) {
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_hold;
    }
    uint8_t hash[32];
    ops->sha256(ops->ctx, img, nro_size, hash);
    if (!registered(ro, ops, hash)) {
        char hx[17];
        hex_hash(hash, hx);
        o2n_snprintf(err, errsz, "the image's SHA-256 (%s...) is in no registered NRR", hx);
        rc = O2N_RO_RC_NOT_REGISTERED;
        goto out_hold;
    }
    for (int k = 0; k < O2N_RO_MAX_NRO; k++) {
        if (ro->mod[k].base && o2n_memcmp(ro->mod[k].build_id, nro.hdr.module_id, 32) == 0) {
            o2n_snprintf(err, errsz, "a module with this build ID is loaded already (%s)",
                         ro->mod[k].name);
            rc = O2N_RO_RC_ALREADY_LOADED;
            goto out_hold;
        }
    }

    /* Patch area: the rewriter's bound, plus veneers for the hooks. */
    const uint64_t text = nro.hdr.seg[0].size;
    o2n_rewrite_scan((const uint32_t *)img, text / 4, &ro->opt, &info->st);
    if (info->st.unsupported) {
        fail(err, errsz, "%llu instruction(s) the rewriter cannot translate; first at text+0x%llx",
             info->st.unsupported, info->st.first_unsupported_off);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_hold;
    }
    /* Its name: the same for every load of this build ID (profile patches
       name it). */
    uint32_t id = 0;
    while (id < ro->nids && o2n_memcmp(ro->ids[id], nro.hdr.module_id, 32) != 0) {
        id++;
    }
    if (id == ro->nids && ro->nids < O2N_RO_MAX_IDS) {
        o2n_memcpy(ro->ids[ro->nids++], nro.hdr.module_id, 32);
    }
    char name[12];
    if (id < O2N_RO_MAX_IDS) {
        o2n_snprintf(name, sizeof(name), "nro%u", id);
    } else {
        o2n_snprintf(name, sizeof(name), "nro?");
    }
    /* The image is still the game's own bytes, registered in an NRR: the
       rewrite below is the first change. */
    if (ops->save) {
        ops->save(ops->ctx, img, nro_size, nro.hdr.module_id, name);
    }
    uint32_t nhooks = ro->hook_count < O2N_HOOK_TABLE_MAX ? ro->hook_count : O2N_HOOK_TABLE_MAX;
    uint32_t nlog = count_named(ro->game_log, ro->game_log_count, name);
    uint32_t nprobe = count_named(ro->probe, ro->probe_count, name);
    uint64_t words = info->st.patch_words + o2n_hook_reserve_words(nhooks) +
                     o2n_hook_reserve_words(nlog) + o2n_probe_reserve_words(nprobe) +
                     (uint64_t)count_far_calls(ro, name) * FAR_VENEER_WORDS;
    uint64_t patch_size = O2N_ALIGN_UP(words * 4 + 16, O2N_RO_PAGE);
    if (patch_size + text > O2N_RO_BRANCH_REACH) {
        fail(err, errsz, "text of 0x%llx bytes and a patch area of 0x%llx bytes are beyond a "
             "branch's reach", text, patch_size);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_hold;
    }
    void *patch = ops->alloc(ops->ctx, patch_size);
    if (!patch) {
        fail(err, errsz, "no 0x%llx bytes of runtime memory for the patch area", patch_size, 0);
        rc = O2N_RO_RC_INTERNAL;
        goto out_hold;
    }

    ops->lock(ops->ctx, true);
    uint64_t start = ops->find(ops->ctx, patch_size + nro_size + bss_size);
    if (!start) {
        ops->lock(ops->ctx, false);
        fail(err, errsz, "no free code address space for 0x%llx bytes",
             patch_size + nro_size + bss_size, 0);
        rc = O2N_RO_RC_OUT_OF_ADDRESS_SPACE;
        goto out_patch;
    }
    const uint64_t base = start + patch_size;
    O2nRewriteTarget t = {
        .text = (uint32_t *)img,
        .text_words = text / 4,
        .text_addr = base,
        .patch = (uint32_t *)patch,
        .patch_cap = patch_size / 4,
        .patch_addr = start,
    };
    char rerr[120] = "";
    if (o2n_rewrite_apply(&t, &ro->opt, &info->st, rerr, sizeof(rerr)) != 0) {
        ops->lock(ops->ctx, false);
        o2n_snprintf(err, errsz, "rewrite: %s (the image is partly rewritten)", rerr);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_patch;
    }
    bool installed[O2N_HOOK_TABLE_MAX] = {false};
    info->hooks = nhooks ? o2n_hook_install(img, nro_size, &nro.hdr, base, &t, ro->hooks, nhooks,
                                            installed, rerr, sizeof(rerr))
                         : 0;
    if (info->hooks < 0) {
        ops->lock(ops->ctx, false);
        o2n_snprintf(err, errsz, "hooks: %s (the image is rewritten)", rerr);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_patch;
    }
    info->entries = install_entries(ro, name, img, text, base, &t, rerr, sizeof(rerr));
    if (info->entries < 0) {
        ops->lock(ops->ctx, false);
        o2n_snprintf(err, errsz, "%s (the image is rewritten)", rerr);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_patch;
    }
    info->patches = apply_patches(ro, name, img, &nro, base, &t, rerr, sizeof(rerr));
    if (info->patches < 0) {
        ops->lock(ops->ctx, false);
        o2n_snprintf(err, errsz, "%s: %s (the image is rewritten)", name, rerr);
        rc = O2N_RO_RC_INVALID_NRO;
        goto out_patch;
    }
    info->patch_used = t.patch_used;
    /* Only the used part of the bound stays: copied into memory of its size
       (the stubs' addresses do not change; the rest of the range below the
       image stays unmapped). */
    const uint64_t used = O2N_ALIGN_UP(t.patch_used * 4, O2N_RO_PAGE);
    if (used < patch_size) {
        void *exact = used ? ops->alloc(ops->ctx, used) : NULL;
        if (exact || !used) {
            if (exact) {
                o2n_memcpy(exact, patch, used);
            }
            ops->release(ops->ctx, patch);
            patch = exact;
            patch_size = used;
        }
    }

    /* Patch area, image, bss: three aliases, as low to high. */
    int mapped = 0;
    rc = patch_size ? ops->map(ops->ctx, start, (uint64_t)(uintptr_t)patch, patch_size) : 0;
    if (!rc) {
        mapped = 1;
        rc = map_range(ops, base, nro_addr, nro_size, &info->map_retries);
    }
    if (!rc) {
        mapped = 2;
        rc = bss_size ? map_range(ops, base + nro_size, bss_addr, bss_size, &info->map_retries)
                      : 0;
    }
    if (!rc) {
        mapped = 3;
    }
    ops->lock(ops->ctx, false);
    if (rc) {
        fail(err, errsz, "svcMapProcessCodeMemory of part %llu failed (0x%llx); the image is "
             "rewritten", (uint64_t)mapped, rc);
        goto out_unmap;
    }
    const uint64_t ro_off = nro.hdr.seg[1].mem_off, rw_off = nro.hdr.seg[2].mem_off;
    struct {
        uint64_t addr, size;
        uint32_t perm;
    } parts[5] = {
        {start, patch_size, 5},
        {base, ro_off, 5},
        {base + ro_off, rw_off - ro_off, 1},
        {base + rw_off, nro_size - rw_off, 3},
        {base + nro_size, bss_size, 3},
    };
    for (int k = 0; k < 5; k++) {
        if (parts[k].size && (rc = ops->protect(ops->ctx, parts[k].addr, parts[k].size,
                                                parts[k].perm)) != 0) {
            fail(err, errsz, "permissions of part %llu: 0x%llx", (uint64_t)k, rc);
            goto out_unmap;
        }
    }

    O2nRoModule *m = &ro->mod[slot];
    m->base = base;
    m->start = start;
    m->nro_src = nro_addr;
    m->nro_size = nro_size;
    m->bss_src = bss_addr;
    m->bss_size = bss_size;
    m->patch_mem = patch;
    m->patch_size = patch_size;
    m->text_size = text;
    m->ro_size = rw_off - ro_off;
    o2n_memcpy(m->build_id, nro.hdr.module_id, 32);
    o2n_snprintf(m->name, sizeof(m->name), "%s", name);
    info->slot = slot;
    ops->hold(ops->ctx, 0, 0, 0, 0);
    *out = base;
    return 0;

out_unmap:
    if (mapped >= 3 && bss_size) {
        ops->unmap(ops->ctx, base + nro_size, bss_addr, bss_size);
    }
    if (mapped >= 2) {
        ops->unmap(ops->ctx, base, nro_addr, nro_size);
    }
    if (mapped >= 1 && patch_size) {
        ops->unmap(ops->ctx, start, (uint64_t)(uintptr_t)patch, patch_size);
    }
out_patch:
    if (patch) {
        ops->release(ops->ctx, patch);
    }
out_hold:
    ops->hold(ops->ctx, 0, 0, 0, 0);
    return rc;
}

uint32_t o2n_ro_unmap(O2nRo *ro, const O2nRoOps *ops, uint64_t base, int *slot, char *err,
                      size_t errsz)
{
    *slot = -1;
    O2nRoModule *m = NULL;
    for (int k = 0; k < O2N_RO_MAX_NRO && !m; k++) {
        if (ro->mod[k].base && ro->mod[k].base == base) {
            m = &ro->mod[k];
            *slot = k;
        }
    }
    if (!m) {
        fail(err, errsz, "no module is loaded at 0x%llx", base, 0);
        return O2N_RO_RC_NOT_LOADED;
    }
    /* High to low; the patch memory goes back only once it is unmapped. */
    uint32_t rc = 0;
    if (m->bss_size) {
        rc = ops->unmap(ops->ctx, m->base + m->nro_size, m->bss_src, m->bss_size);
    }
    if (!rc) {
        rc = ops->unmap(ops->ctx, m->base, m->nro_src, m->nro_size);
    }
    if (!rc && m->patch_size) {
        rc = ops->unmap(ops->ctx, m->start, (uint64_t)(uintptr_t)m->patch_mem, m->patch_size);
    }
    if (rc) {
        fail(err, errsz, "svcUnmapProcessCodeMemory failed (0x%llx); the module stays mapped",
             rc, 0);
        return rc;
    }
    if (m->patch_mem) {
        ops->release(ops->ctx, m->patch_mem);
    }
    o2n_memset(m, 0, sizeof(*m));
    return 0;
}
