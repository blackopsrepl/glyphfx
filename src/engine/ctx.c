#include "engine/ctx.h"

#if defined(_WIN32)
#include "utils/win32.h"
#endif

#include <stdbool.h>
#include <math.h>
#include <limits.h>

#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define GLYPHFX_MOTION_AVX2 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine/canvas.h"
#include "engine/motion.h"
#include "engine/render_log.h"
#include "utils/pycompat.h"
#include "utils/strhash.h"
#include "utils/strtab.h"

int engine_ctx_init(EngineCtx *ctx, const char *input_data, const TerminalConfig *config, Rng rng, Clock clock,
                    PreprocessError *err) {
    memset(ctx, 0, sizeof(*ctx));
    if (terminal_new(&ctx->terminal, input_data, config, err) != 0) {
        return -1;
    }
    ctx->rng = rng;
    ctx->clock = clock;
    ac_init(&ctx->active_characters);
    doze_init(&ctx->doze, ctx);
    ctx->preexisting_colors_present = false;
    for (size_t i = 0; i < ctx->terminal.input_characters_len; i++) {
        EffectCharacter *ch = &ctx->terminal.arena.items[ctx->terminal.input_characters[i]];
        if (ch->animation.has_input_fg || ch->animation.has_input_bg) {
            ctx->preexisting_colors_present = true;
            break;
        }
    }
    return 0;
}

void engine_ctx_free(EngineCtx *ctx) {
    // Drop the dozes first: nothing may settle them into the freed arena.
    doze_free(&ctx->doze);
    motion_batch_free(ctx);
    terminal_free(&ctx->terminal);
    ac_free(&ctx->active_characters);
    memset(ctx, 0, sizeof(*ctx));
}

static bool observes_event(const EngineCtx *ctx, CharId id, Event event) {
    return event_handler_subscribes(&ctx->terminal.arena.items[id].event_handler, event);
}

static CallerKey scene_caller(const Scene *scene) {
    CallerKey key;
    memset(&key, 0, sizeof(key));
    key.kind = CALLER_SCENE;
    key.id = scene->cold->scene_id;
    key.id_handle = strtab_interned_handle(scene->cold->scene_id);
    return key;
}

static CallerKey path_caller(const char *id) {
    CallerKey key;
    memset(&key, 0, sizeof(key));
    key.kind = CALLER_PATH;
    key.id = id;
    key.id_handle = strtab_handle(id);
    return key;
}

void engine_caller_from_waypoint(const Waypoint *wp, CallerKey *out) {
    memset(out, 0, sizeof(*out));
    out->kind = CALLER_WAYPOINT;
    out->waypoint.coord = wp->coord;
    // The waypoint's name is already interned, so its handle is a lookup by
    // pointer, not a copy; matching then compares the handle and the controls.
    out->waypoint.waypoint_id = (char *)wp->waypoint_id;
    out->waypoint.waypoint_handle = wp->waypoint_id ? strtab_handle(wp->waypoint_id) : 0;
    if (wp->bezier_len) {
        out->waypoint.bezier = malloc(wp->bezier_len * sizeof(Coord));
        memcpy(out->waypoint.bezier, wp->bezier, wp->bezier_len * sizeof(Coord));
    }
    out->waypoint.bezier_len = wp->bezier_len;
}

// --- events ---------------------------------------------------------------

static void activate_path_at(EngineCtx *ctx, Effect *effect, CharId id, long slot);
static void activate_scene_at(EngineCtx *ctx, Effect *effect, CharId id, long scene_slot);

int engine_register_event(EngineCtx *ctx, CharId id, Event event, const CallerKey *caller, const EventAction *action) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    if (caller->kind == CALLER_PATH && !om_contains(&ch->motion.paths, caller->id)) {
        return -1;
    }
    if (caller->kind == CALLER_SCENE && !om_contains(&ch->animation.scenes, caller->id)) {
        return -1;
    }
    if ((action->kind == ACTION_ACTIVATE_PATH || action->kind == ACTION_DEACTIVATE_PATH) && action->has_id &&
        !om_contains(&ch->motion.paths, action->id)) {
        return -1;
    }
    if ((action->kind == ACTION_ACTIVATE_SCENE || action->kind == ACTION_DEACTIVATE_SCENE) && action->has_id &&
        !om_contains(&ch->animation.scenes, action->id)) {
        return -1;
    }
    return event_handler_push(&ch->event_handler, event, caller, action);
}

int engine_chain_paths(EngineCtx *ctx, CharId id, const char *const *paths, size_t n_paths, bool loop) {
    if (n_paths < 2) {
        return 0;
    }
    for (size_t i = 1; i < n_paths; i++) {
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.id = paths[i];
        CallerKey caller = path_caller(paths[i - 1]);
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            return -1;
        }
    }
    if (loop) {
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.id = paths[0];
        CallerKey caller = path_caller(paths[n_paths - 1]);
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            return -1;
        }
    }
    return 0;
}

