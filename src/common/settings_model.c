#include "o2n/settings_model.h"

#include <string.h>

#include "o2n/pgate.h"
#include "o2n/upscale.h"
#include "o2n/util.h"

/* Whether option k changes anything itself: a patch, a shader swap, a
   shader_depth_off line, a gpu_max_anisotropy line or a scene_fxaa line of
   its own. */
static bool option_has_effect(const O2nGameInfo *gi, uint32_t k)
{
    if (gi->max_aniso_opt[k] || (gi->scene_fxaa && gi->scene_fxaa_opt == k + 1)) {
        return true;
    }
    for (uint32_t i = 0; i < gi->patch_count; i++) {
        if (gi->patch[i].option == k + 1) {
            return true;
        }
    }
    for (uint32_t i = 0; i < gi->shader_swap_count; i++) {
        if (gi->shader_swap[i].option == k + 1) {
            return true;
        }
    }
    for (uint32_t i = 0; i < gi->shader_depth_off_count; i++) {
        if (gi->shader_depth_off[i].option == k + 1) {
            return true;
        }
    }
    return false;
}

/* Whether option k is a member of gi's upscale group. */
static bool in_upscale_group(const O2nGameInfo *gi, uint32_t k)
{
    size_t g = strlen(gi->upscale_group);
    return g && o2n_option_group_len(gi->option[k].name) == g &&
           strncmp(gi->option[k].name, gi->upscale_group, g) == 0;
}

uint32_t o2n_option_rows(const O2nGameInfo *gi, O2nOptionRow *rows, uint32_t cap)
{
    uint32_t n = 0;
    for (uint32_t k = 0; k < gi->option_count; k++) {
        bool seen = false;
        for (uint32_t m = 0; m < k; m++) {
            seen |= o2n_option_same_group(gi->option[m].name, gi->option[k].name);
        }
        if (seen || n >= cap || in_upscale_group(gi, k)) {
            continue;
        }
        O2nOptionRow *r = &rows[n++];
        memset(r, 0, sizeof(*r));
        r->none_member = -1;
        r->group = o2n_option_group_len(gi->option[k].name) != 0;
        for (uint32_t m = k; m < gi->option_count; m++) {
            if (m != k && !(r->group && o2n_option_same_group(gi->option[m].name,
                                                               gi->option[k].name))) {
                continue;
            }
            if (r->group && r->none_member < 0 && !option_has_effect(gi, m)) {
                r->none_member = (int)m;
                continue;
            }
            r->member[r->count++] = m;
            for (uint32_t i = 0; i < gi->shader_swap_count; i++) {
                r->swaps |= gi->shader_swap[i].option == m + 1;
            }
        }
        if (!r->count) { /* nothing but the game's own code: an ordinary member */
            r->member[r->count++] = (uint32_t)r->none_member;
            r->none_member = -1;
        }
    }
    return n;
}

/* The value part of a group member's label "<title>: <value>", or NULL. */
static const char *label_value(const O2nOption *o)
{
    const char *p = strstr(o->label, ": ");
    return p && p != o->label && p[2] ? p + 2 : NULL;
}

uint32_t o2n_option_row_choices(const O2nOptionRow *row)
{
    return row->group ? row->count + 1 : 2;
}

int o2n_option_row_choice(const O2nGameInfo *gi, const O2nConfig *cfg, const O2nOptionRow *row)
{
    if (!row->group) {
        return o2n_option_on(gi, cfg, row->member[0], NULL) ? 1 : 0;
    }
    for (uint32_t i = 0; i < row->count; i++) {
        if (o2n_option_on(gi, cfg, row->member[i], NULL)) {
            return (int)i + 1;
        }
    }
    return 0;
}

