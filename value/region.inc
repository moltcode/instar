// Ambient lexical & actor-turn allocators (Arena, Pool, Fixed, Ring, TurnArena, Heap)
// with zero-argument propagation and automatic safe escape promotion on scope exit.

#define LM_STD_SLAB_CAP (LM_PAGE_BYTES - offsetof(LmSlab, mem))

static _Noreturn void region_oom(LmHeap *h, const char *msg);

static LmSlab *region_slab_new(LmHeap *h, size_t cap) {
    LmSlab *s;
    bool paged = cap <= LM_STD_SLAB_CAP;
    if (paged)
        s = (LmSlab *)page64k_alloc();
    else if (!(s = (LmSlab *)malloc(offsetof(LmSlab, mem) + cap)))
        region_oom(h, "out of memory");
    s->next = NULL;
    s->cap = cap;
    s->used = 0;
    s->is_page64k = paged;
    return s;
}

static void region_slab_free(LmSlab *s) {
    if (!s) return;
    if (s->is_page64k)
        page64k_free(s);
    else
        free(s);
}

// Fixed and Ring take their whole block up front, so all of it counts against the actor's
// max_heap_bytes and `used_bytes` only tells how full the block is.
static inline bool region_is_block(const LmRegion *reg) {
    return reg->kind == LM_ALLOC_FIXED || reg->kind == LM_ALLOC_RING;
}

static void region_charge(LmHeap *h, size_t bytes) {
    h->region_bytes += bytes;
    h->live_bytes += bytes;
    sync_actor_bytes(h, (int64_t)bytes);
}

static void region_uncharge(LmHeap *h, size_t bytes) {
    h->region_bytes -= bytes < h->region_bytes ? bytes : h->region_bytes;
    h->live_bytes -= bytes < h->live_bytes ? bytes : h->live_bytes;
    sync_actor_bytes(h, -(int64_t)bytes);
}

static void region_free_internals(LmHeap *h, LmRegion *reg) {
    if (h->gray_len > 0 && reg->id != 0) {
        size_t gw = 0;
        for (size_t i = 0; i < h->gray_len; i++) {
            if (h->gray_vec[i].obj->region_id != reg->id)
                h->gray_vec[gw++] = h->gray_vec[i];
        }
        h->gray_len = gw;
    }
    if (h->reg_marked_len > 0 && reg->id != 0) {
        size_t mw = 0;
        for (size_t i = 0; i < h->reg_marked_len; i++) {
            if (h->reg_marked_vec[i]->region_id != reg->id)
                h->reg_marked_vec[mw++] = h->reg_marked_vec[i];
        }
        h->reg_marked_len = mw;
    }

    for (size_t i = 0; i < reg->ext_len; i++)
        release_obj_externals(reg->ext_objs[i]);
    free(reg->ext_objs);
    free(reg->dirty_outer);
    free(reg->dirty_set);

    size_t charged = (size_t)(reg->used_bytes > 0 ? reg->used_bytes : 0);
    if (region_is_block(reg))
        charged = reg->slabs ? reg->slabs->cap : 0;
    LmSlab *s = reg->slabs;
    while (s) {
        LmSlab *nx = s->next;
        region_slab_free(s);
        s = nx;
    }
    region_uncharge(h, charged);

    memset(reg, 0, sizeof(*reg));
}

static void region_destroy_all(LmHeap *h) {
    if (h->unwinding_reg) {
        LmRegion *ur = h->unwinding_reg;
        h->unwinding_reg = NULL;
        region_free_internals(h, ur);
    }
    while (h->region_depth > 0) {
        h->region_depth--;
        if (h == lm_thread.heap || (!lm_thread.heap && h == &g_root_heap_storage))
            lm_region_depth = h->region_depth;
        region_free_internals(h, &h->regions[h->region_depth]);
    }
}

static _Noreturn void region_oom(LmHeap *h, const char *msg) {
    // Unwind active regions (including any region mid-evacuation) BEFORE allocating
    // ExitReason::OutOfMemory so the exit value allocates cleanly without leaks.
    region_destroy_all(h);
#ifndef INSTAR_TOOL
    if (rt_in_actor() && !h->out_of_memory) {
        h->out_of_memory = true;
        rt_oom();
    }
    if (h->out_of_memory) { // not even the exit value fits
        fputs("instar: out of memory\n", stderr);
        exit(1);
    }
#endif
    lm_fail(msg);
}

static _Noreturn void lm_oom(void) {
    region_oom(cur_heap(), "out of memory");
}