void engine_handle_event(EngineCtx *ctx, Effect *effect, CharId id, Event event, const CallerKey *caller) {
    // The matching entry index is stable for the whole dispatch: actions only
    // ever append (to this entry or a new one at the end), so resolve it once
    // instead of re-hashing the caller once per action.
    EventHandler *first = &ctx->terminal.arena.items[id].event_handler;
    long entry = event_handler_actions_index(first, event, caller);
    if (entry < 0) {
        return;
    }
    for (size_t action_index = 0;; action_index++) {
        EventHandler *handler = &ctx->terminal.arena.items[id].event_handler;
        if ((size_t)entry >= handler->len) {
            return;
        }
        size_t count = event_handler_action_count(handler, (size_t)entry);
        if (action_index >= count) {
            return;
        }
        const EventAction *action = event_handler_action(handler, (size_t)entry, action_index);
        // A dispatched action can append to the entry and reallocate its action
        // list, so the action cannot be read across the dispatch. Its id is
        // interned and outlives that, so a shallow copy serves; callbacks own
        // argument strings, so those are deep-copied.
        EventAction local;
        bool deep = action->kind == ACTION_CALLBACK && action->cb.args_len > 0;
        if (deep) {
            event_action_copy(&local, action);
        } else {
            local = *action;
        }
        switch (local.kind) {
            case ACTION_ACTIVATE_SCENE:
                activate_scene_at(ctx, effect, id,
                                  om_slot_interned(&ctx->terminal.arena.items[id].animation.scenes, local.id));
                break;
            case ACTION_DEACTIVATE_SCENE:
                engine_deactivate_scene(ctx, id, local.has_id ? local.id : NULL);
                break;
            case ACTION_ACTIVATE_PATH:
                activate_path_at(ctx, effect, id,
                                 om_slot_interned(&ctx->terminal.arena.items[id].motion.paths, local.id));
                break;
            case ACTION_DEACTIVATE_PATH:
                motion_deactivate_path(&ctx->terminal.arena.items[id].motion, local.has_id ? local.id : NULL);
                break;
            case ACTION_RESET_APPEARANCE: {
                EffectCharacter *ch = &ctx->terminal.arena.items[id];
                animation_set_appearance(&ch->animation, ch->uses_input_preexisting_colors, ch->input_symbol, NULL);
                break;
            }
            case ACTION_SET_LAYER:
                ctx->terminal.arena.items[id].layer = local.layer;
                renderer_layer(id, local.layer);
                break;
            case ACTION_SET_COORDINATE:
                motion_set_coordinate(&ctx->terminal.arena.items[id].motion, local.coord);
                break;
            case ACTION_CALLBACK:
                if (effect->ops->dispatch_callback) {
                    if (local.cb.own_character_only) {
                        ac_mark_candidate(&ctx->active_characters, id);
                    } else {
                        motion_settle(ctx);
                        ac_mark_all_candidates(&ctx->active_characters);
                    }
                    effect->ops->dispatch_callback(effect, ctx, id, &local.cb);
                }
                break;
        }
        if (deep) {
            event_action_free(&local);
        }
    }
}

// --- motion ---------------------------------------------------------------

static void path_replace_segment(Path *p, size_t index, const Segment *seg) {
    segment_free(&p->segments[index]);
    segment_copy(&p->segments[index], seg);
}

static void path_insert_segment_front(Path *p, const Segment *seg) {
    if (p->segments_len == p->segments_cap) {
        size_t cap = p->segments_cap ? p->segments_cap * 2 : 1;
        Segment *grown = realloc(p->segments, cap * sizeof(Segment));
        if (!grown) {
            return;
        }
        p->segments = grown;
        p->segments_cap = cap;
    }
    memmove(p->segments + 1, p->segments, p->segments_len * sizeof(Segment));
    p->segments_len++;
    memset(&p->segments[0], 0, sizeof(Segment));
    segment_copy(&p->segments[0], seg);
}

static CallerKey path_caller_interned(const char *id) {
    CallerKey key;
    memset(&key, 0, sizeof(key));
    key.kind = CALLER_PATH;
    key.id = id;
    key.id_handle = strtab_interned_handle(id);
    return key;
}

void engine_activate_path_slot(EngineCtx *ctx, Effect *effect, CharId id, size_t slot) {
    activate_path_at(ctx, effect, id, (long)slot);
}

void engine_activate_path(EngineCtx *ctx, Effect *effect, CharId id, const char *path_id) {
    activate_path_at(ctx, effect, id, om_slot(&ctx->terminal.arena.items[id].motion.paths, path_id));
}