bool o2n_option_row_set(const O2nGameInfo *gi, O2nConfig *cfg, const O2nOptionRow *row, int choice)
{
    if (!row->group) {
        return o2n_config_set_option(cfg, gi->option[row->member[0]].name, choice != 0);
    }
    /* Every member is written, so the choice also holds against a member
       that is on by default (choice 0 then means none). */
    for (uint32_t i = 0; i < row->count; i++) {
        if (!o2n_config_set_option(cfg, gi->option[row->member[i]].name, (int)i + 1 == choice)) {
            return false;
        }
    }
    if (row->none_member >= 0 &&
        !o2n_config_set_option(cfg, gi->option[row->none_member].name, choice == 0)) {
        return false;
    }
    return true;
}

void o2n_option_row_title(const O2nGameInfo *gi, const O2nOptionRow *row, char *out, size_t outsz)
{
    const O2nOption *first = &gi->option[row->member[0]];
    if (!row->group) {
        o2n_strlcpy(out, first->label[0] ? first->label : first->name, outsz);
        return;
    }
    const char *v = label_value(first);
    if (v) {
        o2n_snprintf(out, outsz, "%.*s", (int)(v - 2 - first->label), first->label);
        return;
    }
    size_t g = o2n_option_group_len(first->name);
    o2n_snprintf(out, outsz, "%.*s", (int)g, first->name);
}

void o2n_option_row_value(const O2nGameInfo *gi, const O2nConfig *cfg, const O2nOptionRow *row,
                          int choice, char *out, size_t outsz)
{
    (void)cfg;
    if (!row->group) {
        o2n_strlcpy(out, choice ? "On" : "Off", outsz);
        return;
    }
    if (choice <= 0 || (uint32_t)choice > row->count) {
        if (row->none_member >= 0) {
            const O2nOption *o = &gi->option[row->none_member];
            const char *v = label_value(o);
            o2n_strlcpy(out, v ? v : o->name + o2n_option_group_len(o->name) + 1, outsz);
        } else {
            o2n_strlcpy(out, "Default", outsz);
        }
        return;
    }
    uint32_t k = row->member[choice - 1];
    if (label_value(&gi->option[k])) {
        o2n_strlcpy(out, label_value(&gi->option[k]), outsz);
    } else {
        const char *name = gi->option[k].name;
        o2n_strlcpy(out, name + o2n_option_group_len(name) + 1, outsz);
    }
}

void o2n_option_row_note(const O2nGameInfo *gi, const O2nConfig *cfg, const O2nOptionRow *row,
                         char *out, size_t outsz)
{
    out[0] = 0;
    int c = o2n_option_row_choice(gi, cfg, row);
    const O2nOption *chosen = !row->group           ? &gi->option[row->member[0]]
                              : c > 0               ? &gi->option[row->member[c - 1]]
                              : row->none_member >= 0 ? &gi->option[row->none_member]
                                                      : NULL;
    if (chosen && chosen->note[0]) {
        o2n_strlcpy(out, chosen->note, outsz);
        return;
    }
    if (!row->group) {
        return; /* the title is the option's label */
    }
    if (c <= 0) {
        if (chosen && !label_value(chosen)) {
            o2n_strlcpy(out, chosen->label, outsz);
        }
        return;
    }
    /* A "<title>: <value>" label is already the row's title and value. */
    if (!label_value(chosen)) {
        o2n_strlcpy(out, chosen->label, outsz);
    }
}

bool o2n_graphics_rows(const O2nGameInfo *gi)
{
    return gi->scene_site_count != 0;
}

uint32_t o2n_render_choice(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    return o2n_render_size_index(gi, cfg->render_w, cfg->render_h);
}

static O2nSize render_size(const O2nGameInfo *gi, uint32_t index)
{
    O2nSize list[O2N_RENDER_SIZE_MAX];
    uint32_t n = o2n_render_sizes(gi, list, O2N_RENDER_SIZE_MAX);
    return list[index < n ? index : n - 1];
}

void o2n_render_set(const O2nGameInfo *gi, O2nConfig *cfg, uint32_t choice)
{
    O2nSize s = render_size(gi, choice);
    cfg->render_w = s.w;
    cfg->render_h = s.h;
    cfg->render_set = true;
}