void lm_drop_regions(void) {
    region_destroy_all(cur_heap());
}

int lm_parse_allocator(V spec, int64_t *cap_out) {
    if (cap_out) *cap_out = 0;
    if (spec.kind != V_TAG) return LM_ALLOC_HEAP;
    const char *nm = name(spec);
    if (!strcmp(nm, "Arena")) return LM_ALLOC_ARENA;
    if (!strcmp(nm, "Pool")) return LM_ALLOC_POOL;
    if (!strcmp(nm, "TurnArena")) return LM_ALLOC_TURN_ARENA;
    if (!strcmp(nm, "Fixed") && size(spec) >= 1) {
        if (cap_out) *cap_out = at(spec, 0).i;
        return LM_ALLOC_FIXED;
    }
    if (!strcmp(nm, "Ring") && size(spec) >= 1) {
        if (cap_out) *cap_out = at(spec, 0).i;
        return LM_ALLOC_RING;
    }
    return LM_ALLOC_HEAP;
}

static uint16_t next_nonzero_region_id(LmHeap *h) {
    for (;;) {
        uint16_t id = h->next_region_id++;
        if (id == 0) continue;
        bool busy = false;
        for (int i = 0; i < h->region_depth; i++) {
            if (h->regions[i].id == id) { busy = true; break; }
        }
        if (!busy) return id;
    }
}

// During minor GC, Old outer containers in dirty_outer may point into active
// regions which in turn hold Young persistent heap objects. These edges can
// remain live across minors, so scan them independently of the nursery's dirty
// ranges and cards, which are cleared once the nursery survivors are promoted.
static void region_scan_old_dirty_outer(LmHeap *h) {
    for (int i = 0; i < h->region_depth; i++) {
        LmRegion *reg = &h->regions[i];
        for (size_t j = 0; j < reg->dirty_len; j++) {
            Obj *c = reg->dirty_outer[j];
            if (c && c->kind != 0 && c->region_id == 0 && (c->flags & OBJ_OLD))
                scan_obj_children(h, c);
        }
    }
}

// Keeps the first `len` outer containers.
static void region_dirty_shrink(LmRegion *reg, size_t len) {
    if (len == reg->dirty_len) return;
    reg->dirty_len = len;
    if (!reg->dirty_set) return;
    if (len < 16) {
        free(reg->dirty_set);
        reg->dirty_set = NULL;
        reg->dirty_set_cap = 0;
    } else {
        region_dirty_set_rebuild(reg, reg->dirty_set_cap);
    }
}

// Prunes dead persistent-heap outer containers from dirty_outer right before sweep
static void region_prune_dead_dirty_outer(LmHeap *h, bool major_sweep) {
    for (int i = 0; i < h->region_depth; i++) {
        LmRegion *reg = &h->regions[i];
        if (reg->dirty_len == 0) continue;
        size_t w = 0;
        for (size_t j = 0; j < reg->dirty_len; j++) {
            Obj *c = reg->dirty_outer[j];
            if (!c || c->kind == 0) continue;
            if (c->region_id == 0) {
                if (major_sweep) {
                    if (!(c->flags & OBJ_MARKED))
                        continue;
                } else {
                    if (!(c->flags & OBJ_OLD) && !(c->flags & OBJ_MINOR_MARK))
                        continue;
                }
            }
            reg->dirty_outer[w++] = c;
        }
        region_dirty_shrink(reg, w);
    }
}

// The same after a Pool was recycled, for its dead containers that point into a scope inside it.
static void region_prune_recycled_outer(LmHeap *h) {
    for (int i = 0; i < h->region_depth; i++) {
        LmRegion *reg = &h->regions[i];
        size_t w = 0;
        for (size_t j = 0; j < reg->dirty_len; j++)
            if (reg->dirty_outer[j]->kind != 0)
                reg->dirty_outer[w++] = reg->dirty_outer[j];
        region_dirty_shrink(reg, w);
    }
}