// Activation by map slot: the slot's key is the interned id, so the active
// path, its caller key and its handle all come without copying or hashing.
static void activate_path_at(EngineCtx *ctx, Effect *effect, CharId id, long slot) {
    doze_wake(id);
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    Path *p = slot < 0 ? NULL : (Path *)om_value_at(&ch->motion.paths, (size_t)slot);
    if (!p || p->waypoints_len == 0) {
        return;
    }
    motion_release(ctx, id);
    const char *path_id = om_key_at(&ch->motion.paths, (size_t)slot);
    Coord current = ch->motion.current_coord;
    const Waypoint *first = &p->waypoints[0];
    double distance_to_first = first->has_bezier
                                   ? find_length_of_bezier_curve(current, first->bezier, first->bezier_len,
                                                                 first->coord)
                                   : find_length_of_line(current, first->coord, true);

    ch->motion.active_path = path_id;
    ch->motion.active_path_slot = (uint32_t)slot & 0x7fffffffu;
    ch->motion.active_path_slot_valid = true;

    p->total_distance += distance_to_first;
    if (p->has_origin_segment) {
        p->total_distance -= p->origin_segment.distance;
    }
    if (p->has_origin_segment && !first->has_bezier && !p->origin_segment.end.has_bezier) {
        // Nothing owned on either side: move the origin segment in place.
        Segment *both[2] = {&p->segments[0], &p->origin_segment};
        for (int i = 0; i < 2; i++) {
            both[i]->start.coord = current;
            both[i]->end.waypoint_id = first->waypoint_id;
            both[i]->end.coord = first->coord;
            both[i]->distance = distance_to_first;
        }
    } else {
        Segment new_origin;
        memset(&new_origin, 0, sizeof(new_origin));
        new_origin.start.waypoint_id = strtab_intern("origin");
        new_origin.start.coord = current;
        waypoint_copy(&new_origin.end, first);
        new_origin.distance = distance_to_first;
        if (p->has_origin_segment) {
            path_replace_segment(p, 0, &new_origin);
            segment_free(&p->origin_segment);
        } else {
            path_insert_segment_front(p, &new_origin);
        }
        segment_copy(&p->origin_segment, &new_origin);
        p->has_origin_segment = true;
        segment_free(&new_origin);
    }
    p->current_step = 0;
    p->hold_time_remaining = p->hold_time;
    p->max_steps = py_round_half_even(p->total_distance / p->speed);
    for (size_t i = 0; i < p->segments_len; i++) {
        p->segments[i].enter_event_triggered = false;
        p->segments[i].exit_event_triggered = false;
    }
    if (p->has_layer) {
        ch->layer = p->layer;
        renderer_layer(id, p->layer);
    }
    if (observes_event(ctx, id, EVENT_PATH_ACTIVATED)) {
        CallerKey caller = path_caller_interned(path_id);
        engine_handle_event(ctx, effect, id, EVENT_PATH_ACTIVATED, &caller);
    }
}

static inline Path *live_path(Motion *m) {
    if (!m->active_path) return NULL;
    if (!m->active_path_slot_valid) {
        long slot = om_slot(&m->paths, m->active_path);
        if (slot < 0) return NULL;
        m->active_path_slot = (uint32_t)slot & 0x7fffffffu;
        m->active_path_slot_valid = true;
    }
    return om_value_at(&m->paths, m->active_path_slot);
}

