/* wayviz — audio capture via PipeWire. Implements audio.h.
 *
 * A pw_stream on its own pw_thread_loop captures the monitor of the
 * default sink (F32 interleaved), or a user-selected node. The realtime
 * process callback downmixes to mono and pushes into a single-producer
 * single-consumer lock-free ring; audio_read() drains it from the render
 * thread without blocking.
 *
 * Node enumeration (for `wayviz list audio` and for resolving a --source
 * selector) is done out-of-band on a throwaway pw_main_loop: a registry
 * listener binds every Node global, and each node's info callback reads its
 * props. Completion is driven deterministically by two pw_core_sync
 * round-trips (see wvz_core_done) so all bound nodes deliver their info
 * before the loop stops.
 */
#include "audio.h"
#include "wayviz.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#define WVZ_RING_CAP  65536u                 /* power of two */
#define WVZ_RING_MASK (WVZ_RING_CAP - 1u)

/* wayviz's assumed default stream format: requested when connecting and used
 * as the fallback before the negotiated format is known. */
#define WVZ_DEFAULT_RATE     48000u
#define WVZ_DEFAULT_CHANNELS 2u

/* ------------------------------------------------------------------------- *
 * Native audio-node enumeration.
 *
 * Shared by audio_list() (prints a table) and audio_create()'s --source
 * resolver. Runs on a temporary pw_main_loop entirely separate from the
 * capture thread loop and tears everything down before returning.
 * ------------------------------------------------------------------------- */

#define WVZ_MAX_NODES 512u

typedef struct {
    uint32_t global_id;                      /* registry id */
    uint64_t serial;                         /* object.serial, 0 if absent */
    char name[256];
    char desc[256];
    char media_class[64];
} WvzNode;

/* One bound node proxy + its info listener, kept so we can clean up. */
typedef struct WvzNodeProxy {
    struct pw_proxy *proxy;
    struct spa_hook hook;
    uint32_t global_id;
    struct WvzEnum *en;                      /* back-pointer to the enumerator */
} WvzNodeProxy;

typedef struct WvzEnum {
    struct pw_main_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_hook;
    struct spa_hook registry_hook;

    WvzNode *nodes;                          /* growable, len/cap */
    size_t nlen, ncap;

    WvzNodeProxy proxies[WVZ_MAX_NODES];     /* bound node proxies */
    size_t nproxies;

    int sync_round;                          /* how many done events seen */
} WvzEnum;

/* Find an existing node entry by registry id, or NULL. */
static WvzNode *wvz_enum_find(WvzEnum *en, uint32_t global_id) {
    for (size_t i = 0; i < en->nlen; i++)
        if (en->nodes[i].global_id == global_id)
            return &en->nodes[i];
    return NULL;
}

/* Get-or-create a node entry for global_id (dedupe; update in place). */
static WvzNode *wvz_enum_intern(WvzEnum *en, uint32_t global_id) {
    WvzNode *n = wvz_enum_find(en, global_id);
    if (n)
        return n;
    if (en->nlen == en->ncap) {
        en->ncap = en->ncap ? en->ncap * 2 : 16;
        en->nodes = xrealloc(en->nodes, en->ncap * sizeof *en->nodes);
    }
    n = &en->nodes[en->nlen++];
    memset(n, 0, sizeof *n);
    n->global_id = global_id;
    return n;
}

/* Node info callback: copy node props into the dedup'd entry. */
static void wvz_node_info(void *data, const struct pw_node_info *info) {
    WvzNodeProxy *np = data;
    WvzEnum *en = np->en;
    if (!info || !info->props)
        return;

    WvzNode *n = wvz_enum_intern(en, np->global_id);
    n->serial = 0;

    const struct spa_dict *p = info->props;
    const char *mc   = spa_dict_lookup(p, PW_KEY_MEDIA_CLASS);
    const char *name = spa_dict_lookup(p, PW_KEY_NODE_NAME);
    const char *desc = spa_dict_lookup(p, PW_KEY_NODE_DESCRIPTION);
    if (!desc) desc = spa_dict_lookup(p, PW_KEY_NODE_NICK);
    if (!desc) desc = spa_dict_lookup(p, PW_KEY_APP_NAME);
    const char *ser  = spa_dict_lookup(p, PW_KEY_OBJECT_SERIAL);

    wvz_strlcpy(n->media_class, sizeof n->media_class, mc);
    wvz_strlcpy(n->name, sizeof n->name, name);
    wvz_strlcpy(n->desc, sizeof n->desc, desc);
    if (ser)
        n->serial = strtoull(ser, NULL, 10);
}