static uint8_t *region_bump_bytes(LmHeap *h, LmRegion *reg, size_t aligned) {
    LmSlab *s = reg->slabs;
    if (!s || s->used + aligned > s->cap) {
        if (reg->kind == LM_ALLOC_FIXED || reg->kind == LM_ALLOC_RING) {
            // Fixed and Ring own strictly ONE bounded slab of size cap_bytes (aligned to 16 B).
            if (s)
                region_oom(h, reg->kind == LM_ALLOC_FIXED ? "fixed allocator limit exceeded"
                                                          : "ring allocator limit exceeded");
            size_t cap_aligned = ((size_t)reg->cap_bytes + 15U) & ~(size_t)15U;
            if (aligned > cap_aligned)
                region_oom(h, reg->kind == LM_ALLOC_FIXED ? "fixed allocator limit exceeded"
                                                          : "ring allocator limit exceeded");
            s = reg->slabs = region_slab_new(h, cap_aligned);
            region_charge(h, cap_aligned);
        } else {
            LmSlab *ns = region_slab_new(h, aligned > LM_STD_SLAB_CAP ? aligned : LM_STD_SLAB_CAP);
            ns->next = reg->slabs;
            reg->slabs = ns;
            s = ns;
        }
    }
    uint8_t *p = s->mem + s->used;
    s->used += aligned;
    return p;
}

static void region_place_free_block(LmRegion *reg, uint8_t *ptr, size_t bytes) {
    if (bytes < sizeof(Obj)) return;
    Obj *fo = (Obj *)ptr;
    fo->ptr = NULL;
    fo->n = 0;
    fo->arity = 0;
    fo->kind = 0;
    fo->flags = 0;
    fo->region_id = reg->id;
    fo->pad_byte = 0;
    for (int c = 0; c < LM_SIZE_CLASSES; c++) {
        if (bytes == LM_CLASS_BYTES[c]) {
            fo->bytes = (uint32_t)bytes;
            fo->size_class = (uint8_t)c;
            fo->link = reg->free_bins[c];
            reg->free_bins[c] = fo;
            return;
        }
    }
    fo->bytes = (uint32_t)bytes;
    fo->size_class = 0xFF;
    fo->link = reg->large_free;
    reg->large_free = fo;
}

static Obj *region_take_large_free(LmRegion *reg, size_t slot_bytes, uint8_t *pad_out) {
    Obj **pp = &reg->large_free;
    while (*pp) {
        Obj *cur = *pp;
        size_t fb = (size_t)cur->bytes;
        if (fb >= slot_bytes) {
            *pp = cur->link;
            size_t rem = fb - slot_bytes;
            if (rem >= sizeof(Obj)) {
                region_place_free_block(reg, (uint8_t *)cur + slot_bytes, rem);
                *pad_out = 0;
            } else {
                *pad_out = (uint8_t)rem;
            }
            return cur;
        }
        pp = &cur->link;
    }
    return NULL;
}

static Obj *region_alloc_obj(LmHeap *h, LmRegion *reg, size_t total, size_t charged) {
    size_t aligned = (total + 15U) & ~(size_t)15U;
    bool pooled = (reg->kind == LM_ALLOC_POOL || reg->kind == LM_ALLOC_RING);
    int cls = pooled ? size_to_class(aligned) : -1;
    size_t slot_bytes = (cls >= 0) ? LM_CLASS_BYTES[cls] : aligned;

    if (reg->kind == LM_ALLOC_FIXED || reg->kind == LM_ALLOC_RING) {
        if (reg->cap_bytes <= 0 || reg->used_bytes + (int64_t)charged > reg->cap_bytes) {
            region_oom(h, reg->kind == LM_ALLOC_FIXED ? "fixed allocator limit exceeded"
                                                      : "ring allocator limit exceeded");
        }
    }

    Obj *o = NULL;
    uint8_t pad_byte = 0;
    if (cls >= 0 && reg->free_bins[cls]) {
        o = reg->free_bins[cls];
        reg->free_bins[cls] = o->link;
    } else if (pooled && reg->large_free) {
        o = region_take_large_free(reg, slot_bytes, &pad_byte);
    }
    if (!o) {
        o = (Obj *)region_bump_bytes(h, reg, slot_bytes);
    }

    o->link = NULL;
    o->ptr = NULL;
    o->n = 0;
    o->bytes = (uint32_t)charged;
    o->arity = 0;
    o->kind = 0;
    o->flags = 0;
    o->region_id = reg->id;
    o->size_class = (cls >= 0) ? (uint8_t)cls : 0xFF;
    o->pad_byte = pad_byte;

    reg->used_bytes += (int64_t)charged;
    reg->alloc_since_recycle += (int64_t)charged;
    if (!region_is_block(reg))
        region_charge(h, charged);
    return o;
}

static void region_track_external(LmRegion *reg, Obj *o) {
    if (reg && reg->kind != LM_ALLOC_HEAP)
        vec_push_obj(&reg->ext_objs, &reg->ext_len, &reg->ext_cap, o);
}