void o2n_size_text(const O2nGameInfo *gi, uint32_t index, char *out, size_t outsz)
{
    O2nSize s = render_size(gi, index);
    o2n_snprintf(out, outsz, "%ux%u", s.w, s.h);
}

/* A game without an upscale group of its own: the Upscaling row offers the
   runtime's present upscalers (o2n/upscale.h), which scale the whole
   picture. */
static bool runtime_upscalers(const O2nGameInfo *gi)
{
    return !gi->upscale_group[0];
}

void o2n_render_note(const O2nGameInfo *gi, const O2nConfig *cfg, char *out, size_t outsz)
{
    O2nSceneChoice sc;
    o2n_scene_choice(gi, cfg, &sc);
    if (sc.rw == O2N_OUTPUT_WIDTH && sc.rh == O2N_OUTPUT_HEIGHT) {
        o2n_strlcpy(out, "Lower: lighter, blurrier", outsz);
    } else if (sc.pw != sc.rw) {
        o2n_strlcpy(out, "3D only, text stays sharp", outsz);
    } else if (runtime_upscalers(gi)) {
        o2n_strlcpy(out, "Text gets stretched too", outsz);
    } else {
        o2n_strlcpy(out, "Text gets stretched too", outsz);
    }
}

/* The upscale group's members, in game.ini order; returns the count. */
static uint32_t upscale_members(const O2nGameInfo *gi, uint32_t *out)
{
    uint32_t n = 0;
    for (uint32_t k = 0; k < gi->option_count; k++) {
        if (in_upscale_group(gi, k)) {
            out[n++] = k;
        }
    }
    return n;
}

uint32_t o2n_upscale_choices(const O2nGameInfo *gi)
{
    if (runtime_upscalers(gi)) {
        return O2N_UP_COUNT;
    }
    uint32_t m[O2N_OPTION_MAX];
    return 1 + upscale_members(gi, m);
}

uint32_t o2n_upscale_choice(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (runtime_upscalers(gi)) {
        return o2n_present_upscale(gi, cfg);
    }
    uint32_t m[O2N_OPTION_MAX];
    uint32_t n = upscale_members(gi, m);
    int k = o2n_upscaling_member(gi, cfg);
    for (uint32_t i = 0; i < n; i++) {
        if ((int)m[i] == k) {
            return i + 1;
        }
    }
    return 0;
}

void o2n_upscale_set(const O2nGameInfo *gi, O2nConfig *cfg, uint32_t choice)
{
    uint32_t m[O2N_OPTION_MAX];
    uint32_t n = upscale_members(gi, m);
    cfg->upscaling[0] = 0;
    cfg->upscaling_set = true;
    if (runtime_upscalers(gi)) {
        o2n_strlcpy(cfg->upscaling, o2n_up_name(choice), sizeof(cfg->upscaling));
        return;
    }
    if (choice >= 1 && choice <= n) {
        const char *name = gi->option[m[choice - 1]].name;
        o2n_strlcpy(cfg->upscaling, name + o2n_option_group_len(name) + 1,
                    sizeof(cfg->upscaling));
    }
}

void o2n_upscale_value(const O2nGameInfo *gi, uint32_t choice, char *out, size_t outsz)
{
    if (runtime_upscalers(gi)) {
        o2n_strlcpy(out, o2n_up_label(choice), outsz);
        return;
    }
    uint32_t m[O2N_OPTION_MAX];
    uint32_t n = upscale_members(gi, m);
    if (choice < 1 || choice > n) {
        o2n_strlcpy(out, "None", outsz);
        return;
    }
    const O2nOption *o = &gi->option[m[choice - 1]];
    const char *v = label_value(o);
    o2n_strlcpy(out, v ? v : o->name + o2n_option_group_len(o->name) + 1, outsz);
}