static const struct pw_node_events wvz_node_events = {
    .version = PW_VERSION_NODE_EVENTS,
    .info = wvz_node_info,
};

/* Registry global callback: bind every Node and listen for its info. */
static void wvz_registry_global(void *data, uint32_t id, uint32_t permissions,
                                const char *type, uint32_t version,
                                const struct spa_dict *props) {
    (void)permissions; (void)version; (void)props;
    WvzEnum *en = data;
    if (!type || strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
        return;
    if (en->nproxies >= WVZ_MAX_NODES)
        return;

    struct pw_proxy *proxy = pw_registry_bind(en->registry, id,
                                              PW_TYPE_INTERFACE_Node,
                                              PW_VERSION_NODE, 0);
    if (!proxy)
        return;

    WvzNodeProxy *np = &en->proxies[en->nproxies++];
    np->proxy = proxy;
    np->global_id = id;
    np->en = en;
    spa_zero(np->hook);
    pw_proxy_add_object_listener(proxy, &np->hook, &wvz_node_events, np);
}

static const struct pw_registry_events wvz_registry_events = {
    .version = PW_VERSION_REGISTRY_EVENTS,
    .global = wvz_registry_global,
};

/* Core done callback: drives two sync round-trips. The first round-trip
 * completes once the registry has reported all current globals (and we have
 * bound their node proxies); we then sync again so the freshly bound proxies'
 * info events are pumped, and quit on the second done. */
static void wvz_core_done(void *data, uint32_t id, int seq) {
    (void)seq;
    WvzEnum *en = data;
    if (id != PW_ID_CORE)
        return;
    en->sync_round++;
    if (en->sync_round == 1)
        pw_core_sync(en->core, PW_ID_CORE, 0);   /* second round-trip */
    else
        pw_main_loop_quit(en->loop);
}

static const struct pw_core_events wvz_core_events = {
    .version = PW_VERSION_CORE_EVENTS,
    .done = wvz_core_done,
};

/* Tear down every temporary object. Safe to call partially constructed. */
static void wvz_enum_cleanup(WvzEnum *en) {
    for (size_t i = 0; i < en->nproxies; i++) {
        spa_hook_remove(&en->proxies[i].hook);
        pw_proxy_destroy(en->proxies[i].proxy);
    }
    en->nproxies = 0;
    if (en->registry) {
        spa_hook_remove(&en->registry_hook);
        pw_proxy_destroy((struct pw_proxy *)en->registry);
        en->registry = NULL;
    }
    if (en->core) {
        spa_hook_remove(&en->core_hook);
        pw_core_disconnect(en->core);
        en->core = NULL;
    }
    if (en->context) {
        pw_context_destroy(en->context);
        en->context = NULL;
    }
    if (en->loop) {
        pw_main_loop_destroy(en->loop);
        en->loop = NULL;
    }
    free(en->nodes);
    en->nodes = NULL;
    en->nlen = en->ncap = 0;
}

/* Ensure pw_init() has been called exactly once (process-wide). */
static void wvz_pw_init_once(void) {
    static bool inited = false;
    if (!inited) {
        pw_init(NULL, NULL);
        inited = true;
    }
}

/* Enumerate all audio nodes into en->nodes (audio media.class only).
 * Returns 0 on success; non-zero with *err set if the daemon is unreachable.
 * On success, the caller owns en and must call wvz_enum_cleanup(en). */
static int wvz_enumerate(WvzEnum *en, char **err) {
    memset(en, 0, sizeof *en);
    wvz_pw_init_once();

    en->loop = pw_main_loop_new(NULL);
    if (!en->loop) {
        wvz_errf(err, "pipewire: failed to create main loop");
        return -1;
    }
    en->context = pw_context_new(pw_main_loop_get_loop(en->loop), NULL, 0);
    if (!en->context) {
        wvz_errf(err, "pipewire: failed to create context");
        wvz_enum_cleanup(en);
        return -1;
    }
    en->core = pw_context_connect(en->context, NULL, 0);
    if (!en->core) {
        wvz_errf(err, "pipewire: cannot connect to the PipeWire daemon "
                      "(is it running?)");
        wvz_enum_cleanup(en);
        return -1;
    }

    spa_zero(en->core_hook);
    pw_core_add_listener(en->core, &en->core_hook, &wvz_core_events, en);

    en->registry = pw_core_get_registry(en->core, PW_VERSION_REGISTRY, 0);
    if (!en->registry) {
        wvz_errf(err, "pipewire: failed to get registry");
        wvz_enum_cleanup(en);
        return -1;
    }
    spa_zero(en->registry_hook);
    pw_registry_add_listener(en->registry, &en->registry_hook,
                             &wvz_registry_events, en);

    /* First round-trip; wvz_core_done issues the second and quits. */
    pw_core_sync(en->core, PW_ID_CORE, 0);
    pw_main_loop_run(en->loop);

    /* Drop non-audio nodes (and nodes that never reported props). */
    size_t kept = 0;
    for (size_t i = 0; i < en->nlen; i++) {
        if (strstr(en->nodes[i].media_class, "Audio") != NULL)
            en->nodes[kept++] = en->nodes[i];
    }
    en->nlen = kept;
    return 0;
}

/* Map a media.class to a short display kind. */
static const char *wvz_kind(const char *media_class) {
    if (!media_class || !media_class[0]) return "?";
    if (strcmp(media_class, "Audio/Sink") == 0)          return "sink";
    if (strcmp(media_class, "Audio/Source") == 0)        return "source";
    if (strcmp(media_class, "Stream/Output/Audio") == 0) return "app-output";
    if (strcmp(media_class, "Stream/Input/Audio") == 0)  return "app-input";
    return media_class;
}

/* True for nodes worth showing in `list audio` (and recommending for
 * --source): real sinks, real sources, and application output streams.
 * Recording streams (Stream/Input/Audio) and internal/plumbing nodes are
 * hidden — you cannot meaningfully capture audio from them. (--source can
 * still target any audio node by id for power users.) */
static bool wvz_is_listable(const char *media_class) {
    return strcmp(media_class, "Audio/Sink") == 0
        || strcmp(media_class, "Audio/Source") == 0
        || strcmp(media_class, "Stream/Output/Audio") == 0;
}

/* Sort rank to group sinks, sources, then app streams. */
static int wvz_kind_rank(const char *media_class) {
    if (strcmp(media_class, "Audio/Sink") == 0)          return 0;
    if (strcmp(media_class, "Audio/Source") == 0)        return 1;
    if (strcmp(media_class, "Stream/Output/Audio") == 0) return 2;
    if (strcmp(media_class, "Stream/Input/Audio") == 0)  return 3;
    return 4;
}

static int wvz_node_cmp(const void *pa, const void *pb) {
    const WvzNode *a = pa, *b = pb;
    int ra = wvz_kind_rank(a->media_class), rb = wvz_kind_rank(b->media_class);
    if (ra != rb) return ra - rb;
    if (a->global_id < b->global_id) return -1;
    if (a->global_id > b->global_id) return 1;
    return 0;
}

/* True if s is non-empty and entirely ASCII digits. */
static bool wvz_all_digits(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return false;
    return true;
}


struct WvzAudio {
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    struct spa_hook stream_hook;             /* stream listener (strict --source path) */

    /* Strict --source follow state (NULL/empty in default mode). See the
     * follow section below. */
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook registry_hook;
    char match_name[256];                    /* node.name/desc substring to follow */
    bool match_sink;                         /* target is a sink -> capture its monitor */
    uint32_t bound_id;                        /* registry id currently linked (0 = none) */
    bool connected;                           /* stream currently linked to a target */

    /* SPSC ring: producer = RT process callback, consumer = render thread.
     * head/tail are free-running uint32 counters (capacity < 2^32). */
    float ring[WVZ_RING_CAP];
    _Atomic uint32_t head;                   /* written by producer */
    _Atomic uint32_t tail;                   /* written by consumer */

    _Atomic uint32_t channels;               /* negotiated; WVZ_DEFAULT_CHANNELS until known */
    _Atomic uint32_t rate;                   /* negotiated; WVZ_DEFAULT_RATE until known */
};

static void wvz_audio_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    WvzAudio *a = userdata;
    if (!param || id != SPA_PARAM_Format)
        return;

    uint32_t media_type, media_subtype;
    if (spa_format_parse(param, &media_type, &media_subtype) < 0)
        return;
    if (media_type != SPA_MEDIA_TYPE_audio || media_subtype != SPA_MEDIA_SUBTYPE_raw)
        return;

    struct spa_audio_info_raw info;
    spa_zero(info);
    if (spa_format_audio_raw_parse(param, &info) < 0)
        return;

    if (info.channels > 0)
        atomic_store_explicit(&a->channels, info.channels, memory_order_relaxed);
    if (info.rate > 0)
        atomic_store_explicit(&a->rate, info.rate, memory_order_relaxed);
}