static Coord path_step(EngineCtx *ctx, Effect *effect, CharId id, Path *p, bool *dispatched) {
    if (p->mirrored_by >= 0) {
        Coord next;
        if (motion_step_one(ctx, id, &next)) return next;
        motion_release(ctx, id);
    }
    if (p->max_steps == 0 || p->current_step >= p->max_steps || p->total_distance == 0.0) {
        return p->segments[p->segments_len - 1].end.coord;
    }
    p->current_step += 1;
    double ratio = (double)p->current_step / (double)p->max_steps;
    double distance_factor = p->has_ease ? easing_ease(&p->ease, ratio) : ratio;
    double distance_to_travel = distance_factor * p->total_distance;
    p->last_distance_reached = distance_to_travel;

    long active = -1;
    size_t i = 0;
    // A dispatched event can mutate the path map (the handler runs reentrantly),
    // so re-resolve after any dispatch; otherwise the pointer above is kept.

    for (;;) {
        if (i >= p->segments_len) {
            break;
        }
        double seg_distance = p->segments[i].distance;
        bool enter_triggered = p->segments[i].enter_event_triggered;
        bool exit_triggered = p->segments[i].exit_event_triggered;
        if (distance_to_travel <= seg_distance) {
            active = (long)i;
            if (!enter_triggered) {
                p->segments[i].enter_event_triggered = true;
                if (observes_event(ctx, id, EVENT_SEGMENT_ENTERED)) {
                    CallerKey key;
                    engine_caller_from_waypoint(&p->segments[i].end, &key);
                    *dispatched = true;
                    engine_handle_event(ctx, effect, id, EVENT_SEGMENT_ENTERED, &key);
                    caller_key_free(&key);
                    Motion *m = &ctx->terminal.arena.items[id].motion;
                    p = live_path(m);
                    if (!p || i >= p->segments_len) return m->current_coord;
                }
            }
            break;
        }
        distance_to_travel -= seg_distance;
        if (!enter_triggered || !exit_triggered) {
            bool observes = observes_event(ctx, id, EVENT_SEGMENT_ENTERED) ||
                            observes_event(ctx, id, EVENT_SEGMENT_EXITED);
            if (!observes) {
                p->segments[i].enter_event_triggered = true;
                p->segments[i].exit_event_triggered = true;
            } else {
                if (!enter_triggered) {
                    p->segments[i].enter_event_triggered = true;
                    CallerKey key;
                    engine_caller_from_waypoint(&p->segments[i].end, &key);
                    *dispatched = true;
                    engine_handle_event(ctx, effect, id, EVENT_SEGMENT_ENTERED, &key);
                    caller_key_free(&key);
                    Motion *m = &ctx->terminal.arena.items[id].motion;
                    p = live_path(m);
                    if (!p || i >= p->segments_len) return m->current_coord;
                }
                if (!p->segments[i].exit_event_triggered) {
                    p->segments[i].exit_event_triggered = true;
                    CallerKey key;
                    engine_caller_from_waypoint(&p->segments[i].end, &key);
                    *dispatched = true;
                    engine_handle_event(ctx, effect, id, EVENT_SEGMENT_EXITED, &key);
                    caller_key_free(&key);
                    Motion *m = &ctx->terminal.arena.items[id].motion;
                    p = live_path(m);
                    if (!p || i >= p->segments_len) return m->current_coord;
                }
            }
        }
        i += 1;
    }
    bool over = active < 0;
    if (over) {
        active = (long)p->segments_len - 1;
        distance_to_travel += p->segments[active].distance;
    }
    if (!*dispatched) motion_capture(ctx, id, p, (size_t)active, over);
    Segment *seg = &p->segments[active];
    double t;
    if (seg->distance == 0.0) {
        t = 0.0;
    } else if (p->has_ease) {
        t = distance_to_travel / seg->distance;
    } else {
        double v = distance_to_travel / seg->distance;
        t = v < 1.0 ? v : 1.0;
    }
    if (seg->end.has_bezier) {
        return find_coord_on_bezier_curve(seg->start.coord, seg->end.bezier, seg->end.bezier_len, seg->end.coord, t);
    }
    return find_coord_on_line(seg->start.coord, seg->end.coord, t);
}

__attribute__((always_inline))
static inline void motion_move_now(EngineCtx *ctx, Effect *effect, CharId id) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    if (!ch->motion.active_path) {
        return;
    }
    const char *active = ch->motion.active_path;
    Path *p = live_path(&ch->motion);
    if (!p || !p->segments_len) return;
    bool dispatched = false;
    Coord new_coord = path_step(ctx, effect, id, p, &dispatched);
    if (dispatched) {
        ch = &ctx->terminal.arena.items[id];
        active = ch->motion.active_path;
        p = live_path(&ch->motion);
    }
    if (dispatched || !coord_eq(new_coord, ch->motion.current_coord))
        motion_set_coordinate(&ch->motion, new_coord);
    if (!p) return;
    if (p->current_step == p->max_steps) {
        if (p->hold_time != 0 && p->hold_time_remaining == p->hold_time) {
            if (observes_event(ctx, id, EVENT_PATH_HOLDING)) {
                CallerKey caller = path_caller_interned(active);
                engine_handle_event(ctx, effect, id, EVENT_PATH_HOLDING, &caller);
            }
            p->hold_time_remaining -= 1;
            return;
        }
        if (p->hold_time_remaining != 0) {
            p->hold_time_remaining -= 1;
            return;
        }
        // Path ids are interned and outlive deactivation: no copies.
        if (p->loop_ && p->segments_len > 1) {
            long slot = ch->motion.active_path_slot_valid ? (long)ch->motion.active_path_slot
                                                          : om_slot_interned(&ch->motion.paths, active);
            motion_deactivate_path(&ch->motion, active);
            activate_path_at(ctx, effect, id, slot);
        } else {
            ch->motion.completed_path = active;
            motion_deactivate_path(&ch->motion, active);
            if (observes_event(ctx, id, EVENT_PATH_COMPLETE)) {
                CallerKey caller = path_caller_interned(active);
                engine_handle_event(ctx, effect, id, EVENT_PATH_COMPLETE, &caller);
            }
        }
    }
}