static inline size_t region_obj_physical_step(const Obj *o) {
    size_t base;
    if (o->size_class < LM_SIZE_CLASSES)
        base = LM_CLASS_BYTES[o->size_class];
    else if (o->kind == 0)
        base = (size_t)o->bytes;
    else
        base = ((size_t)o->bytes + 15U) & ~(size_t)15U;
    return base + (size_t)o->pad_byte;
}

// Non-moving coalescing slab reclamation for Ring(cap) and Pool regions at safe polls
static void region_recycle_dead(LmHeap *h, LmRegion *reg) {
    if (!reg->slabs) return;

    LmHeap *prev_m = g_marking_heap;
    g_marking_heap = h;
    h->mark_young_only = true;
    h->minor_len = 0;

    lm_mark_stack(lm_top);
    for (int i = 0; i < h->region_depth; i++) {
        LmRegion *r = &h->regions[i];
        for (size_t j = 0; j < r->dirty_len; j++) {
            Obj *c = r->dirty_outer[j];
            if (c && c->kind != 0)
                scan_obj_children(h, c);
        }
    }
#ifndef INSTAR_TOOL
    if (h != &g_root_heap_storage)
        rt_current_roots();
#endif
    // Keep any region container still queued on the major collector's gray stack
    // (and all region objects reachable from it) alive until its slices finish!
    for (size_t i = 0; i < h->gray_len; i++) {
        Obj *go = h->gray_vec[i].obj;
        if (go && go->region_id != 0)
            minor_push(h, go);
    }

    Obj **other_marked = NULL;
    size_t other_len = 0, other_cap = 0;

    while (h->minor_len > 0) {
        Obj *p = h->minor_vec[--h->minor_len];
        scan_obj_children(h, p);
        if (p->region_id != reg->id)
            vec_push_obj(&other_marked, &other_len, &other_cap, p);
    }
    for (size_t i = 0; i < other_len; i++)
        other_marked[i]->flags &= (uint8_t)~OBJ_MINOR_MARK;
    free(other_marked);

    h->mark_young_only = false;
    g_marking_heap = prev_m;

    // Rebuild free lists from a linear coalescing walk across slabs:
    //   - Coalesces adjacent dead objects of ANY size (> 640 B included!)
    //   - Rewinds trailing free space back into s->used = last_live_end
    //   - Frees completely empty overflow slabs back to page64k_free / OS
    memset(reg->free_bins, 0, sizeof(reg->free_bins));
    reg->large_free = NULL;

    size_t freed_bytes = 0;
    LmSlab **sp = &reg->slabs;
    LmSlab *dead_slabs = NULL;
    bool kept_one_slab = false;
    bool recycled_marked = false;

    while (*sp) {
        LmSlab *s = *sp;
        size_t offset = 0;
        size_t limit = s->used;
        size_t last_live_end = 0;
        size_t free_run_start = 0;
        bool in_free_run = false;

        while (offset < limit) {
            Obj *o = (Obj *)(s->mem + offset);
            size_t step = region_obj_physical_step(o);
            if (step == 0 || offset + step > limit)
                break;

            if (o->kind != 0 && (o->flags & OBJ_MINOR_MARK)) {
                o->flags &= (uint8_t)~OBJ_MINOR_MARK;
                if (in_free_run) {
                    region_place_free_block(reg, s->mem + free_run_start, offset - free_run_start);
                    in_free_run = false;
                }
                last_live_end = offset + step;
            } else {
                if (o->kind != 0) {
                    if (o->flags & OBJ_MARKED)
                        recycled_marked = true;
                    freed_bytes += o->bytes;
                    release_obj_externals(o);
                    o->kind = 0;
                    o->flags = 0;
                }
                if (!in_free_run) {
                    free_run_start = offset;
                    in_free_run = true;
                }
            }
            offset += step;
        }

        // Trailing free space at the end of the slab rewinds directly into bump cursor!
        s->used = last_live_end;

        if (last_live_end == 0 && (kept_one_slab || s->next != NULL)) {
            *sp = s->next;
            s->next = dead_slabs;
            dead_slabs = s;
            continue;
        }
        kept_one_slab = true;
        sp = &s->next;
    }

    // The lists below still point at dead objects, so prune them BEFORE freeing the slabs.
    // Dead blobs leave ext_objs here, or they would be released a second time on exit.
    size_t ext_w = 0;
    for (size_t i = 0; i < reg->ext_len; i++) {
        Obj *eo = reg->ext_objs[i];
        if (eo->kind != 0)
            reg->ext_objs[ext_w++] = eo;
    }
    reg->ext_len = ext_w;
    if (recycled_marked && h->reg_marked_len > 0) {
        size_t mw = 0;
        for (size_t i = 0; i < h->reg_marked_len; i++) {
            Obj *mo = h->reg_marked_vec[i];
            if (mo->region_id == reg->id && mo->kind == 0)
                continue;
            h->reg_marked_vec[mw++] = mo;
        }
        h->reg_marked_len = mw;
    }
    if (freed_bytes > 0)
        region_prune_recycled_outer(h);
    while (dead_slabs) {
        LmSlab *nx = dead_slabs->next;
        region_slab_free(dead_slabs);
        dead_slabs = nx;
    }

    if (freed_bytes > 0) {
        reg->used_bytes -= (int64_t)freed_bytes;
        if (reg->used_bytes < 0) reg->used_bytes = 0;
        if (!region_is_block(reg))
            region_uncharge(h, freed_bytes);
    }

    reg->alloc_since_recycle = 0;
    reg->last_head_used = reg->slabs ? reg->slabs->used : 0;
    if (reg->kind == LM_ALLOC_POOL) {
        reg->recycle_limit = reg->used_bytes + reg->used_bytes / 2 + (256 * 1024);
    } else if (reg->kind == LM_ALLOC_RING && reg->cap_bytes > 0) {
        int64_t rem = reg->cap_bytes - reg->used_bytes;
        int64_t delta = rem / 4;
        if (delta < 256) delta = (rem > 0 ? rem : 1);
        reg->recycle_limit = reg->used_bytes + delta;
    }
}