/* Realtime thread: no locks, no allocation. */
static void wvz_audio_process(void *userdata) {
    WvzAudio *a = userdata;
    struct pw_buffer *b = pw_stream_dequeue_buffer(a->stream);
    if (!b)
        return;

    struct spa_data *sd = &b->buffer->datas[0];
    if (sd->data && sd->chunk) {
        uint32_t ch = atomic_load_explicit(&a->channels, memory_order_relaxed);
        if (ch == 0)
            ch = WVZ_DEFAULT_CHANNELS;

        /* clamp against a malformed chunk before indexing */
        uint32_t offset = sd->chunk->offset;
        if (offset > sd->maxsize)
            offset = sd->maxsize;
        uint32_t size = sd->chunk->size;
        if (size > sd->maxsize - offset)
            size = sd->maxsize - offset;

        const float *s = (const float *)((const uint8_t *)sd->data + offset);
        uint32_t frames = size / ((uint32_t)sizeof(float) * ch);

        uint32_t head = atomic_load_explicit(&a->head, memory_order_relaxed);
        uint32_t tail = atomic_load_explicit(&a->tail, memory_order_acquire);
        uint32_t space = WVZ_RING_CAP - (head - tail);
        if (frames > space)
            frames = space;                  /* drop on overflow */

        const float inv = 1.0f / (float)ch;
        for (uint32_t i = 0; i < frames; i++) {
            float acc = 0.0f;
            for (uint32_t c = 0; c < ch; c++)
                acc += s[(size_t)i * ch + c];
            a->ring[(head + i) & WVZ_RING_MASK] = acc * inv;
        }
        atomic_store_explicit(&a->head, head + frames, memory_order_release);
    }

    pw_stream_queue_buffer(a->stream, b);
}