// --- animation ------------------------------------------------------------

// Copies the source visual into the character only when the source frame
// changed; retains the boxed value semantics effects rely on.
static void set_current_visual(EngineCtx *ctx, CharId id, VisualHandle src) {
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    if (!src || anim->current_visual == src) {
        return;
    }
    anim->current_visual = src;
    renderer_handle(id, src);
}

void engine_activate_scene_slot(EngineCtx *ctx, Effect *effect, CharId id, size_t slot) {
    activate_scene_at(ctx, effect, id, (long)slot);
}

void engine_activate_scene(EngineCtx *ctx, Effect *effect, CharId id, const char *scene_id) {
    activate_scene_at(ctx, effect, id, om_slot(&ctx->terminal.arena.items[id].animation.scenes, scene_id));
}

// Activation by map slot; the scene carries its interned id.
static void activate_scene_at(EngineCtx *ctx, Effect *effect, CharId id, long scene_slot) {
    doze_wake(id);
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    Scene *scene = scene_slot < 0 ? NULL : (Scene *)om_value_at(&ch->animation.scenes, (size_t)scene_slot);
    if (!scene) {
        return;
    }
    VisualHandle src = 0;
    size_t fidx = 0;
    if (scene_activate(scene, &src, &fidx) != 0) {
        return;
    }
    ch->animation.active_scene = scene->cold->scene_id;
    ch->animation.active_scene_ref = scene;
    set_current_visual(ctx, id, src);
    if (observes_event(ctx, id, EVENT_SCENE_ACTIVATED)) {
        CallerKey key = scene_caller(scene);
        engine_handle_event(ctx, effect, id, EVENT_SCENE_ACTIVATED, &key);
    }
}

void engine_deactivate_scene(EngineCtx *ctx, CharId id, const char *scene_id) {
    doze_wake(id);
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    if (!scene_id) {
        anim->active_scene = NULL;
        anim->active_scene_ref = NULL;
        return;
    }
    if (anim->active_scene && (anim->active_scene == scene_id || strcmp(anim->active_scene, scene_id) == 0)) {
        anim->active_scene = NULL;
        anim->active_scene_ref = NULL;
    }
}

static void complete_scene_if_finished(EngineCtx *ctx, Effect *effect, CharId id, Scene *scene) {
    if (!(scene->head >= scene->all_frames_len || scene->is_looping)) {
        return;
    }
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    if (!scene->is_looping) {
        scene_reset(scene);
        anim->active_scene = NULL;
        anim->active_scene_ref = NULL;
    }
    if (observes_event(ctx, id, EVENT_SCENE_COMPLETE)) {
        CallerKey key = scene_caller(scene);
        engine_handle_event(ctx, effect, id, EVENT_SCENE_COMPLETE, &key);
    }
}

static void step_synced_scene(EngineCtx *ctx, CharId id, Scene *scene, SyncMetric sync) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    bool has_path_state = false;
    int64_t current_step = 0;
    int64_t max_steps = 0;
    double total_distance = 0.0;
    double last_distance_reached = 0.0;
    if (ch->motion.active_path) {
        // The activation-time slot indexes the path directly, so a synced
        // step needs no string lookup; it also follows a path rebuilt under the
        // same name, which a cached pointer would not.
        Path *p = ch->motion.active_path_slot_valid
                      ? (Path *)om_value_at(&ch->motion.paths, ch->motion.active_path_slot)
                      : (Path *)om_get(&ch->motion.paths, ch->motion.active_path);
        if (p) {
            motion_sync_path(ctx, id);
            has_path_state = true;
            current_step = p->current_step;
            max_steps = p->max_steps;
            total_distance = p->total_distance;
            last_distance_reached = p->last_distance_reached;
        }
    }
    if (!has_path_state) {
        // No path to track: show the last remaining frame and consume the rest.
        if (scene->head < scene->all_frames_len) {
            set_current_visual(ctx, id, scene->all_frames[scene->all_frames_len - 1].visual);
        }
        scene->head = scene->all_frames_len;
        return;
    }
    int64_t final_frame_index = (int64_t)(scene->all_frames_len - scene->head) - 1;
    double progress_ratio;
    if (sync == SYNC_STEP) {
        int64_t cs = current_step > 1 ? current_step : 1;
        int64_t ms = max_steps > 1 ? max_steps : 1;
        progress_ratio = (double)cs / (double)ms;
    } else {
        double total = total_distance > 1.0 ? total_distance : 1.0;
        double remaining = total_distance - last_distance_reached;
        if (remaining < 1.0) remaining = 1.0;
        double reached = total - remaining;
        if (reached < 1.0) reached = 1.0;
        progress_ratio = reached / total;
    }
    int64_t frame_index = py_round_half_even((double)final_frame_index * progress_ratio);
    if (frame_index > final_frame_index) frame_index = final_frame_index;
    if (frame_index < 0) frame_index = 0;
    if (scene->head + (size_t)frame_index < scene->all_frames_len) {
        set_current_visual(ctx, id, scene->all_frames[scene->head + (size_t)frame_index].visual);
    }
}

