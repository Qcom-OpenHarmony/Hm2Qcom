// Clean minimal Android libaudioroute.so implementation for OPD2404 Bionic AudioReach.
// Implements audio_route_init / audio_route_apply_and_update_path /
// audio_route_reset_and_update_path / audio_route_free (plus standard helpers)
// backed by stock Bionic libexpat.so + libtinyalsa.so.
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal expat declarations (ABI matches stock Bionic libexpat.so)
typedef void *XML_Parser;
typedef void (*XML_StartElementHandler)(void *userData, const char *name, const char **atts);
typedef void (*XML_EndElementHandler)(void *userData, const char *name);
extern XML_Parser XML_ParserCreate(const char *encoding);
extern void XML_SetUserData(XML_Parser p, void *userData);
extern void XML_SetElementHandler(XML_Parser p, XML_StartElementHandler start, XML_EndElementHandler end);
extern int XML_Parse(XML_Parser p, const char *s, int len, int isFinal);
extern void XML_ParserFree(XML_Parser p);

// Minimal tinyalsa mixer declarations (ABI matches stock Bionic libtinyalsa.so)
struct mixer;
struct mixer_ctl;
enum mixer_ctl_type {
    MIXER_CTL_TYPE_BOOL = 0,
    MIXER_CTL_TYPE_INT = 1,
    MIXER_CTL_TYPE_ENUM = 2,
    MIXER_CTL_TYPE_BYTE = 3,
    MIXER_CTL_TYPE_IEC958 = 4,
    MIXER_CTL_TYPE_INT64 = 5,
    MIXER_CTL_TYPE_UNKNOWN = 6,
};
extern struct mixer *mixer_open(unsigned int card);
extern void mixer_close(struct mixer *mixer);
extern struct mixer_ctl *mixer_get_ctl_by_name(struct mixer *mixer, const char *name);
extern enum mixer_ctl_type mixer_ctl_get_type(const struct mixer_ctl *ctl);
extern unsigned int mixer_ctl_get_num_values(const struct mixer_ctl *ctl);
extern int mixer_ctl_set_value(struct mixer_ctl *ctl, unsigned int id, int value);
extern int mixer_ctl_set_enum_by_string(struct mixer_ctl *ctl, const char *string);
extern int mixer_ctl_set_array(struct mixer_ctl *ctl, const void *array, size_t count);

struct ctl_op {
    char *name;
    char *value;
    int id; // -1 = all indices
};

struct path_step {
    int is_subpath;
    char *subpath_name;
    struct ctl_op ctl;
};

struct mixer_path {
    char *name;
    struct path_step *steps;
    size_t n_steps;
    size_t cap_steps;
};