bool o2n_upscale_inactive(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    O2nSceneChoice sc;
    o2n_scene_choice(gi, cfg, &sc);
    if (runtime_upscalers(gi)) {
        /* The picture is the render size: at full size nothing to scale. */
        return o2n_present_upscale(gi, cfg) != O2N_UP_NONE && sc.rw == O2N_OUTPUT_WIDTH &&
               sc.rh == O2N_OUTPUT_HEIGHT;
    }
    /* At full size an upscaler has nothing to do, unless the game always
       upscales. */
    return sc.upscaler && !sc.cap && !sc.dyn && !gi->upscale_always;
}

void o2n_upscale_note(const O2nGameInfo *gi, const O2nConfig *cfg, char *out, size_t outsz)
{
    int k = o2n_upscaling_member(gi, cfg);
    O2nSceneChoice sc;
    o2n_scene_choice(gi, cfg, &sc);
    bool full = sc.rw == O2N_OUTPUT_WIDTH && sc.rh == O2N_OUTPUT_HEIGHT;
    uint32_t rt = runtime_upscalers(gi) ? o2n_present_upscale(gi, cfg) : O2N_UP_NONE;
    if (runtime_upscalers(gi) && full && sc.dyn) {
        /* The picture stays 1280x720: the game stretches a lowered scene in
           its own passes, before the runtime sees the picture. */
        o2n_snprintf(out, outsz, "No effect at %ux%u", O2N_OUTPUT_WIDTH, O2N_OUTPUT_HEIGHT);
    } else if (rt != O2N_UP_NONE && full) {
        o2n_snprintf(out, outsz, "No effect at %ux%u", O2N_OUTPUT_WIDTH,
                     O2N_OUTPUT_HEIGHT);
    } else if (rt == O2N_UP_SHARP) {
        o2n_strlcpy(out, "Lighter than FSR 1", outsz);
    } else if (rt == O2N_UP_FSR1) {
        o2n_strlcpy(out, "Sharpest, heaviest", outsz);
    } else if (k < 0 && full && sc.dyn) {
        o2n_strlcpy(out, "Drops get a plain stretch", outsz);
    } else if (k < 0 && full && gi->upscale_always) {
        o2n_strlcpy(out, "Plain stretch", outsz);
    } else if (k < 0 && full) {
        o2n_snprintf(out, outsz, "No effect at %ux%u", O2N_OUTPUT_WIDTH,
                     O2N_OUTPUT_HEIGHT);
    } else if (k < 0) {
        o2n_strlcpy(out, "Plain stretch, text too", outsz);
    } else if (o2n_upscale_inactive(gi, cfg)) {
        o2n_snprintf(out, outsz, "No effect at %ux%u", O2N_OUTPUT_WIDTH,
                     O2N_OUTPUT_HEIGHT);
    } else if (gi->option[k].note[0]) {
        o2n_strlcpy(out, gi->option[k].note, outsz);
    } else if (gi->upscale_always) {
        o2n_strlcpy(out, "Upscales the 3D", outsz);
    } else {
        o2n_strlcpy(out, "3D only, text stays sharp", outsz);
    }
}

/* Why dynamic resolution, turned on, does nothing: NULL when it works or
   is off. */
enum { IDLE_NONE = 0, IDLE_FPS, IDLE_SMALLEST, IDLE_FLOOR };
static int dynamic_idle(const O2nGameInfo *gi, const O2nConfig *cfg, O2nSceneChoice *sc)
{
    o2n_scene_choice(gi, cfg, sc);
    if (!cfg->dynamic || sc->dyn) {
        return IDLE_NONE;
    }
    if (!cfg->fps_limit) {
        return IDLE_FPS;
    }
    return o2n_render_choice(gi, cfg) == o2n_floor_choices(gi) ? IDLE_SMALLEST : IDLE_FLOOR;
}

/* The reason both rows give for an idle dynamic resolution, other than
   the fps limit. */
static void idle_size_note(int idle, const O2nSceneChoice *sc, bool dynamic_row, char *out,
                           size_t outsz)
{
    if (idle == IDLE_SMALLEST) {
        o2n_strlcpy(out, "Render resolution is already the lowest", outsz);
    } else if (dynamic_row) {
        o2n_snprintf(out, outsz, "Lowest resolution must be below %ux%u", sc->rw, sc->rh);
    } else {
        o2n_strlcpy(out, "Must be below the render resolution", outsz);
    }
}