// Every open Pool, because a scope inside one can fill the actor's limit while the Pool holds
// garbage. A Ring takes its whole block up front, so only the innermost gains from it.
static void region_recycle_all(LmHeap *h) {
    for (int i = 0; i < h->region_depth; i++) {
        LmRegion *reg = &h->regions[i];
        if (reg->kind == LM_ALLOC_POOL || (reg->kind == LM_ALLOC_RING && i == h->region_depth - 1))
            region_recycle_dead(h, reg);
    }
}

// ---------------------------------------------------------------------------
// O(escaped_live) DAG-preserving evacuation on region exit
// ---------------------------------------------------------------------------
static Obj *alloc_obj_charged(int kind, int n, size_t payload_bytes, size_t charged_bytes);
static V alloc_raw_value(int kind, int n, size_t payload_bytes);

// Copy one object out of the expiring region. A container is copied empty and queued on
// evac_vec, so the depth of a value never turns into depth on the C stack.
static V evacuate_obj(LmHeap *h, uint16_t exp_id, V v) {
    if (!lm_is_managed(v) || !v.ptr)
        return v;
    Obj *src = (Obj *)v.ptr;
    if (src->region_id != exp_id)
        return v;
    if (src->flags & OBJ_FORWARDED)
        return (V){ src->kind, .ptr = src->link };

    Obj *dst;
    bool queue = false;
    switch (src->kind) {
    case V_STRING:
    case V_BYTES: {
        size_t n = (size_t)src->n;
        if (src->flags & OBJ_BLOB) {
            // Charge full logical blob footprint up front so enclosing Fixed/Ring caps apply!
            dst = alloc_obj_charged(src->kind, src->n, 0, sizeof(Obj) + n + 1);
            dst->flags |= OBJ_BLOB;
            dst->blob = blob_retain(src->blob);
            if (dst->region_id == 0) {
                heap_note_external(h, dst);
            } else if (h->region_depth > 0) {
                region_track_external(&h->regions[h->region_depth - 1], dst);
            }
            break;
        }
        dst = (Obj *)alloc_raw_value(src->kind, src->n, n + 1).ptr;
        memcpy(dst->data, src->data, n);
        ((char *)dst->data)[n] = '\0';
        break;
    }
    case V_RESOURCE:
        dst = (Obj *)alloc_raw_value(V_RESOURCE, 0, 0).ptr;
        dst->arity = src->arity;
        dst->ptr = src->ptr;
#ifndef INSTAR_TOOL
        if (src->arity == RT_RES_TABLE && src->ptr) {
            rt_table_retain(src->ptr);
            if (dst->region_id == 0)
                heap_note_external(h, dst);
            else if (h->region_depth > 0)
                region_track_external(&h->regions[h->region_depth - 1], dst);
        }
#endif
        break;
    case V_TAG:
    case V_LIST:
    case V_TUPLE:
    case V_REF:
    case V_DYN:
    case V_RECORD:
    case V_FN:
    case V_MAP: {
        size_t extra = record_key_bytes(src);
        dst = (Obj *)alloc_raw_value(src->kind, src->n, (size_t)src->n * sizeof(V) + extra).ptr;
        copy_group_layout(dst, src, extra);
        queue = src->n > 0;
        break;
    }
    case V_BUFFER:
        dst = alloc_obj_charged(V_BUFFER, src->n, 0, src->bytes);
        dst->buf = src->buf;
        src->buf = NULL;
        if (dst->region_id == 0) {
            heap_note_external(h, dst);
        } else if (h->region_depth > 0) {
            region_track_external(&h->regions[h->region_depth - 1], dst);
        }
        queue = dst->buf != NULL;
        break;
    default:
        return v;
    }
    src->flags |= OBJ_FORWARDED;
    src->link = dst;
    h->stat_promoted_bytes += dst->bytes;
    if (queue)
        vec_push_obj(&h->evac_vec, &h->evac_len, &h->evac_cap, src);
    return (V){ src->kind, .ptr = dst };
}