static void step_eased_scene(EngineCtx *ctx, CharId id, Scene *scene) {
    const int32_t *shape = scene_easing_shape_seq(scene);
    int64_t frame_index;
    size_t frame = 0;
    int64_t start = 0;
    bool resolved;
    if (shape && scene->easing_current_step < scene->cold->easing_total_steps) {
        int32_t looked = shape[scene->easing_current_step];
        frame = looked < 0 ? 0 : (size_t)looked;
        resolved = looked >= 0 && (size_t)looked < scene->all_frames_len;
    } else {
        frame_index = eased_frame_index(&scene->cold->ease, scene->cold->easing_total_steps,
                                        scene->easing_current_step);
        resolved = scene_frame_at_tick(scene, frame_index, &frame, &start);
    }
    if (resolved) {
        set_current_visual(ctx, id, scene->all_frames[frame].visual);
    }
    scene->easing_current_step += 1;
    if (scene->easing_current_step == scene->cold->easing_total_steps) {
        if (scene->is_looping) {
            scene->easing_current_step = 0;
        } else {
            scene->head = scene->all_frames_len;
        }
    }
}

static void step_animation_now(EngineCtx *ctx, Effect *effect, CharId id, bool may_park) {
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    if (!anim->active_scene) {
        return;
    }
    Scene *scene = anim->active_scene_ref;
    if (!scene) scene = animation_active_scene(anim);
    if (!scene || scene->head >= scene->all_frames_len) {
        return;
    }
    if (scene->has_sync) {
        step_synced_scene(ctx, id, scene, scene->sync);
    } else if (scene->has_ease) {
        step_eased_scene(ctx, id, scene);
    } else {
        set_current_visual(ctx, id, scene_advance(scene));
    }
    complete_scene_if_finished(ctx, effect, id, scene);
    if (may_park) {
        // Completion callbacks can replace the active scene or create a path.
        // Reacquire only after dispatch; the ordinary step uses the hot scene.
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        if (!ch->motion.active_path && ch->animation.active_scene) {
            doze_schedule(&ctx->doze, id, ch->animation.active_scene_ref,
                          ch->animation.current_visual);
        }
    }
}

__attribute__((always_inline))
static inline void tick_now(EngineCtx *ctx, Effect *effect, CharId id) {
    motion_move_now(ctx, effect, id);
    step_animation_now(ctx, effect, id, false);
}

// The public tick entry points serve effects that tick characters themselves;
// a dozing character settles first so it ticks from its true state.
void engine_motion_move(EngineCtx *ctx, Effect *effect, CharId id) {
    doze_wake(id);
    motion_move_now(ctx, effect, id);
}

void engine_step_animation(EngineCtx *ctx, Effect *effect, CharId id) {
    doze_wake(id);
    step_animation_now(ctx, effect, id, false);
}

void engine_tick(EngineCtx *ctx, Effect *effect, CharId id) {
    doze_wake(id);
    tick_now(ctx, effect, id);
}

static bool retain_keep(CharId id, void *ctxp) {
    EngineCtx *ctx = ctxp;
    return character_is_active(&ctx->terminal.arena.items[id]);
}

void engine_bind(EngineCtx *ctx) {
    g_doze = ctx ? &ctx->doze : NULL;
}

// What the animation of a mirrored character does on a pure step: nothing
// (calm), follow the path's progress (synced), or neither, which ticks it. Any
// change to its scene or look ends either through doze_wake.
static void classify_animation(EngineCtx *ctx, CharId id) {
    const Animation *anim = &ctx->terminal.arena.items[id].animation;
    const Scene *scene = anim->active_scene_ref;
    size_t w = (size_t)id >> 6;
    uint64_t bit = lane_bit(id);
    if (!anim->active_scene || (scene && scene->head >= scene->all_frames_len)) {
        ctx->doze.calm[w] |= bit;
    } else if (scene && scene->has_sync && !scene->is_looping) {
        MotionWord *word = &ctx->motion_words[w];
        unsigned lane = (unsigned)id & 63u;
        word->sync_last[lane] = (double)(scene->all_frames_len - scene->head - 1);
        word->shown[lane] = -1.0;
        word->by_step = scene->sync == SYNC_STEP ? word->by_step | bit : word->by_step & ~bit;
        ctx->doze.synced[w] |= bit;
    } else {
        return;
    }
    ctx->doze.live++;
}