/* Log capture-stream state transitions so a re-bind is visible: when the
 * target app stops you'll see the stream leave "streaming", and when it
 * resumes you'll see "streaming" return on its own (no restart needed). */
static void wvz_audio_state_changed(void *userdata, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error) {
    (void)userdata; (void)old;
    if (state == PW_STREAM_STATE_ERROR)
        fprintf(stderr, "wayviz: audio stream error: %s\n", error ? error : "?");
    else
        fprintf(stderr, "wayviz: audio stream %s\n",
                pw_stream_state_as_string(state));
}

static const struct pw_stream_events wvz_audio_stream_events = {
    .version = PW_VERSION_STREAM_EVENTS,
    .state_changed = wvz_audio_state_changed,
    .param_changed = wvz_audio_param_changed,
    .process = wvz_audio_process,
};

/* ------------------------------------------------------------------------- *
 * Strict --source following. The session manager's autoconnect links a capture
 * stream to the DEFAULT source (your mic) whenever the requested target is not
 * present, and treats multiple identically-named streams as one. So in --source
 * mode wayviz drives the linking itself via a registry watcher: it links ONLY to
 * a node whose name/description matches the selector, waits while that node is
 * absent (capturing nothing — never the mic), and re-links when it (re)appears.
 * ------------------------------------------------------------------------- */

/* Connect the stream as an input requesting wayviz's default format
 * (F32 / WVZ_DEFAULT_CHANNELS / WVZ_DEFAULT_RATE). target_id is PW_ID_ANY for
 * autoconnect or a specific node id. Returns pw_stream_connect's result (0 ok). */
static int wvz_stream_connect_f32(struct pw_stream *s, uint32_t target_id) {
    uint8_t buf[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_audio_info_raw want = SPA_AUDIO_INFO_RAW_INIT(
        .format = SPA_AUDIO_FORMAT_F32,
        .channels = WVZ_DEFAULT_CHANNELS,
        .rate = WVZ_DEFAULT_RATE);
    const struct spa_pod *params[1] = {
        spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &want),
    };
    return pw_stream_connect(s, PW_DIRECTION_INPUT, target_id,
                             PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                             PW_STREAM_FLAG_RT_PROCESS, params, 1);
}