static void evacuate_children(LmHeap *h, uint16_t exp_id, Obj *src) {
    Obj *dst = src->link;
    if (src->kind != V_BUFFER) {
        for (int i = 0; i < src->n; i++) {
            V child = evacuate_obj(h, exp_id, src->data[i]);
            lm_init_slot(dst, i, child);
        }
        return;
    }
    Buffer *b = dst->buf;
    for (int i = 0; i < dst->n; i++) {
        V ov = b->items[i];
        V nv = evacuate_obj(h, exp_id, ov);
        b->items[i] = nv;
        lm_write_barrier_idx(dst, i, ov, nv);
    }
    for (int i = 0; i < b->buckets; i++) {
        if (b->bins[i].key.kind) {
            V nk = evacuate_obj(h, exp_id, b->bins[i].key);
            V nv = evacuate_obj(h, exp_id, b->bins[i].val);
            b->bins[i].key = nk;
            b->bins[i].val = nv;
            lm_write_barrier_idx(dst, buffer_bin_index(i), VUNIT, nk);
            lm_write_barrier_idx(dst, buffer_bin_index(i), VUNIT, nv);
        }
    }
}

static V evacuate_val(LmHeap *h, uint16_t exp_id, V v) {
    h->evac_len = 0; // an allocation failure can abandon an earlier evacuation half way
    V res = evacuate_obj(h, exp_id, v);
    while (h->evac_len > 0)
        evacuate_children(h, exp_id, h->evac_vec[--h->evac_len]);
    if (h->evac_cap > 4096) {
        free(h->evac_vec);
        h->evac_vec = NULL;
        h->evac_cap = 0;
    }
    return res;
}

static void evacuate_outer_container(LmHeap *h, uint16_t exp_id, Obj *c) {
    if (!c || c->region_id == exp_id || c->kind == 0) return;
    if (c->kind == V_BUFFER && c->buf) {
        Buffer *b = c->buf;
        for (int i = 0; i < c->n; i++) {
            V old_v = b->items[i];
            V new_v = evacuate_val(h, exp_id, old_v);
            if (new_v.ptr != old_v.ptr) {
                b->items[i] = new_v;
                lm_write_barrier_idx(c, i, old_v, new_v);
            }
        }
        for (int i = 0; i < b->buckets; i++) {
            if (b->bins[i].key.kind) {
                V ok = b->bins[i].key, ov = b->bins[i].val;
                V nk = evacuate_val(h, exp_id, ok);
                V nv = evacuate_val(h, exp_id, ov);
                if (nk.ptr != ok.ptr) { b->bins[i].key = nk; lm_write_barrier_idx(c, buffer_bin_index(i), ok, nk); }
                if (nv.ptr != ov.ptr) { b->bins[i].val = nv; lm_write_barrier_idx(c, buffer_bin_index(i), ov, nv); }
            }
        }
    } else if (obj_can_have_children(c)) {
        for (int i = 0; i < c->n; i++) {
            V old_v = c->data[i];
            V new_v = evacuate_val(h, exp_id, old_v);
            if (new_v.ptr != old_v.ptr)
                lm_init_slot(c, i, new_v);
        }
    }
}