// The turn of a lane motion_prepare advanced: its coordinate, then its look.
__attribute__((always_inline))
static inline void apply_lane(EngineCtx *ctx, Effect *effect, CharId id) {
    MotionBatch *batch = &ctx->motion_batch;
    size_t w = batch->word;
    unsigned lane = (unsigned)id & 63u;
    uint64_t bit = UINT64_C(1) << lane;
    MotionWord *word = &ctx->motion_words[w];
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    batch->ready &= ~bit;
    if (!(batch->still & bit)) {
        Coord next = coord_new((int64_t)batch->x[lane], (int64_t)batch->y[lane]);
        word->column[lane] = batch->x[lane];
        word->row[lane] = batch->y[lane];
        ch->motion.current_coord = next;
        renderer_move(id, next);
    }
    if (ctx->doze.synced[w] & bit) {
        double index = batch->index[lane];
        if (index != word->shown[lane]) {
            const Scene *scene = ch->animation.active_scene_ref;
            word->shown[lane] = index;
            set_current_visual(ctx, id, scene->all_frames[scene->head + (size_t)index].visual);
        }
    } else if (!(ctx->doze.calm[w] & bit)) {
        step_animation_now(ctx, effect, id, true);
    }
}

// Parks the character for the k pure ticks its scene was just advanced by.
__attribute__((always_inline))
static inline void park(EngineCtx *ctx, CharId id, Scene *scene, uint32_t k) {
    Doze *d = &ctx->doze;
    size_t w = (size_t)id >> 6;
    if (!k) return;
    d->scene[id] = scene;
    d->bits[w] |= lane_bit(id);
    d->until[id] = d->count + k;
    d->live++;
}

// The tick of a character without a path whose scene plays plain or eased
// frames, together with the pure ticks after it (engine/doze.h): one walk shows
// the frame, finds where the visual next changes, and parks the character until
// then. False, with nothing changed, when this is not such a tick or it ends
// the scene.
__attribute__((always_inline))
static inline bool tick_known(EngineCtx *ctx, CharId id, Scene *scene, bool changed) {
    if (scene->is_looping || scene->has_sync || scene->head >= scene->all_frames_len) {
        return false;
    }
    const Frame *frames = scene->all_frames;
    if (scene->has_ease) {
        const int64_t total = scene->cold->easing_total_steps;
        int64_t step = scene->easing_current_step;
        if (step < 0 || step + 1 >= total) return false;
        const int32_t *shape = scene_easing_shape_seq(scene);
        if (!shape || shape[step] < 0 || (size_t)shape[step] >= scene->all_frames_len) return false;
        VisualHandle shown = frames[shape[step]].visual;
        if (!shown) return false;
        set_current_visual(ctx, id, shown);
        const uint32_t *ends = scene->cold->easing_span_ends;
        int64_t next = step + 1;
        int64_t limit = total - 1;
        if (limit - next > DOZE_MAX_TICKS) limit = next + DOZE_MAX_TICKS;
        while (next < limit) {
            int32_t frame = shape[next];
            if (frame < 0 || (size_t)frame >= scene->all_frames_len || frames[frame].visual != shown) break;
            next = ends[next] < limit ? (int64_t)ends[next] : limit;
        }
        scene->easing_current_step = next;
        park(ctx, id, scene, (uint32_t)(next - step - 1));
        return true;
    }
    size_t at = scene->head;
    const size_t last = scene->all_frames_len - 1;
    int64_t left = frames[at].duration - scene->ticks_elapsed;
    VisualHandle shown = frames[at].visual;
    if (!shown || left < 1 || left > DOZE_MAX_TICKS || (at == last && left == 1)) return false;
    if (changed) {
        // A doze ends where the look changes: store it without reading the old.
        ctx->terminal.arena.items[id].animation.current_visual = shown;
        renderer_handle(id, shown);
    } else {
        set_current_visual(ctx, id, shown);
    }
    // `ticks` retires the frames before `at`; the last frame keeps one tick.
    int64_t ticks = left;
    while (at != last) {
        at++;
        const int64_t duration = frames[at].duration;
        if (frames[at].visual != shown || ticks + duration > DOZE_MAX_TICKS) {
            scene->head = at;
            scene->ticks_elapsed = 0;
            park(ctx, id, scene, (uint32_t)(ticks - 1));
            return true;
        }
        ticks += duration;
    }
    scene->head = last;
    scene->ticks_elapsed = frames[last].duration - 1;
    park(ctx, id, scene, (uint32_t)(ticks - 2));
    return true;
}

__attribute__((always_inline))
static inline bool tick_scene(EngineCtx *ctx, CharId id, Animation *anim) {
    Scene *scene = anim->active_scene_ref;
    return anim->active_scene && scene && tick_known(ctx, id, scene, false);
}