/* (Re)connect the capture stream to a specific node, called from the registry
 * watcher on the loop thread. target_serial_or_name pins via PW_KEY_TARGET_OBJECT
 * so re-evaluations keep re-linking to THIS node, not the default source. */
static void wvz_audio_connect_to(WvzAudio *a, uint32_t node_id,
                                 const char *target_serial_or_name) {
    if (target_serial_or_name && target_serial_or_name[0]) {
        struct spa_dict_item it =
            SPA_DICT_ITEM_INIT(PW_KEY_TARGET_OBJECT, target_serial_or_name);
        struct spa_dict d = SPA_DICT_INIT(&it, 1);
        pw_stream_update_properties(a->stream, &d);
    }
    if (wvz_stream_connect_f32(a->stream, node_id) == 0) {
        a->bound_id = node_id;
        a->connected = true;
    }
}

/* Registry watcher: link only to a node matching the --source selector. */
static void wvz_audio_reg_global(void *data, uint32_t id, uint32_t permissions,
                                 const char *type, uint32_t version,
                                 const struct spa_dict *props) {
    (void)permissions; (void)version;
    WvzAudio *a = data;
    if (a->connected || !type || !props) return;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
    const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (!mc || !strstr(mc, "Audio")) return;        /* audio nodes only */
    if (strstr(mc, "Stream/Input")) return;         /* never a recording stream */
    const char *nm = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *ds = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
    if (!((nm && wvz_icontains(nm, a->match_name)) ||
          (ds && wvz_icontains(ds, a->match_name))))
        return;
    /* pin to this exact node via its serial (fallback: node.name) */
    const char *ser = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
    wvz_audio_connect_to(a, id, (ser && ser[0]) ? ser : nm);
    fprintf(stderr, "wayviz: bound audio source \"%s\" (node %u)\n",
            nm ? nm : (ds ? ds : "?"), id);
}

static void wvz_audio_reg_remove(void *data, uint32_t id) {
    WvzAudio *a = data;
    if (a->connected && id == a->bound_id) {
        pw_stream_disconnect(a->stream);    /* stop capturing; never fall back */
        a->connected = false;
        a->bound_id = 0;
        fprintf(stderr, "wayviz: audio source went away; waiting for it to return\n");
    }
}

static const struct pw_registry_events wvz_audio_registry_events = {
    .version = PW_VERSION_REGISTRY_EVENTS,
    .global = wvz_audio_reg_global,
    .global_remove = wvz_audio_reg_remove,
};

/* Find a node by number: registry global id first, then object.serial. */
static const WvzNode *find_by_number(const WvzEnum *en, uint64_t want) {
    for (size_t i = 0; i < en->nlen; i++)
        if ((uint64_t)en->nodes[i].global_id == want)
            return &en->nodes[i];
    for (size_t i = 0; i < en->nlen; i++)
        if (en->nodes[i].serial == want)
            return &en->nodes[i];
    return NULL;
}

/* Find a node by case-insensitive substring: node.name first, then
 * description. *ambiguous is set when more than one node matches in whichever
 * field produced the match. Returns the first match (or NULL). */
static const WvzNode *find_by_substr(const WvzEnum *en, const char *sel,
                                     bool *ambiguous) {
    *ambiguous = false;
    const WvzNode *match = NULL;
    for (size_t i = 0; i < en->nlen; i++)            /* name substring */
        if (wvz_icontains(en->nodes[i].name, sel)) {
            if (match) *ambiguous = true;
            else match = &en->nodes[i];
        }
    if (!match)
        for (size_t i = 0; i < en->nlen; i++)        /* then description */
            if (wvz_icontains(en->nodes[i].desc, sel)) {
                if (match) *ambiguous = true;
                else match = &en->nodes[i];
            }
    return match;
}

/* Resolve a --source selector to a node. Returns 0 and fills *out on success;
 * non-zero with *err set on failure. Selector is a number (global id or serial)
 * or a substring (name then description); an unmatched substring becomes a
 * pending follow target. */