void o2n_dynamic_note(const O2nGameInfo *gi, const O2nConfig *cfg, char *out, size_t outsz)
{
    O2nSceneChoice sc;
    int idle = dynamic_idle(gi, cfg, &sc);
    if (!cfg->dynamic) {
        o2n_strlcpy(out, "Lowers 3D resolution to hold the FPS limit", outsz);
    } else if (idle == IDLE_FPS) {
        o2n_strlcpy(out, "Needs an FPS limit", outsz);
    } else if (idle) {
        idle_size_note(idle, &sc, true, out, outsz);
    } else {
        o2n_snprintf(out, outsz, "Down to %ux%u to hold %u fps", sc.fw, sc.fh,
                     sc.fps);
    }
}

bool o2n_dynamic_inactive(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    O2nSceneChoice sc;
    return dynamic_idle(gi, cfg, &sc) != IDLE_NONE;
}

uint32_t o2n_floor_choices(const O2nGameInfo *gi)
{
    O2nSize list[O2N_RENDER_SIZE_MAX];
    return o2n_render_sizes(gi, list, O2N_RENDER_SIZE_MAX) - 1;
}

uint32_t o2n_floor_choice(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    uint32_t i = o2n_render_size_index(gi, cfg->floor_w, cfg->floor_h);
    return i ? i - 1 : 0; /* the floor is never the largest size */
}

void o2n_floor_set(const O2nGameInfo *gi, O2nConfig *cfg, uint32_t choice)
{
    O2nSize s = render_size(gi, choice + 1);
    cfg->floor_w = s.w;
    cfg->floor_h = s.h;
    cfg->floor_set = true;
}

bool o2n_floor_inactive(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    O2nSceneChoice sc;
    o2n_scene_choice(gi, cfg, &sc);
    return !sc.dyn;
}

void o2n_floor_note(const O2nGameInfo *gi, const O2nConfig *cfg, char *out, size_t outsz)
{
    O2nSceneChoice sc;
    int idle = dynamic_idle(gi, cfg, &sc);
    if (!cfg->dynamic) {
        o2n_strlcpy(out, "Dynamic resolution is off", outsz);
    } else if (idle == IDLE_FPS) {
        o2n_strlcpy(out, "Dynamic resolution needs an FPS limit", outsz);
    } else if (idle) {
        idle_size_note(idle, &sc, false, out, outsz);
    } else {
        out[0] = 0;
    }
}

bool o2n_dynamic_rows(const O2nGameInfo *gi)
{
    return o2n_graphics_rows(gi) && o2n_floor_choices(gi) > 0 && o2n_scene_dynamic(gi);
}

const char *o2n_fps_note(const O2nGameInfo *gi, const O2nConfig *cfg)
{
    if (!gi || !o2n_dynamic_rows(gi)) {
        return "";
    }
    return cfg->fps_limit ? "Dynamic resolution aims for this" : "Dynamic resolution needs a limit";
}

void o2n_config_prune_options(O2nConfig *cfg, const O2nGameInfo *gi)
{
    uint32_t keep = 0;
    for (uint32_t i = 0; i < cfg->option_count; i++) {
        bool known = false;
        for (uint32_t k = 0; k < gi->option_count; k++) {
            known |= strcmp(cfg->option_name[i], gi->option[k].name) == 0 &&
                     !in_upscale_group(gi, k);
        }
        if (known) {
            if (keep != i) {
                memmove(cfg->option_name[keep], cfg->option_name[i], O2N_OPTION_NAME_MAX);
            }
            cfg->option_on[keep++] = cfg->option_on[i];
        }
    }
    cfg->option_count = keep;
}

/* A game whose frames are shown for whole refreshes each: with a present
   gate, with frame steps alone, or with its own frame rate steps
   (scene_size interval: 60, 30, as the gated games' max2). */