__attribute__((always_inline))
static inline void update_slot(EngineCtx *ctx, Effect *effect, size_t w, unsigned b, uint64_t *pending) {
    Doze *d = &ctx->doze;
    CharId id = (CharId)((w << 6) | b);
    uint64_t bit = UINT64_C(1) << b;
    d->cursor = id;
    if (ctx->motion_batch.ready & bit) {
        apply_lane(ctx, effect, id);
    } else {
        if (d->bits[w] & bit) {
            // Whatever could give a dozer a path or another scene ends its
            // doze first, so its scene is known without its record.
            Scene *scene = d->scene[id];
            doze_settle(d, id);
            if ((ctx->active_characters.bits[w] & bit) && tick_known(ctx, id, scene, true)) return;
        }
        EffectCharacter *still = &ctx->terminal.arena.items[id];
        if (!still->motion.active_path && (ctx->active_characters.bits[w] & bit) &&
            tick_scene(ctx, id, &still->animation)) {
            return;
        }
        motion_move_now(ctx, effect, id);
        step_animation_now(ctx, effect, id, true);
    }
    const EffectCharacter *ch = &ctx->terminal.arena.items[id];
    if (ch->motion.active_path) {
        if (!((d->calm[w] | d->synced[w]) & bit) && engine_path_mirrored(ctx, id)) {
            classify_animation(ctx, id);
        }
    } else {
        const Scene *scene = ch->animation.active_scene_ref;
        if (!ch->animation.active_scene || !scene || scene->is_looping ||
            scene->head >= scene->all_frames_len) {
            ac_mark_candidate(&ctx->active_characters, id);
        }
    }
    if (d->snapshot[w]) {
        *pending |= d->snapshot[w];
        d->snapshot[w] = 0;
    }
}

void engine_update(EngineCtx *ctx, Effect *effect) {
    // Tick a snapshot of the active set in ascending order (ticks can change
    // the live set), leaving out the characters dozing through this update.
    ActiveCharacters *ac = &ctx->active_characters;
    Doze *d = &ctx->doze;
    engine_bind(ctx);
    if (!doze_grow(d, ctx->terminal.arena.len)) {
        fputs("glyphfx: out of memory (doze)\n", stderr);
        abort();
    }
    uint32_t now = ++d->count;
    // Only the set's window [lo, hi) can hold members (and so dozers).
    size_t lo = ac->lo;
    size_t words = ac->hi;
    if (words > ac->nwords) {
        words = ac->nwords;
    }
    if (words > d->nwords) {
        words = d->nwords;
    }
    if (lo < words) {
        memcpy(d->snapshot + lo, ac->bits + lo, (words - lo) * sizeof(uint64_t));
    }
    for (size_t w = lo; d->live && w < words; w++) {
        uint64_t dozing = d->bits[w];
        if (dozing) {
            d->snapshot[w] &= ~doze_pending_word(d->until + (w << 6), now, dozing);
        }
    }
    d->snapshot_words = words;
    d->in_update = true;
    for (size_t w = lo; w < words; w++) {
        // Pop from a register copy; snapshot[w] then only collects the
        // characters woken ahead of the cursor, which rejoin this word.
        uint64_t m = d->snapshot[w];
        d->snapshot[w] = 0;
        MotionBatch *batch = &ctx->motion_batch;
        uint64_t mirrored = (w << 6) < ctx->motion_slots ? m & ctx->motion_mirrored[w] : 0;
        if (mirrored) {
            motion_prepare(ctx, w, mirrored);
            m &= ~batch->waiting;
        }
        while (m) {
            unsigned b = (unsigned)__builtin_ctzll(m);
            m &= m - 1;
            update_slot(ctx, effect, w, b, &m);
        }
        if (batch->waiting) motion_pass(ctx, ~UINT64_C(0));
        batch->ready = 0;
    }
    d->in_update = false;
    d->cursor = CHAR_ID_NONE;
    d->snapshot_words = 0;
    // Dozers stay: a doze only covers ticks that leave the character active.
    ac_retain_candidates(ac, d->bits, d->nwords, retain_keep, ctx);
}

const char *engine_frame(EngineCtx *ctx) {
    if (clock_is_real(&ctx->clock) && ctx->terminal.config.frame_rate != 0) {
        terminal_enforce_framerate(&ctx->terminal);
    }
    clock_advance_frame(&ctx->clock);
    if (ctx->terminal.frame_rows_mode) {
        // The run loop emits the rendered rows with writev; the string is only
        // built for the parity and m0 dumps.
        terminal_render_rows(&ctx->terminal);
        return "";
    }
    return terminal_get_formatted_output_string(&ctx->terminal);
}