static int wvz_resolve_source(const char *source, WvzNode *out, char **err) {
    WvzEnum en;
    if (wvz_enumerate(&en, err) != 0)
        return -1;

    const WvzNode *match = NULL;
    bool ambiguous = false;

    if (wvz_all_digits(source)) {
        match = find_by_number(&en, strtoull(source, NULL, 10));
        if (!match) {
            /* An id/serial is a "right now" reference and cannot be followed
             * across a restart — steer the user to a name. */
            wvz_errf(err, "no audio node has id %s right now; select it by name "
                     "instead (e.g. its `name` column) so wayviz can re-bind it "
                     "across restarts — see: wayviz list audio", source);
            wvz_enum_cleanup(&en);
            return -1;
        }
    } else {
        match = find_by_substr(&en, source, &ambiguous);
        if (!match) {
            /* Not playing right now: take the selector to BE a node.name and
             * follow it — wayviz binds when a node with that name appears (e.g.
             * a browser tab that starts playing). global_id 0 marks "pending". */
            memset(out, 0, sizeof *out);
            wvz_strlcpy(out->name, sizeof out->name, source);
            wvz_enum_cleanup(&en);
            return 0;
        }
    }

    if (ambiguous)
        fprintf(stderr, "wayviz: \"%s\" is ambiguous; using node %u (%s)\n",
                source, match->global_id,
                match->name[0] ? match->name : "?");

    *out = *match;
    wvz_enum_cleanup(&en);
    return 0;
}

WvzAudio *audio_create(const char *source, char **err) {
    wvz_pw_init_once();

    /* Resolve a specific node up front (separate temporary loop). */
    WvzNode target;
    bool have_target = false;
    if (source) {
        if (wvz_resolve_source(source, &target, err) != 0)
            return NULL;
        have_target = true;
    }

    WvzAudio *a = xmalloc(sizeof *a);
    atomic_init(&a->head, 0u);
    atomic_init(&a->tail, 0u);
    atomic_init(&a->channels, WVZ_DEFAULT_CHANNELS);
    atomic_init(&a->rate, WVZ_DEFAULT_RATE);

    a->loop = pw_thread_loop_new("wayviz-audio", NULL);
    if (!a->loop) {
        wvz_errf(err, "pipewire: failed to create thread loop");
        free(a);
        return NULL;
    }

    /* Unique node name per process so multiple wayviz instances are DISTINCT
     * graph nodes — the session manager otherwise merges identically-named
     * capture streams and only one of them links. */
    char nodename[64];
    snprintf(nodename, sizeof nodename, "wayviz-%d", (int)getpid());

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_NODE_NAME, nodename,
        NULL);

    if (have_target) {
        /* Follow mode: the watcher (below) links the stream; do not autoconnect
         * here. Remember what to follow (resolved node.name, or the raw selector
         * if absent) and whether it is a sink (capture its monitor). */
        wvz_strlcpy(a->match_name, sizeof a->match_name,
                     target.name[0] ? target.name : (source ? source : ""));
        a->match_sink = (strstr(target.media_class, "Sink") != NULL);
        if (a->match_sink)
            pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        pw_properties_set(props, "node.dont-reconnect", "true");

        a->context = pw_context_new(pw_thread_loop_get_loop(a->loop), NULL, 0);
        if (a->context)
            a->core = pw_context_connect(a->context, NULL, 0);
        if (!a->core) {
            wvz_errf(err, "pipewire: cannot connect to the PipeWire daemon "
                          "(is it running?)");
            pw_properties_free(props);
            if (a->context) pw_context_destroy(a->context);
            pw_thread_loop_destroy(a->loop);
            free(a);
            return NULL;
        }
        a->stream = pw_stream_new(a->core, nodename, props);   /* takes props */
        if (!a->stream) {
            wvz_errf(err, "pipewire: failed to create capture stream");
            pw_core_disconnect(a->core);
            pw_context_destroy(a->context);
            pw_thread_loop_destroy(a->loop);
            free(a);
            return NULL;
        }
        pw_stream_add_listener(a->stream, &a->stream_hook, &wvz_audio_stream_events, a);
        a->registry = pw_core_get_registry(a->core, PW_VERSION_REGISTRY, 0);
        if (a->registry) {
            spa_zero(a->registry_hook);
            pw_registry_add_listener(a->registry, &a->registry_hook,
                                     &wvz_audio_registry_events, a);
        }
        fprintf(stderr, "wayviz: following audio source matching \"%s\"%s; "
                "binds only that node (never the default mic), waits if absent\n",
                a->match_name, a->match_sink ? " (sink monitor)" : "");
        /* the registry replays current globals on loop start -> the watcher binds
         * the target now if present, otherwise waits for it to appear. */
    } else {
        /* DEFAULT: the default sink's monitor, linked by the session manager. */
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        a->stream = pw_stream_new_simple(pw_thread_loop_get_loop(a->loop),
                                         nodename, props, &wvz_audio_stream_events, a);
        if (!a->stream) {
            wvz_errf(err, "pipewire: failed to create capture stream "
                          "(is the PipeWire daemon running?)");
            pw_thread_loop_destroy(a->loop);
            free(a);
            return NULL;
        }
        int res = wvz_stream_connect_f32(a->stream, PW_ID_ANY);
        if (res < 0) {
            wvz_errf(err, "pipewire: failed to connect capture stream: %s",
                     spa_strerror(res));
            pw_stream_destroy(a->stream);
            pw_thread_loop_destroy(a->loop);
            free(a);
            return NULL;
        }
    }

    if (pw_thread_loop_start(a->loop) != 0) {
        wvz_errf(err, "pipewire: failed to start audio thread loop");
        pw_stream_destroy(a->stream);
        if (a->registry) pw_proxy_destroy((struct pw_proxy *)a->registry);
        if (a->core) pw_core_disconnect(a->core);
        if (a->context) pw_context_destroy(a->context);
        pw_thread_loop_destroy(a->loop);
        free(a);
        return NULL;
    }

    return a;
}