static V pop_one_region(LmHeap *h, LmFrame *f, int slot_cut, int slot_end, V res) {
    if (h->region_depth <= 0) return res;
    // Detach expiring region onto C stack so allocations during evacuation
    // automatically land in the enclosing parent region or persistent heap!
    h->region_depth--;
    lm_region_depth = h->region_depth;
    LmRegion exp = h->regions[h->region_depth];
    memset(&h->regions[h->region_depth], 0, sizeof(LmRegion));

    if (exp.kind == LM_ALLOC_HEAP) {
        region_free_internals(h, &exp);
        return res;
    }

    LmRegion *prev_unwinding = h->unwinding_reg;
    h->unwinding_reg = &exp;

    // 1. Clear dead inner slots in the owning frame before evacuation
    LmFrame *owner = exp.frame ? exp.frame : f;
    int cut = exp.slot_cut;
    if (slot_cut >= 0 && slot_cut < cut) cut = slot_cut;
    if (owner) {
        int hi = (slot_end > cut && slot_end <= owner->count) ? slot_end : owner->count;
        if (cut >= 0 && hi > cut)
            memset(&owner->slots[cut], 0, (size_t)(hi - cut) * sizeof(V));
    }

    // 2. Evacuate return value
    res = evacuate_val(h, exp.id, res);
    if (h->inc_phase == INC_MARK)
        lm_mark(res);

    // 3. Evacuate outer slots in owning frame (0 .. cut - 1) and ancestor frames
    if (owner) {
        int lim = cut < owner->count ? cut : owner->count;
        for (int i = 0; i < lim; i++) {
            owner->slots[i] = evacuate_val(h, exp.id, owner->slots[i]);
            if (h->inc_phase == INC_MARK)
                lm_mark(owner->slots[i]);
        }
        for (LmFrame *up = owner->prev; up; up = up->prev) {
            for (int i = 0; i < up->count; i++) {
                up->slots[i] = evacuate_val(h, exp.id, up->slots[i]);
                if (h->inc_phase == INC_MARK)
                    lm_mark(up->slots[i]);
            }
        }
    }

    // 4. Evacuate any longer-lived containers (Heap or enclosing region) pointing into exp
    for (size_t i = 0; i < exp.dirty_len; i++)
        evacuate_outer_container(h, exp.id, exp.dirty_outer[i]);

    // 5. Release slabs and non-transferred externals in O(1) bulk!
    h->unwinding_reg = prev_unwinding;
    region_free_internals(h, &exp);
    return res;
}

int lm_region_mark(LmFrame *f) {
    (void)f;
    return cur_heap()->region_depth;
}

static int region_push(LmHeap *h, LmFrame *f, int kind, int64_t cap, int slot_cut) {
    if (!h->regions)
        h->regions = (LmRegion *)zalloc((LM_MAX_REGIONS + 1) * sizeof(LmRegion));
    int mark = h->region_depth;
    LmRegion *reg = &h->regions[mark];
    memset(reg, 0, sizeof(*reg));
    reg->id = (kind == LM_ALLOC_HEAP) ? 0 : next_nonzero_region_id(h);
    reg->kind = (uint8_t)kind;
    reg->frame = f;
    reg->slot_cut = slot_cut;
    reg->cap_bytes = cap;
    if (kind == LM_ALLOC_POOL)
        reg->recycle_limit = 256 * 1024;
    else if (kind == LM_ALLOC_RING)
        reg->recycle_limit = cap / 4 > 256 ? cap / 4 : (cap > 0 ? cap : 1);
    h->region_depth = mark + 1;
    lm_region_depth = h->region_depth;
    return mark;
}

static int lm_alloc_enter_raw(LmFrame *f, int kind, int64_t cap, int slot_cut) {
    LmHeap *h = cur_heap();
    if (h->region_depth >= LM_MAX_REGIONS)
        lm_fail("nested allocator scopes exceed 32 levels");
    if ((kind == LM_ALLOC_FIXED || kind == LM_ALLOC_RING) && cap <= 0)
        region_oom(h, "Fixed and Ring allocators require a positive byte capacity");
    // The first value takes the whole block, and by then it is too late to collect.
    if (cap > 0 && h->max_bytes > 0 && cap > heap_room(h) - 16)
        lm_collect();
    return region_push(h, f, kind, cap, slot_cut);
}

int lm_alloc_enter(LmFrame *f, V spec, int slot_cut) {
    int64_t cap = 0;
    int kind = lm_parse_allocator(spec, &cap);
    return lm_alloc_enter_raw(f, kind, cap, slot_cut);
}

V lm_alloc_leave(LmFrame *f, int mark, int slot_cut, int slot_end, V res) {
    LmHeap *h = cur_heap();
    while (h->region_depth > mark)
        res = pop_one_region(h, f, slot_cut, slot_end, res);
    return res;
}