static bool by_refresh(const O2nGameInfo *gi)
{
    return gi && (gi->has_present_gate || gi->has_frame_steps || o2n_scene_interval(gi));
}

/* For such a game: the largest k whose rate is a choice (the gate's most,
   without a gate the most steps, else 2). */
static uint32_t gate_k_top(const O2nGameInfo *gi)
{
    uint32_t k = gi->has_present_gate  ? o2n_pgate_k_max(gi->present_gate_kmax)
                 : gi->has_frame_steps ? o2n_pgate_k_max(gi->frame_steps_kmax)
                                       : 2u;
    while (k > 1 && 60u / k < O2N_FPS_LIMIT_MIN) {
        k--;
    }
    return k;
}

uint32_t o2n_fps_choice_count(const O2nGameInfo *gi)
{
    if (by_refresh(gi)) {
        return gate_k_top(gi) + 1;
    }
    return O2N_FPS_LIMIT_MAX - O2N_FPS_LIMIT_MIN + 2;
}

uint32_t o2n_fps_choice_value(const O2nGameInfo *gi, uint32_t index)
{
    if (!index || index >= o2n_fps_choice_count(gi)) {
        return 0;
    }
    if (by_refresh(gi)) {
        return 60u / (gate_k_top(gi) + 1u - index); /* slowest first */
    }
    return O2N_FPS_LIMIT_MIN + index - 1;
}

uint32_t o2n_fps_choice_index(const O2nGameInfo *gi, uint32_t fps_limit)
{
    if (fps_limit < O2N_FPS_LIMIT_MIN || fps_limit > O2N_FPS_LIMIT_MAX) {
        return 0;
    }
    if (by_refresh(gi)) {
        uint32_t top = gate_k_top(gi);
        uint32_t k = o2n_pgate_k_min(fps_limit, top);
        return top + 1u - k;
    }
    return fps_limit - O2N_FPS_LIMIT_MIN + 1;
}

static const uint32_t k_retry_steps[] = {0, 20, 50, 100, 300, 1000};
#define RETRY_STEPS (sizeof(k_retry_steps) / sizeof(k_retry_steps[0]))

uint32_t o2n_retry_choice_count(void)
{
    return RETRY_STEPS;
}

uint32_t o2n_retry_choice_value(uint32_t index)
{
    return index < RETRY_STEPS ? k_retry_steps[index] : 0;
}

uint32_t o2n_retry_choice_index(uint32_t retry_stop)
{
    uint32_t i = 0;
    while (i + 1 < RETRY_STEPS && k_retry_steps[i] < retry_stop) {
        i++;
    }
    return i;
}

uint32_t o2n_texture_choices(void)
{
    return 1 + O2N_TEXTURE_SIZE_COUNT;
}

uint32_t o2n_texture_choice(const O2nConfig *cfg)
{
    if (!cfg->texture_size) {
        return 0;
    }
    /* The largest listed size not above the setting (the smallest for one
       below them all). */
    for (uint32_t i = 0; i < O2N_TEXTURE_SIZE_COUNT; i++) {
        if (o2n_texture_sizes[i] <= cfg->texture_size) {
            return i + 1;
        }
    }
    return O2N_TEXTURE_SIZE_COUNT;
}

void o2n_texture_set(O2nConfig *cfg, uint32_t choice)
{
    cfg->texture_size = choice && choice <= O2N_TEXTURE_SIZE_COUNT
                            ? o2n_texture_sizes[choice - 1]
                            : 0;
    cfg->texture_size_set = true;
}

void o2n_texture_value(uint32_t choice, char *out, size_t outsz)
{
    if (!choice || choice > O2N_TEXTURE_SIZE_COUNT) {
        o2n_strlcpy(out, "Full", outsz);
    } else {
        o2n_snprintf(out, outsz, "%u", o2n_texture_sizes[choice - 1]);
    }
}

void o2n_texture_note(const O2nConfig *cfg, char *out, size_t outsz)
{
    o2n_strlcpy(out,
                cfg->texture_size ? "Less memory, blurrier textures" : "",
                outsz);
}