struct audio_route {
    struct mixer *mixer;
    struct ctl_op *defaults;
    size_t n_defaults;
    size_t cap_defaults;
    struct mixer_path *paths;
    size_t n_paths;
    size_t cap_paths;
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static const char *find_attr(const char **atts, const char *key) {
    if (!atts) return NULL;
    for (size_t i = 0; atts[i] && atts[i + 1]; i += 2) {
        if (strcmp(atts[i], key) == 0) return atts[i + 1];
    }
    return NULL;
}

static struct mixer_path *find_path(struct audio_route *ar, const char *name) {
    if (!ar || !name) return NULL;
    for (size_t i = 0; i < ar->n_paths; ++i) {
        if (ar->paths[i].name && strcmp(ar->paths[i].name, name) == 0) {
            return &ar->paths[i];
        }
    }
    return NULL;
}

static const struct ctl_op *find_default(const struct audio_route *ar, const char *name) {
    if (!ar || !name) return NULL;
    for (size_t i = 0; i < ar->n_defaults; ++i) {
        if (ar->defaults[i].name && strcmp(ar->defaults[i].name, name) == 0) {
            return &ar->defaults[i];
        }
    }
    return NULL;
}

static void apply_ctl_op(struct mixer *m, const struct ctl_op *op) {
    if (!m || !op || !op->name || !op->value) return;
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(m, op->name);
    if (!ctl) return;
    enum mixer_ctl_type t = mixer_ctl_get_type(ctl);
    if (t == MIXER_CTL_TYPE_ENUM) {
        (void)mixer_ctl_set_enum_by_string(ctl, op->value);
        return;
    }
    if (t == MIXER_CTL_TYPE_BYTE) {
        unsigned int nv = mixer_ctl_get_num_values(ctl);
        if (nv == 0 || nv > 512) return;
        uint8_t buf[512];
        memset(buf, 0, nv);
        const char *p = op->value;
        unsigned int k = 0;
        while (*p && k < nv) {
            while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
            if (!*p) break;
            char *end = NULL;
            long v = strtol(p, &end, 0);
            if (end == p) break;
            buf[k++] = (uint8_t)(v & 0xff);
            p = end;
        }
        if (k == 1 && nv > 1) memset(buf, buf[0], nv);
        (void)mixer_ctl_set_array(ctl, buf, nv);
        return;
    }
    int iv = (int)strtol(op->value, NULL, 0);
    if (op->id >= 0) {
        (void)mixer_ctl_set_value(ctl, (unsigned int)op->id, iv);
    } else {
        unsigned int nv = mixer_ctl_get_num_values(ctl);
        for (unsigned int i = 0; i < nv; ++i) {
            (void)mixer_ctl_set_value(ctl, i, iv);
        }
    }
}

static void reset_ctl_op(const struct audio_route *ar, const struct ctl_op *op) {
    if (!ar || !ar->mixer || !op || !op->name) return;
    const struct ctl_op *def = find_default(ar, op->name);
    if (def) {
        apply_ctl_op(ar->mixer, def);
        return;
    }
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(ar->mixer, op->name);
    if (!ctl) return;
    enum mixer_ctl_type t = mixer_ctl_get_type(ctl);
    if (t == MIXER_CTL_TYPE_ENUM) {
        // Common reset enum names (aw882xx uses "Disable", QCOM uses "ZERO"/"OFF")
        if (mixer_ctl_set_enum_by_string(ctl, "Disable") != 0 &&
            mixer_ctl_set_enum_by_string(ctl, "ZERO") != 0 &&
            mixer_ctl_set_enum_by_string(ctl, "OFF") != 0) {
            (void)mixer_ctl_set_value(ctl, 0, 0);
        }
        return;
    }
    unsigned int nv = mixer_ctl_get_num_values(ctl);
    if (t == MIXER_CTL_TYPE_BOOL || t == MIXER_CTL_TYPE_INT) {
        for (unsigned int i = 0; i < nv; ++i) {
            (void)mixer_ctl_set_value(ctl, i, 0);
        }
    }
}

struct parse_state {
    struct audio_route *ar;
    struct mixer_path *cur_path;
    int depth;
};

static void add_default(struct audio_route *ar, const char *name, const char *val, int id) {
    if (ar->n_defaults == ar->cap_defaults) {
        size_t nc = ar->cap_defaults ? ar->cap_defaults * 2 : 128;
        struct ctl_op *p = (struct ctl_op *)realloc(ar->defaults, nc * sizeof(*p));
        if (!p) return;
        ar->defaults = p;
        ar->cap_defaults = nc;
    }
    ar->defaults[ar->n_defaults++] = (struct ctl_op){xstrdup(name), xstrdup(val), id};
}

static void add_step(struct mixer_path *mp, struct path_step st) {
    if (mp->n_steps == mp->cap_steps) {
        size_t nc = mp->cap_steps ? mp->cap_steps * 2 : 8;
        struct path_step *p = (struct path_step *)realloc(mp->steps, nc * sizeof(*p));
        if (!p) return;
        mp->steps = p;
        mp->cap_steps = nc;
    }
    mp->steps[mp->n_steps++] = st;
}

static void on_start(void *ud, const char *el, const char **atts) {
    struct parse_state *ps = (struct parse_state *)ud;
    ps->depth++;
    if (strcmp(el, "path") == 0) {
        const char *name = find_attr(atts, "name");
        if (!name) return;
        if (!ps->cur_path && ps->depth == 2) {
            struct audio_route *ar = ps->ar;
            if (ar->n_paths == ar->cap_paths) {
                size_t nc = ar->cap_paths ? ar->cap_paths * 2 : 64;
                struct mixer_path *p = (struct mixer_path *)realloc(ar->paths, nc * sizeof(*p));
                if (!p) return;
                ar->paths = p;
                ar->cap_paths = nc;
            }
            struct mixer_path *mp = &ar->paths[ar->n_paths++];
            memset(mp, 0, sizeof(*mp));
            mp->name = xstrdup(name);
            ps->cur_path = mp;
        } else if (ps->cur_path) {
            struct path_step st;
            memset(&st, 0, sizeof(st));
            st.is_subpath = 1;
            st.subpath_name = xstrdup(name);
            add_step(ps->cur_path, st);
        }
    } else if (strcmp(el, "ctl") == 0) {
        const char *name = find_attr(atts, "name");
        const char *val = find_attr(atts, "value");
        const char *id_s = find_attr(atts, "id");
        if (!name || !val) return;
        int id = id_s ? atoi(id_s) : -1;
        if (ps->cur_path) {
            struct path_step st;
            memset(&st, 0, sizeof(st));
            st.is_subpath = 0;
            st.ctl = (struct ctl_op){xstrdup(name), xstrdup(val), id};
            add_step(ps->cur_path, st);
        } else if (ps->depth == 2) {
            add_default(ps->ar, name, val, id);
        }
    }
}

static void on_end(void *ud, const char *el) {
    struct parse_state *ps = (struct parse_state *)ud;
    if (strcmp(el, "path") == 0 && ps->depth == 2) {
        ps->cur_path = NULL;
    }
    ps->depth--;
}

static void apply_path_rec(struct audio_route *ar, const char *name, int depth) {
    if (depth > 16) return;
    struct mixer_path *mp = find_path(ar, name);
    if (!mp) return;
    for (size_t i = 0; i < mp->n_steps; ++i) {
        const struct path_step *st = &mp->steps[i];
        if (st->is_subpath) {
            apply_path_rec(ar, st->subpath_name, depth + 1);
        } else {
            apply_ctl_op(ar->mixer, &st->ctl);
        }
    }
}

static void reset_path_rec(struct audio_route *ar, const char *name, int depth) {
    if (depth > 16) return;
    struct mixer_path *mp = find_path(ar, name);
    if (!mp) return;
    for (size_t i = mp->n_steps; i > 0; --i) {
        const struct path_step *st = &mp->steps[i - 1];
        if (st->is_subpath) {
            reset_path_rec(ar, st->subpath_name, depth + 1);
        } else {
            reset_ctl_op(ar, &st->ctl);
        }
    }
}

__attribute__((visibility("default")))
struct audio_route *audio_route_init(unsigned int card, const char *xml_path) {
    struct mixer *m = mixer_open(card);
    if (!m) return NULL;
    struct audio_route *ar = (struct audio_route *)calloc(1, sizeof(*ar));
    if (!ar) {
        mixer_close(m);
        return NULL;
    }
    ar->mixer = m;
    if (xml_path) {
        FILE *f = fopen(xml_path, "rb");
        if (f) {
            XML_Parser p = XML_ParserCreate(NULL);
            if (p) {
                struct parse_state ps = {ar, NULL, 0};
                XML_SetUserData(p, &ps);
                XML_SetElementHandler(p, on_start, on_end);
                char buf[4096];
                for (;;) {
                    size_t n = fread(buf, 1, sizeof(buf), f);
                    int done = (n < sizeof(buf));
                    if (!XML_Parse(p, buf, (int)n, done)) break;
                    if (done) break;
                }
                XML_ParserFree(p);
            }
            fclose(f);
        }
    }
    return ar;
}

__attribute__((visibility("default")))
int audio_route_apply_path(struct audio_route *ar, const char *name) {
    if (!ar || !name) return -1;
    apply_path_rec(ar, name, 0);
    return 0;
}

__attribute__((visibility("default")))
int audio_route_reset_path(struct audio_route *ar, const char *name) {
    if (!ar || !name) return -1;
    reset_path_rec(ar, name, 0);
    return 0;
}

__attribute__((visibility("default")))
int audio_route_update_mixer(struct audio_route *ar) {
    return ar ? 0 : -1;
}

__attribute__((visibility("default")))
void audio_route_reset(struct audio_route *ar) {
    if (!ar) return;
    for (size_t i = 0; i < ar->n_defaults; ++i) {
        apply_ctl_op(ar->mixer, &ar->defaults[i]);
    }
}

__attribute__((visibility("default")))
int audio_route_apply_and_update_path(struct audio_route *ar, const char *name) {
    return audio_route_apply_path(ar, name);
}

__attribute__((visibility("default")))
int audio_route_reset_and_update_path(struct audio_route *ar, const char *name) {
    return audio_route_reset_path(ar, name);
}

__attribute__((visibility("default")))
void audio_route_free(struct audio_route *ar) {
    if (!ar) return;
    for (size_t i = 0; i < ar->n_defaults; ++i) {
        free(ar->defaults[i].name);
        free(ar->defaults[i].value);
    }
    free(ar->defaults);
    for (size_t i = 0; i < ar->n_paths; ++i) {
        free(ar->paths[i].name);
        for (size_t j = 0; j < ar->paths[i].n_steps; ++j) {
            free(ar->paths[i].steps[j].subpath_name);
            free(ar->paths[i].steps[j].ctl.name);
            free(ar->paths[i].steps[j].ctl.value);
        }
        free(ar->paths[i].steps);
    }
    free(ar->paths);
    if (ar->mixer) mixer_close(ar->mixer);
    free(ar);
}