int audio_list(char **err) {
    WvzEnum en;
    if (wvz_enumerate(&en, err) != 0)
        return -1;

    if (en.nlen > 1)
        qsort(en.nodes, en.nlen, sizeof *en.nodes, wvz_node_cmp);

    printf("AUDIO NODES — capture with: wayviz --source <id|name>   "
           "(default: the default sink's monitor)\n");
    printf("  %-5s %-11s %-34s %s\n", "id", "kind", "description", "name");
    /* The long technical node.name goes last so it never breaks the columns;
     * the human description is width-capped. Only capturable kinds are shown. */
    size_t shown = 0;
    for (size_t i = 0; i < en.nlen; i++) {
        const WvzNode *n = &en.nodes[i];
        if (!wvz_is_listable(n->media_class))
            continue;
        printf("  %-5u %-11s %-34.34s %s\n",
               n->global_id,
               wvz_kind(n->media_class),
               n->desc[0] ? n->desc : "",
               n->name[0] ? n->name : "?");
        shown++;
    }
    if (shown == 0)
        printf("  (no capturable audio nodes found)\n");

    wvz_enum_cleanup(&en);
    return 0;
}

void audio_destroy(WvzAudio *a) {
    if (!a)
        return;
    if (a->loop)
        pw_thread_loop_stop(a->loop);       /* no more callbacks during teardown */
    if (a->stream)
        pw_stream_destroy(a->stream);
    if (a->registry) {
        spa_hook_remove(&a->registry_hook);
        pw_proxy_destroy((struct pw_proxy *)a->registry);
    }
    if (a->core)
        pw_core_disconnect(a->core);
    if (a->context)
        pw_context_destroy(a->context);
    if (a->loop)
        pw_thread_loop_destroy(a->loop);
    free(a);
}

size_t audio_read(WvzAudio *a, float *mono, size_t max_samples) {
    if (!a || !mono || max_samples == 0)
        return 0;

    uint32_t want = max_samples > WVZ_RING_CAP ? WVZ_RING_CAP : (uint32_t)max_samples;
    uint32_t head = atomic_load_explicit(&a->head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&a->tail, memory_order_relaxed);
    uint32_t avail = head - tail;
    uint32_t n = avail < want ? avail : want;

    for (uint32_t i = 0; i < n; i++)
        mono[i] = a->ring[(tail + i) & WVZ_RING_MASK];

    atomic_store_explicit(&a->tail, tail + n, memory_order_release);
    return n;
}

/* Relaxed load of the negotiated rate. The cast works around C11's
 * atomic_load_explicit not being const-correct until C17. */
static uint32_t load_rate(const WvzAudio *a) {
    return atomic_load_explicit((_Atomic uint32_t *)(uintptr_t)&a->rate,
                                memory_order_relaxed);
}

float audio_samplerate(const WvzAudio *a) {
    if (!a)
        return (float)WVZ_DEFAULT_RATE;
    uint32_t r = load_rate(a);
    return r > 0 ? (float)r : (float)WVZ_DEFAULT_RATE;
}