int lm_enter_heap(void) {
    LmHeap *h = cur_heap();
    int depth = h->region_depth;
    if (depth == 0 || h->regions[depth - 1].kind == LM_ALLOC_HEAP)
        return depth;
    return region_push(h, lm_top, LM_ALLOC_HEAP, 0, 0);
}

void lm_leave_heap(int mark) {
    (void)lm_alloc_leave(lm_top, mark, 0, 0, VUNIT);
}

V lm_alloc_unwind(LmFrame *f, int mark, int slot_cut, int slot_end, V res) {
    return lm_alloc_leave(f, mark, slot_cut, slot_end, res);
}

void lm_unwind_tail(LmFrame *f, int keep_slots) {
    LmHeap *h = cur_heap();
    while (h->region_depth > 0 && h->regions[h->region_depth - 1].frame == f) {
        (void)pop_one_region(h, f, keep_slots, f->count, VUNIT);
    }
}

V lm_unwind_return(LmFrame *f, V v) {
    LmHeap *h = cur_heap();
    while (h->region_depth > 0 && h->regions[h->region_depth - 1].frame == f) {
        int cut = h->regions[h->region_depth - 1].slot_cut;
        v = pop_one_region(h, f, cut, f->count, v);
    }
    lm_top = f->prev;
    return v;
}

int lm_turn_begin(LmFrame *roots) {
    LmHeap *h = cur_heap();
    if (h->default_policy == LM_ALLOC_HEAP)
        return h->region_depth;
    int kind = h->default_policy;
    if (kind == LM_ALLOC_ARENA)
        kind = LM_ALLOC_TURN_ARENA;
    switch (kind) {
    case LM_ALLOC_TURN_ARENA:
    case LM_ALLOC_POOL:
    case LM_ALLOC_FIXED:
    case LM_ALLOC_RING:
        // The next state may have more parameters than this one, and all of them outlive the turn.
        return lm_alloc_enter_raw(roots, kind, h->default_cap, INT_MAX);
    default:
        return h->region_depth;
    }
}

void lm_turn_end(LmFrame *roots, int mark) {
    LmHeap *h = cur_heap();
    if (h->region_depth > mark)
        (void)lm_alloc_leave(roots, mark, roots ? roots->count : 0, roots ? roots->count : 0, VUNIT);
}

#ifndef INSTAR_TOOL
static const char *allocator_kind_name(int kind) {
    switch (kind) {
    case LM_ALLOC_ARENA: return "Arena";
    case LM_ALLOC_POOL: return "Pool";
    case LM_ALLOC_FIXED: return "Fixed";
    case LM_ALLOC_RING: return "Ring";
    case LM_ALLOC_TURN_ARENA: return "TurnArena";
    default: return "Heap";
    }
}

V B_Alloc_current(void) {
    LmHeap *h = cur_heap();
    if (h->region_depth > 0) {
        LmRegion *r = &h->regions[h->region_depth - 1];
        if (r->kind == LM_ALLOC_FIXED) { V c = vi(r->cap_bytes); return tag("Fixed", 1, &c); }
        if (r->kind == LM_ALLOC_RING) { V c = vi(r->cap_bytes); return tag("Ring", 1, &c); }
        return tag(allocator_kind_name(r->kind), 0, NULL);
    }
    if (h->default_policy == LM_ALLOC_FIXED) { V c = vi(h->default_cap); return tag("Fixed", 1, &c); }
    if (h->default_policy == LM_ALLOC_RING) { V c = vi(h->default_cap); return tag("Ring", 1, &c); }
    return tag(allocator_kind_name(h->default_policy), 0, NULL);
}

V B_Alloc_stats(void) {
    LmHeap *h = cur_heap();
    int kind = (h->region_depth > 0) ? h->regions[h->region_depth - 1].kind : h->default_policy;
    const char *k[8] = {
        "allocator", "live_bytes", "nursery_bytes", "old_bytes",
        "region_bytes", "minor_gcs", "major_slices", "promoted_bytes"
    };
    V vals[8] = {
        vs(allocator_kind_name(kind)),
        vi((int64_t)h->live_bytes),
        vi((int64_t)h->young_bytes),
        vi((int64_t)h->old_bytes),
        vi((int64_t)h->region_bytes),
        vi(h->stat_minor_gcs),
        vi(h->stat_major_slices),
        vi(h->stat_promoted_bytes),
    };
    return record("AllocStats", 8, k, vals, VUNIT);
}
#endif
