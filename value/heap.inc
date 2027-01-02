// Per-actor generational + incremental non-moving heap, segregated size-class
// pages, and zero-copy atomic-refcounted immutable binaries (>= 64 B).

#define LM_BLOB_THRESHOLD 64
#define LM_PAGE_BYTES 65536U
#define LM_PAGE_MASK (~(uintptr_t)(LM_PAGE_BYTES - 1U))
#define LM_PAGE_CACHE_MAX 64 // Hard cap: 64 * 64 KiB = 4 MiB thread-local page cache
#define LM_SIZE_CLASSES 9
#define LM_TINY_ACTOR_WARMUP 32
#define LM_DEFAULT_NURSERY_LIMIT (256U * 1024U)
#define LM_DEFAULT_OLD_LIMIT (1024U * 1024U)
#define LM_INC_MARK_BUDGET 4096
#define LM_INC_SWEEP_PAGES 2
#define LM_INC_SWEEP_LARGE 256
#define LM_MAX_REGIONS 32

static const uint16_t LM_CLASS_BYTES[LM_SIZE_CLASSES] = {
    48, 64, 96, 128, 192, 256, 384, 512,
    640 // a full map node: 33 slots of 16 bytes and the header
};

typedef struct {
    _Atomic uint32_t rc;
    uint32_t cap;
    uint8_t bytes[];
} ArcBlob;

enum {
    OBJ_MARKED      = 1 << 0,
    OBJ_OLD         = 1 << 1,
    OBJ_REMEMBERED  = 1 << 2,
    OBJ_BLOB        = 1 << 3,
    OBJ_FORWARDED   = 1 << 4,
    OBJ_DIRTY_REG   = 1 << 5,
    OBJ_MINOR_MARK  = 1 << 6,
    OBJ_STATIC_RECORD = 1 << 7,
};

struct Obj {
    Obj *link;          // 8 B: free-list / large-list next / region forwarding ptr
    union {
        const char *label;
        const LmRecordLayout *layout;
        InstarFn fn;
        LmVtable vtable;
        void *ptr;
        Buffer *buf;
        ArcBlob *blob;
    };                  // 8 B
    int32_t n;          // 4 B: element count or logical byte length
    uint32_t bytes;     // 4 B: total charged byte footprint (or physical size when kind == 0 & class == 0xFF)
    uint16_t arity;     // 2 B: closure arity or resource subkind
    uint8_t kind;       // 1 B: V_STRING .. V_DYN (0 = free slot)
    uint8_t flags;      // 1 B: OBJ_* bitmask
    uint16_t region_id; // 2 B: 0 = persistent LmHeap, >0 = active LmRegion id
    uint8_t size_class; // 1 B: 0..8 = 64 KiB page class, 0xFF = standalone/bump
    uint8_t pad_byte;   // 1 B: absorbed remainder (< 48 B) on split large_free region blocks
    V data[];           // offset 32 (16-byte aligned)
};

_Static_assert(sizeof(Obj) == 32, "Obj header must stay 32 bytes (16-byte aligned)");
_Static_assert(offsetof(Obj, n) == offsetof(LmItems, n), "value.h reads the length here");
_Static_assert(offsetof(Obj, data) == offsetof(LmItems, items), "value.h reads the items here");
_Static_assert(offsetof(Obj, label) == offsetof(LmItems, info), "value.h reads a variant's name here");

static size_t record_key_bytes(const Obj *o) {
    return o->kind == V_RECORD && !(o->flags & OBJ_STATIC_RECORD)
        ? (size_t)o->n * sizeof(char *) : 0;
}

static void copy_group_layout(Obj *dst, const Obj *src, size_t key_bytes) {
    if (src->kind == V_FN) {
        dst->fn = src->fn;
        dst->arity = src->arity;
    } else if (src->kind == V_DYN) {
        dst->vtable = src->vtable;
    } else if (src->flags & OBJ_STATIC_RECORD) {
        dst->layout = src->layout;
        dst->flags |= OBJ_STATIC_RECORD;
    } else if (src->kind != V_REF) {
        dst->label = src->label;
        if (key_bytes > 0)
            memcpy(dst->data + src->n, src->data + src->n, key_bytes);
    }
}

typedef struct LmLargeHdr {
    LmHeap *heap;
    struct LmLargeHdr *next;
    int32_t dirty_lo;
    int32_t dirty_hi;
    uint64_t pad64;
} LmLargeHdr;

_Static_assert(sizeof(LmLargeHdr) == 32, "LmLargeHdr must stay 32 bytes (16-byte aligned)");

typedef struct LmOldPage {
    LmHeap *heap;
    struct LmOldPage *next;
    uint16_t slot_size;
    uint16_t cap_slots;
    uint16_t bump_idx;
    uint16_t ext_count;
    uint8_t class_idx;
    uint8_t pad8[3];
    uint32_t sweep_cycle;
    _Alignas(16) uint8_t data[];
} LmOldPage;

typedef struct LmSlab {
    struct LmSlab *next;
    size_t cap;
    size_t used;
    bool is_page64k;
    _Alignas(16) uint8_t mem[];
} LmSlab;

typedef struct LmRegion {
    uint16_t id;
    uint8_t kind; // LM_ALLOC_*
    LmFrame *frame;
    int slot_cut;
    int64_t cap_bytes;
    int64_t used_bytes;
    int64_t recycle_limit;
    int64_t alloc_since_recycle;
    size_t last_head_used;
    LmSlab *slabs;
    // For LM_ALLOC_POOL / LM_ALLOC_RING free-list recycling inside region
    Obj *free_bins[LM_SIZE_CLASSES];
    Obj *large_free;
    // External payloads (ArcBlob / V_BUFFER) created inside region
    Obj **ext_objs;
    size_t ext_len, ext_cap;
    // Outer containers (persistent Heap or enclosing region) pointing into this region
    Obj **dirty_outer;
    size_t dirty_len, dirty_cap;
    Obj **dirty_set;
    size_t dirty_set_cap;
} LmRegion;

typedef struct {
    Obj *obj;
    int32_t cursor;
} LmGray;

enum {
    INC_IDLE = 0,
    INC_MARK = 1,
    INC_SWEEP = 2,
};

struct LmHeap {
    int default_policy;
    int64_t default_cap;
    int64_t max_bytes;      // 0 = unlimited
    void *owner;            // the actor that lives here, while it runs. It pays for what is taken
    size_t live_bytes;      // young_bytes + old_bytes + region_bytes
    size_t young_bytes;
    size_t old_bytes;
    size_t old_debt_bytes;
    size_t region_bytes;
    size_t nursery_limit;   // 0 = the next poll makes room, see heap_room
    size_t old_limit;
    uint64_t alloc_seq;
    uint16_t next_region_id;

    // Segregated 64 KiB pages for persistent heap objects (<= 640 B)
    LmOldPage *old_pages;
    LmOldPage *active_page[LM_SIZE_CLASSES];
    Obj *free_list[LM_SIZE_CLASSES];
    LmLargeHdr *old_large;

    // Non-moving Young Nursery pointer vector
    Obj **young_vec;
    size_t young_len, young_cap;
    size_t young_ext_count;
    size_t young_large_count;

    // Dedicated worklist for minor / region collection (uses OBJ_MINOR_MARK)
    Obj **minor_vec;
    size_t minor_len, minor_cap;

    // Region containers already copied out whose children still have to follow
    Obj **evac_vec;
    size_t evac_len, evac_cap;

    // Remembered set of Old mutable objects pointing to Young objects
    Obj **rem_vec;
    size_t rem_len, rem_cap;

    // Incremental Tri-Color Major Collector state (uses OBJ_MARKED)
    int inc_phase;
    uint32_t sweep_cycle;
    bool mark_young_only;
    bool inc_roots_rechecked;
    LmGray *gray_vec;
    size_t gray_len, gray_cap;
    Obj **reg_marked_vec;
    size_t reg_marked_len, reg_marked_cap;
    LmOldPage *sweep_pages;
    LmLargeHdr *sweep_large;

    // Lexical / turn ambient allocator region stack (allocated lazily on first with-block)
    int region_depth;
    LmRegion *regions; // LM_MAX_REGIONS + 1 slots when non-NULL (one spare for lm_enter_heap)
    LmRegion *unwinding_reg;
    bool out_of_memory; // the owner is already exiting for this

    // Incremental exit reaping state
    bool reap_started;
    uint16_t reap_slot_cursor;
    LmHeap *reap_next;

    // Metrics
    int64_t stat_minor_gcs;
    int64_t stat_major_slices;
    int64_t stat_promoted_bytes;

    // Only for a heap with a limit
    int64_t outside_bytes;  // counts against max_bytes, but is not in this heap
    int64_t kept_bytes;     // what counted against max_bytes when the last whole collection ended
};

static _Thread_local LmHeap g_root_heap_storage;
static _Thread_local bool g_root_heap_inited = false;

// Bounded thread-local cache of 64 KiB aligned pages (max 4 MiB per thread, scaled across workers)
static _Thread_local void *tl_page_cache[LM_PAGE_CACHE_MAX];
static _Thread_local int tl_page_cache_len = 0;
static _Thread_local int tl_page_cache_cap = LM_PAGE_CACHE_MAX;

static void page64k_release(void *p) {
#ifdef __APPLE__
    mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)p, LM_PAGE_BYTES);
#else
    free(p);
#endif
}

void lm_set_thread_page_cache_cap(int cap) {
    if (cap < 0) cap = 0;
    if (cap > LM_PAGE_CACHE_MAX) cap = LM_PAGE_CACHE_MAX;
    tl_page_cache_cap = cap;
    while (tl_page_cache_len > tl_page_cache_cap)
        page64k_release(tl_page_cache[--tl_page_cache_len]);
}

static void *page64k_alloc(void) {
    if (tl_page_cache_len > 0)
        return tl_page_cache[--tl_page_cache_len];
#ifdef __APPLE__
    // Map the aligned page directly. Darwin malloc can leave a freed aligned
    // block resident alongside unrelated small allocations in the same span.
    mach_vm_address_t address = 0;
    if (mach_vm_map(mach_task_self(), &address, LM_PAGE_BYTES, LM_PAGE_BYTES - 1U,
                    VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_DEFAULT) != KERN_SUCCESS)
        lm_oom();
    return (void *)(uintptr_t)address;
#else
    void *p = NULL;
    if (posix_memalign(&p, LM_PAGE_BYTES, LM_PAGE_BYTES) != 0 || !p)
        lm_oom();
    return p;
#endif
}

static void page64k_free(void *p) {
    if (!p) return;
    if (tl_page_cache_len < tl_page_cache_cap) {
        tl_page_cache[tl_page_cache_len++] = p;
        return;
    }
    page64k_release(p);
}

static void page64k_cache_drain(void) {
    while (tl_page_cache_len > 0)
        page64k_release(tl_page_cache[--tl_page_cache_len]);
}

static inline ArcBlob *blob_new(size_t n, const void *src) {
    ArcBlob *b = (ArcBlob *)malloc(sizeof(ArcBlob) + n + 1);
    if (!b)
        lm_oom();
    atomic_init(&b->rc, 1U);
    b->cap = (uint32_t)n;
    if (src && n) {
        memcpy(b->bytes, src, n);
        b->bytes[n] = 0;
    } else {
        memset(b->bytes, 0, n + 1);
    }
    return b;
}

static inline ArcBlob *blob_retain(ArcBlob *b) {
    if (b)
        atomic_fetch_add_explicit(&b->rc, 1U, memory_order_relaxed);
    return b;
}

static inline void blob_release(ArcBlob *b) {
    if (!b) return;
    if (atomic_fetch_sub_explicit(&b->rc, 1U, memory_order_acq_rel) == 1U)
        free(b);
}

static inline void buffer_free_raw(Buffer *buf) {
    if (!buf) return;
    free(buf->spans);
    free(buf->dirty_bin_words);
    free(buf->bins);
    free(buf->items);
    free(buf);
}

static inline void heap_note_external(LmHeap *h, Obj *o) {
    if (!h || !o || o->region_id != 0) return;
    if (!(o->flags & OBJ_OLD))
        h->young_ext_count++;
    if (o->size_class < LM_SIZE_CLASSES) {
        LmOldPage *pg = (LmOldPage *)((uintptr_t)o & LM_PAGE_MASK);
        pg->ext_count++;
    }
}

#ifndef INSTAR_TOOL
typedef struct {
    _Atomic unsigned refs;
    uint64_t owner;
    // Only the owning actor can read or clear this pointer.
    Obj *target;
} LmWeakRef;

static void resource_retain(int kind, void *ptr) {
    if (kind == RT_RES_TABLE) rt_table_retain(ptr);
    else if (kind == RT_RES_WEAK_REF)
        atomic_fetch_add_explicit(&((LmWeakRef *)ptr)->refs, 1, memory_order_relaxed);
}

static void weak_ref_release(LmWeakRef *weak) {
    if (atomic_fetch_sub_explicit(&weak->refs, 1, memory_order_acq_rel) == 1) free(weak);
}

static bool retained_resource(const Obj *o) {
    return o->kind == V_RESOURCE && o->ptr && (o->arity == RT_RES_TABLE || o->arity == RT_RES_WEAK_REF);
}
#endif

static inline void release_obj_externals(Obj *o) {
    bool had_ext = false;
    if (o->flags & OBJ_BLOB) {
        blob_release(o->blob);
        o->blob = NULL;
        o->flags &= (uint8_t)~OBJ_BLOB;
        had_ext = true;
    } else if (o->kind == V_BUFFER && o->buf) {
        buffer_free_raw(o->buf);
        o->buf = NULL;
        had_ext = true;
#ifndef INSTAR_TOOL
    } else if (retained_resource(o)) {
        if (o->arity == RT_RES_TABLE) rt_table_release(o->ptr);
        else weak_ref_release(o->ptr);
        o->ptr = NULL;
        had_ext = true;
    } else if (o->kind == V_REF && o->ptr) {
        LmWeakRef *weak = o->ptr;
        weak->target = NULL;
        weak_ref_release(weak);
        o->ptr = NULL;
        had_ext = true;
#endif
    }
    if (had_ext && o->region_id == 0 && o->size_class < LM_SIZE_CLASSES) {
        LmOldPage *pg = (LmOldPage *)((uintptr_t)o & LM_PAGE_MASK);
        if (pg->ext_count > 0)
            pg->ext_count--;
    }
}

static inline int size_to_class(size_t total) {
    if (total > 512) return total <= 640 ? 8 : -1;
    if (total <= 64) return total <= 48 ? 0 : 1;
    if (total <= 128) return total <= 96 ? 2 : 3;
    if (total <= 256) return total <= 192 ? 4 : 5;
    return total <= 384 ? 6 : 7;
}

static inline LmLargeHdr *large_hdr(Obj *o) {
    return ((LmLargeHdr *)o) - 1;
}

static inline Obj *hdr_obj(LmLargeHdr *h) {
    return (Obj *)(h + 1);
}

static inline LmHeap *obj_owner_heap(Obj *o) {
    if (o->size_class < LM_SIZE_CLASSES) {
        LmOldPage *pg = (LmOldPage *)((uintptr_t)o & LM_PAGE_MASK);
        return pg->heap;
    }
    return large_hdr(o)->heap;
}

// An allocation that passes max_bytes ends the actor, garbage or not, because nothing can be
// collected in the middle of one. So a heap with a limit makes room at a poll, once it took as much
// since the last collection as it has left. Both are worked out each time. What fills the rest, such
// as queued messages or a block, can come and go between two collections.
static inline int64_t heap_room(const LmHeap *h) {
    return h->max_bytes - h->outside_bytes - (int64_t)h->live_bytes;
}

// All of it counts, also what an Arena, a block or a message took. A collection does not give that
// back, but it leaves less room for the garbage that is there. What is gone again never counts.
static inline int64_t heap_growth(LmHeap *h) {
    int64_t held = (int64_t)h->live_bytes + h->outside_bytes;
    if (h->kept_bytes > held) h->kept_bytes = held;
    return held - h->kept_bytes;
}

// The most that a collection could free. An Arena, Fixed or Ring gives nothing back before it ends.
static int64_t heap_collectable(const LmHeap *h) {
    int64_t bytes = (int64_t)(h->young_bytes + h->old_bytes);
    for (int i = 0; i < h->region_depth; i++)
        if (h->regions[i].kind == LM_ALLOC_POOL) bytes += h->regions[i].used_bytes;
    return bytes;
}

// Called whenever a heap with a limit takes or gives back memory, so that the others pay nothing
// for this. A collection that could not even free a quarter of the room can wait.
void lm_heap_charged(LmHeap *h) {
    int64_t room = heap_room(h);
    if (room < 0 || (heap_growth(h) >= room && heap_collectable(h) >= room / 4)) h->nursery_limit = 0;
}

void lm_heap_count_outside(LmHeap *h, int64_t bytes) {
    if (h) h->outside_bytes += bytes;
}

// The next poll starts a collection that goes in slices. Tests use it to look at single slices.
void lm_heap_collect_soon(LmHeap *h) { h->old_limit = h->old_bytes; }

static void heap_init_defaults(LmHeap *h, int policy, int64_t max_bytes) {
    memset(h, 0, sizeof(*h));
    h->default_policy = policy;
    h->default_cap = 0;
    h->next_region_id = 1;
    h->max_bytes = max_bytes;
    h->nursery_limit = LM_DEFAULT_NURSERY_LIMIT;
    h->old_limit = LM_DEFAULT_OLD_LIMIT;
}

void lm_heap_set_policy(LmHeap *h, int policy, int64_t policy_cap) {
    if (!h) return;
    h->default_policy = policy;
    h->default_cap = policy_cap;
}

// No actor gets here, so it stays out of every function that asks for the heap.
__attribute__((noinline)) LmHeap *lm_root_heap(void) {
    if (!g_root_heap_inited) {
        heap_init_defaults(&g_root_heap_storage, LM_ALLOC_HEAP, 0);
        g_root_heap_inited = true;
    }
    return &g_root_heap_storage;
}

static inline LmHeap *cur_heap(void) {
    return lm_thread.heap ? lm_thread.heap : lm_root_heap();
}

LmHeap *lm_get_heap(void) {
    return cur_heap();
}

LmHeap *lm_set_heap(LmHeap *h) {
    LmHeap *prev = lm_thread.heap;
    lm_thread.heap = h;
    lm_region_depth = h ? h->region_depth : (g_root_heap_inited ? g_root_heap_storage.region_depth : 0);
    return prev;
}

int64_t lm_heap_live_bytes(const LmHeap *h) {
    return h ? (int64_t)h->live_bytes : 0;
}

size_t lm_heap_struct_size(void) {
    return sizeof(LmHeap);
}

LmHeap *lm_heap_new(int policy, int64_t max_bytes) {
    LmHeap *h = (LmHeap *)malloc(sizeof(LmHeap));
    if (!h)
        lm_oom();
    heap_init_defaults(h, policy, max_bytes);
    return h;
}

LmHeap **lm_heap_reap_next_ptr(LmHeap *h) {
    return &h->reap_next;
}

// The runtime tells a heap when its actor starts and stops to run. So a message that is copied to
// an actor that waits, or to a heap on its way to one, is not charged here.
void lm_heap_set_owner(LmHeap *h, void *actor) {
    if (h) h->owner = actor;
}

static inline void sync_actor_bytes(LmHeap *h, int64_t delta) {
#ifndef INSTAR_TOOL
    if (h->owner && delta != 0)
        rt_charge_actor(h->owner, delta);
#else
    (void)h;
    (void)delta;
#endif
}

static void vec_push_obj(Obj ***vec, size_t *len, size_t *cap, Obj *o) {
    if (*len == *cap) {
        size_t ncap = *cap ? (*cap * 2U) : 64U;
        Obj **nv = (Obj **)realloc(*vec, ncap * sizeof(Obj *));
        if (!nv)
            lm_oom();
        *vec = nv;
        *cap = ncap;
    }
    (*vec)[(*len)++] = o;
}

static void vec_push_gray(LmGray **vec, size_t *len, size_t *cap, LmGray g) {
    if (*len == *cap) {
        size_t ncap = *cap ? (*cap * 2U) : 64U;
        LmGray *nv = (LmGray *)realloc(*vec, ncap * sizeof(LmGray));
        if (!nv)
            lm_oom();
        *vec = nv;
        *cap = ncap;
    }
    (*vec)[(*len)++] = g;
}

static Obj *heap_alloc_persistent_slot(LmHeap *h, size_t total, uint8_t *cls_out) {
    int cls = (h->alloc_seq++ >= LM_TINY_ACTOR_WARMUP) ? size_to_class(total) : -1;
    if (cls >= 0) {
        *cls_out = (uint8_t)cls;
        if (h->free_list[cls]) {
            Obj *o = h->free_list[cls];
            h->free_list[cls] = o->link;
            return o;
        }
        LmOldPage *pg = h->active_page[cls];
        if (!pg || pg->bump_idx >= pg->cap_slots) {
            pg = (LmOldPage *)page64k_alloc();
            pg->heap = h;
            pg->next = h->old_pages;
            pg->slot_size = LM_CLASS_BYTES[cls];
            size_t avail = LM_PAGE_BYTES - offsetof(LmOldPage, data);
            pg->cap_slots = (uint16_t)(avail / pg->slot_size);
            pg->bump_idx = 0;
            pg->ext_count = 0;
            pg->sweep_cycle = h->sweep_cycle;
            pg->class_idx = (uint8_t)cls;
            pg->pad8[0] = 0;
            h->old_pages = pg;
            h->active_page[cls] = pg;
        }
        uint8_t *slot = pg->data + (size_t)pg->bump_idx * pg->slot_size;
        pg->bump_idx++;
        return (Obj *)slot;
    }
    *cls_out = 0xFF;
    LmLargeHdr *lh = (LmLargeHdr *)malloc(sizeof(LmLargeHdr) + total);
    if (!lh)
        lm_oom();
    lh->heap = h;
    lh->next = NULL;
    lh->dirty_lo = INT32_MAX;
    lh->dirty_hi = 0;
    lh->pad64 = 0;
    return hdr_obj(lh);
}

// Forward declarations for region allocator & collector helpers
static Obj *region_alloc_obj(LmHeap *h, LmRegion *reg, size_t total, size_t charged);
static void region_destroy_all(LmHeap *h);
static void region_scan_old_dirty_outer(LmHeap *h);
static void region_prune_dead_dirty_outer(LmHeap *h, bool major_sweep);

static inline bool obj_can_have_children(const Obj *o) {
    return (o->kind >= V_TAG && o->kind <= V_FN) || o->kind == V_BUFFER ||
           o->kind == V_MAP || o->kind == V_TUPLE || o->kind == V_REF || o->kind == V_DYN;
}

static void gray_push(LmHeap *h, Obj *o) {
    if (o->flags & OBJ_MARKED) return;
    o->flags |= OBJ_MARKED;
    if (o->region_id != 0)
        vec_push_obj(&h->reg_marked_vec, &h->reg_marked_len, &h->reg_marked_cap, o);
    if (obj_can_have_children(o))
        vec_push_gray(&h->gray_vec, &h->gray_len, &h->gray_cap, (LmGray){ o, 0 });
}

static void clear_region_major_marks(LmHeap *h) {
    for (size_t i = 0; i < h->reg_marked_len; i++)
        h->reg_marked_vec[i]->flags &= (uint8_t)~OBJ_MARKED;
    h->reg_marked_len = 0;
    if (h->reg_marked_cap > 4096U) {
        free(h->reg_marked_vec);
        h->reg_marked_vec = NULL;
        h->reg_marked_cap = 0;
    }
}

static void minor_push(LmHeap *h, Obj *o) {
    if (o->flags & OBJ_MINOR_MARK) return;
    o->flags |= OBJ_MINOR_MARK;
    vec_push_obj(&h->minor_vec, &h->minor_len, &h->minor_cap, o);
}

static _Thread_local LmHeap *g_marking_heap = NULL;

static inline void mark_in(LmHeap *h, V v) {
    if (!lm_is_managed(v) || !v.ptr) return;
    Obj *o = (Obj *)v.ptr;
    if (h->mark_young_only) {
        if (o->region_id != 0) {
            minor_push(h, o);
            return;
        }
        if (o->flags & OBJ_OLD)
            return;
        // The nursery sweep can promote a leaf from its mark alone. Region objects still
        // use the worklist so the collector can clear their temporary marks.
        if (obj_can_have_children(o))
            minor_push(h, o);
        else
            o->flags |= OBJ_MINOR_MARK;
        return;
    }
    if (o->region_id != 0) {
        if (obj_can_have_children(o))
            gray_push(h, o);
        return;
    }
    // Incremental major mark only queues Old-gen objects; live Young objects are
    // promoted and queued by collect_minor before transition to INC_SWEEP.
    if (!(o->flags & OBJ_OLD))
        return;
    gray_push(h, o);
}

static LmHeap *marking_heap(void) { return g_marking_heap ? g_marking_heap : cur_heap(); }
void lm_mark(V v) { mark_in(marking_heap(), v); }

void lm_mark_stack(LmFrame *f) {
    LmHeap *h = marking_heap();
    for (; f; f = f->prev)
        for (int i = 0; i < f->count; i++)
            mark_in(h, f->slots[i]);
}

static void scan_buffer_bins(LmHeap *h, const Buffer *b, int lo, int hi) {
    if (hi > b->buckets) hi = b->buckets;
    for (int i = lo; i < hi; i++) {
        mark_in(h, b->bins[i].key);
        mark_in(h, b->bins[i].val);
    }
}

static void scan_obj_children(LmHeap *h, Obj *p) {
    switch (p->kind) {
    case V_TAG:
    case V_LIST:
    case V_TUPLE:
    case V_REF:
    case V_DYN:
    case V_RECORD:
    case V_FN:
    case V_MAP:
        for (int i = 0; i < p->n; i++)
            mark_in(h, p->data[i]);
        break;
    case V_BUFFER:
        if (p->buf) {
            Buffer *b = p->buf;
            for (int i = 0; i < p->n; i++)
                mark_in(h, b->items[i]);
            scan_buffer_bins(h, b, 0, b->buckets);
        }
        break;
    default:
        break;
    }
}

// Bounded child-edge scanner for incremental major mark: scans at most max_edges
// slots starting at *cursor, advancing *cursor in place or setting *cursor = -1 when done.
// A gray entry costs at least one unit even if it has no child edges.
// For V_BUFFER, cursor >= 0 indexes b->items[cursor], while cursor <= -2 indexes
// b->bins[-(cursor + 2)] so push/truncate changes to p->n never shift bin indices!
static size_t scan_obj_children_sliced(LmHeap *h, Obj *p, int32_t *cursor, size_t max_edges) {
    int32_t cur = *cursor;
    if (cur == -1) return 0;
    if (__builtin_expect(p->kind == 0, 0))
        lm_fail("gc invariant: dead object on major gray stack");
    switch (p->kind) {
    case V_TAG:
    case V_LIST:
    case V_TUPLE:
    case V_REF:
    case V_DYN:
    case V_RECORD:
    case V_FN:
    case V_MAP: {
        int32_t total = p->n;
        if (cur < 0 || cur >= total) {
            *cursor = -1;
            return 1;
        }
        size_t rem = (size_t)(total - cur);
        size_t take = rem > max_edges ? max_edges : rem;
        int32_t end = cur + (int32_t)take;
        for (int32_t i = cur; i < end; i++)
            mark_in(h, p->data[i]);
        *cursor = (end >= total) ? -1 : end;
        return take > 0 ? take : 1;
    }
    case V_BUFFER: {
        if (!p->buf) {
            *cursor = -1;
            return 1;
        }
        Buffer *b = p->buf;
        size_t edges = 0;
        if (cur >= 0) {
            while (cur < p->n && edges < max_edges) {
                mark_in(h, b->items[cur++]);
                edges++;
            }
            if (cur < p->n) {
                *cursor = cur;
                return edges > 0 ? edges : 1;
            }
            cur = -2; // transition to bin_idx = 0
        }
        int32_t bi = -(cur + 2);
        while (bi < b->buckets && edges < max_edges) {
            mark_in(h, b->bins[bi].key);
            mark_in(h, b->bins[bi].val);
            bi++;
            edges++;
        }
        *cursor = (bi >= b->buckets) ? -1 : -(bi + 2);
        return edges > 0 ? edges : 1;
    }
    default:
        *cursor = -1;
        return 1;
    }
}

static void mark_actor_or_root_roots(LmHeap *h) {
    lm_mark_stack(lm_top);
#ifndef INSTAR_TOOL
    if (h == &g_root_heap_storage)
        rt_roots();
    else
        rt_current_roots();
#else
    (void)h;
#endif
}

static inline void heap_add_old_bytes(LmHeap *h, size_t added) {
    if (added == 0)
        return;
    h->old_bytes += added;
    if (h->inc_phase != INC_IDLE || h->old_bytes >= h->old_limit)
        h->old_debt_bytes += added;
}

static void clear_buffer_dirty(Buffer *b) {
    b->dirty_items_lo = b->dirty_items_hi = 0;
    b->dirty_bins_all = false;
    while (b->dirty_bin_head) {
        BufferCardWord *word = &b->dirty_bin_words[b->dirty_bin_head - 1];
        b->dirty_bin_head = word->next;
        word->bits = 0;
    }
}

static void scan_buffer_dirty(LmHeap *h, Obj *o) {
    Buffer *b = o->buf;
    for (int i = b->dirty_items_lo; i < b->dirty_items_hi; i++)
        mark_in(h, b->items[i]);
    if (b->dirty_bins_all) {
        scan_buffer_bins(h, b, 0, b->buckets);
    } else {
        for (int head = b->dirty_bin_head; head; ) {
            const BufferCardWord *word = &b->dirty_bin_words[head - 1];
            for (uint64_t bits = word->bits; bits; bits &= bits - 1) {
                int lo = (head - 1) * BUFFER_CARD_WORD_BINS
                         + __builtin_ctzll(bits) * BUFFER_CARD_BINS;
                scan_buffer_bins(h, b, lo, lo + BUFFER_CARD_BINS);
            }
            head = word->next;
        }
    }
    clear_buffer_dirty(b);
}

static void clear_remembered(LmHeap *h) {
    for (size_t i = 0; i < h->rem_len; i++) {
        Obj *o = h->rem_vec[i];
        o->flags &= (uint8_t)~OBJ_REMEMBERED;
        if (o->kind == V_BUFFER) {
            clear_buffer_dirty(o->buf);
        } else if (o->size_class == 0xFF) {
            LmLargeHdr *lh = large_hdr(o);
            lh->dirty_lo = INT32_MAX;
            lh->dirty_hi = 0;
        }
    }
    h->rem_len = 0;
}

// Fast non-moving Generational Minor GC: marks only Young objects reachable
// from the current actor's stack, mailbox/runtime roots, and remembered set.
static void collect_minor(LmHeap *h) {
    if (h->young_len == 0) {
        clear_remembered(h);
        return;
    }

    LmHeap *prev_marking = g_marking_heap;
    g_marking_heap = h;
    h->mark_young_only = true;
    h->minor_len = 0;

    mark_actor_or_root_roots(h);
    region_scan_old_dirty_outer(h);

    // Scan remembered Old mutable containers (using dirty [lo, hi) range on large arrays!)
    for (size_t i = 0; i < h->rem_len; i++) {
        Obj *ro = h->rem_vec[i];
        ro->flags &= (uint8_t)~OBJ_REMEMBERED;
        if (ro->kind == V_BUFFER) {
            scan_buffer_dirty(h, ro);
        } else if (ro->size_class == 0xFF) {
            LmLargeHdr *lh = large_hdr(ro);
            int32_t lo = lh->dirty_lo < 0 ? 0 : lh->dirty_lo;
            int32_t hi = lh->dirty_hi > ro->n ? ro->n : lh->dirty_hi;
            lh->dirty_lo = INT32_MAX;
            lh->dirty_hi = 0;
            for (int32_t k = lo; k < hi; k++)
                mark_in(h, ro->data[k]);
        } else {
            scan_obj_children(h, ro);
        }
    }
    h->rem_len = 0;

    // Drain minor worklist (tracks temporary region traversal objs after young objs)
    Obj **reg_touched = NULL;
    size_t reg_tlen = 0, reg_tcap = 0;
    while (h->minor_len > 0) {
        Obj *p = h->minor_vec[--h->minor_len];
        scan_obj_children(h, p);
        if (p->region_id != 0)
            vec_push_obj(&reg_touched, &reg_tlen, &reg_tcap, p);
    }
    for (size_t i = 0; i < reg_tlen; i++)
        reg_touched[i]->flags &= (uint8_t)~OBJ_MINOR_MARK;
    free(reg_touched);

    h->mark_young_only = false;
    g_marking_heap = prev_marking;

    // Prune any dead Young outer containers from active region dirty_outer sets before freeing them
    if (h->region_depth > 0)
        region_prune_dead_dirty_outer(h, false);

    // Sweep flat young_vec in L1 cache: promote survivors in-place, recycle dead slots!
    size_t freed_bytes = 0;
    size_t promoted_bytes = 0;
    bool keep_black = (h->inc_phase == INC_MARK);

    for (size_t i = 0; i < h->young_len; i++) {
        Obj *o = h->young_vec[i];
        if (o->flags & OBJ_MINOR_MARK) {
            o->flags &= (uint8_t)~OBJ_MINOR_MARK;
            o->flags |= OBJ_OLD;
            if (o->size_class == 0xFF) {
                LmLargeHdr *lh = large_hdr(o);
                lh->dirty_lo = INT32_MAX;
                lh->dirty_hi = 0;
                lh->next = h->old_large;
                h->old_large = lh;
            }
            if (keep_black) {
                if (!(o->flags & OBJ_MARKED)) {
                    o->flags |= OBJ_MARKED;
                    if (obj_can_have_children(o) &&
                        (o->n > 0 || (o->kind == V_BUFFER && o->buf && o->buf->used > 0)))
                        vec_push_gray(&h->gray_vec, &h->gray_len, &h->gray_cap, (LmGray){ o, 0 });
                }
            }
            promoted_bytes += o->bytes;
        } else {
            freed_bytes += o->bytes;
            release_obj_externals(o);
            o->kind = 0;
            o->flags = 0;
            if (o->size_class < LM_SIZE_CLASSES) {
                uint8_t cls = o->size_class;
                o->link = h->free_list[cls];
                h->free_list[cls] = o;
            } else {
                free(large_hdr(o));
            }
        }
    }

    h->young_len = 0;
    h->young_bytes = 0;
    h->young_ext_count = 0;
    h->young_large_count = 0;
    heap_add_old_bytes(h, promoted_bytes);
    if (h->live_bytes >= freed_bytes) h->live_bytes -= freed_bytes;
    else h->live_bytes = 0;
    h->stat_minor_gcs++;
    h->stat_promoted_bytes += (int64_t)promoted_bytes;
    if (freed_bytes > 0)
        sync_actor_bytes(h, -(int64_t)freed_bytes);
}

static void inc_begin_mark(LmHeap *h) {
    // Drain nursery first so Old-Gen mark works over a clean Old-only object set
    collect_minor(h);
    h->inc_phase = INC_MARK;
    h->inc_roots_rechecked = false;
    h->gray_len = 0;
    LmHeap *prev = g_marking_heap;
    g_marking_heap = h;
    h->mark_young_only = false;
    mark_actor_or_root_roots(h);
    g_marking_heap = prev;
    h->stat_major_slices++;
}

static bool inc_transition_to_sweep(LmHeap *h, size_t edge_budget, size_t *edges_out) {
    // 1. Collect nursery so zero unmarked Young objects sit on old_pages
    collect_minor(h);
    // 2. Final root re-mark for any stack/mailbox changes since INC_MARK began
    LmHeap *prev = g_marking_heap;
    g_marking_heap = h;
    h->mark_young_only = false;
    mark_actor_or_root_roots(h);

    size_t edges = 0;
    while (h->gray_len > 0 && edges < edge_budget) {
        LmGray cur_g = h->gray_vec[--h->gray_len];
        Obj *p = cur_g.obj;
        edges += scan_obj_children_sliced(h, p, &cur_g.cursor, edge_budget - edges);
        if (cur_g.cursor != -1)
            vec_push_gray(&h->gray_vec, &h->gray_len, &h->gray_cap, cur_g);
    }
    g_marking_heap = prev;
    if (edges_out)
        *edges_out += edges;

    // If newly discovered root work exceeded one bounded poll slice, finish on next poll!
    if (h->gray_len > 0)
        return false;

    // Region containers stayed OBJ_MARKED across the entire mark cycle; clear them once now.
    clear_region_major_marks(h);

    // 3. Prune dead Old outer containers from active region dirty_outer sets before sweep
    if (h->region_depth > 0)
        region_prune_dead_dirty_outer(h, true);

    // 4. Drop remembered entries before sweeping their containers.
    clear_remembered(h);

    // 5. Detach pages & large list for incremental sweep; fresh allocations get clean lists
    h->sweep_pages = h->old_pages;
    h->old_pages = NULL;
    h->sweep_large = h->old_large;
    h->old_large = NULL;
    for (int c = 0; c < LM_SIZE_CLASSES; c++) {
        h->free_list[c] = NULL;
        h->active_page[c] = NULL;
    }
    h->sweep_cycle++;
    h->inc_phase = INC_SWEEP;
    return true;
}

static size_t sweep_one_page(LmHeap *h, LmOldPage *pg) {
    size_t freed = 0;
    uint16_t live_slots = 0;
    Obj *page_free_head = NULL;
    Obj *page_free_tail = NULL;
    uint16_t step = pg->slot_size;
    uint16_t limit = pg->bump_idx;

    for (uint16_t i = 0; i < limit; i++) {
        Obj *o = (Obj *)(pg->data + (size_t)i * step);
        if (o->kind == 0) {
            o->link = page_free_head;
            if (!page_free_tail) page_free_tail = o;
            page_free_head = o;
            continue;
        }
        if (o->flags & OBJ_MARKED) {
            o->flags &= (uint8_t)~OBJ_MARKED;
            live_slots++;
        } else {
            freed += o->bytes;
            release_obj_externals(o);
            o->kind = 0;
            o->flags = 0;
            o->link = page_free_head;
            if (!page_free_tail) page_free_tail = o;
            page_free_head = o;
        }
    }

    if (live_slots == 0) {
        // Entire 64 KiB page is empty -> return straight to bounded page cache / OS!
        page64k_free(pg);
    } else {
        pg->sweep_cycle = h->sweep_cycle;
        uint8_t cls = pg->class_idx;
        if (page_free_tail) {
            page_free_tail->link = h->free_list[cls];
            h->free_list[cls] = page_free_head;
        }
        if (pg->bump_idx < pg->cap_slots && !h->active_page[cls])
            h->active_page[cls] = pg;
        pg->next = h->old_pages;
        h->old_pages = pg;
    }
    return freed;
}

static inline void heap_pay_old_debt(LmHeap *h, size_t paid) {
    if (paid < 4096U)
        paid = 4096U;
    if (h->old_debt_bytes > paid)
        h->old_debt_bytes -= paid;
    else
        h->old_debt_bytes = 0;
}

static size_t inc_step(LmHeap *h, size_t edge_budget, size_t page_budget, size_t large_budget) {
    if (h->inc_phase == INC_IDLE) {
        if (h->old_bytes < h->old_limit) {
            h->old_debt_bytes = 0;
            return 0;
        }
        inc_begin_mark(h);
        heap_pay_old_debt(h, 4096U);
        return 64U;
    }

    if (h->inc_phase == INC_MARK) {
        LmHeap *prev = g_marking_heap;
        g_marking_heap = h;
        h->mark_young_only = false;
        size_t edges = 0;
        while (h->gray_len > 0 && edges < edge_budget) {
            LmGray cur_g = h->gray_vec[--h->gray_len];
            Obj *p = cur_g.obj;
            edges += scan_obj_children_sliced(h, p, &cur_g.cursor, edge_budget - edges);
            if (cur_g.cursor != -1)
                vec_push_gray(&h->gray_vec, &h->gray_len, &h->gray_cap, cur_g);
        }
        g_marking_heap = prev;
        h->stat_major_slices++;
        if (h->gray_len == 0) {
            size_t rem_budget = (edge_budget == SIZE_MAX) ? SIZE_MAX
                              : (edges < edge_budget ? edge_budget - edges : 512U);
            if (!h->inc_roots_rechecked && edge_budget != SIZE_MAX) {
                h->inc_roots_rechecked = true;
                collect_minor(h);
                prev = g_marking_heap;
                g_marking_heap = h;
                h->mark_young_only = false;
                mark_actor_or_root_roots(h);
                g_marking_heap = prev;
                if (h->gray_len > 0) {
                    heap_pay_old_debt(h, edges <= SIZE_MAX / 4U ? edges * 4U : SIZE_MAX);
                    return edges + 64U;
                }
            }
            (void)inc_transition_to_sweep(h, rem_budget, &edges);
        }
        heap_pay_old_debt(h, edges <= SIZE_MAX / 4U ? edges * 4U : SIZE_MAX);
        return edges + 64U;
    }

    if (h->inc_phase == INC_SWEEP) {
        size_t freed = 0;
        size_t psteps = 0;
        while (h->sweep_pages && psteps < page_budget) {
            LmOldPage *pg = h->sweep_pages;
            h->sweep_pages = pg->next;
            freed += sweep_one_page(h, pg);
            psteps++;
        }
        size_t lsteps = 0;
        while (h->sweep_large && lsteps < large_budget) {
            LmLargeHdr *lh = h->sweep_large;
            h->sweep_large = lh->next;
            Obj *o = hdr_obj(lh);
            if (o->flags & OBJ_MARKED) {
                o->flags &= (uint8_t)~OBJ_MARKED;
                lh->next = h->old_large;
                h->old_large = lh;
            } else {
                freed += o->bytes;
                release_obj_externals(o);
                free(lh);
            }
            lsteps++;
        }

        if (h->old_bytes >= freed) h->old_bytes -= freed;
        else h->old_bytes = 0;
        if (h->live_bytes >= freed) h->live_bytes -= freed;
        else h->live_bytes = 0;
        if (freed > 0)
            sync_actor_bytes(h, -(int64_t)freed);
        h->stat_major_slices++;

        size_t paid_p = psteps <= SIZE_MAX / 8192U ? psteps * 8192U : SIZE_MAX;
        size_t paid_l = lsteps <= SIZE_MAX / 256U ? lsteps * 256U : SIZE_MAX;
        size_t paid = (paid_p > SIZE_MAX - paid_l) ? SIZE_MAX : (paid_p + paid_l);
        heap_pay_old_debt(h, paid);

        if (!h->sweep_pages && !h->sweep_large) {
            h->inc_phase = INC_IDLE;
            h->old_debt_bytes = 0;
            h->old_limit = h->old_bytes + h->old_bytes / 2U + LM_DEFAULT_OLD_LIMIT;
            h->kept_bytes = (int64_t)h->live_bytes + h->outside_bytes;
        }
        return psteps * 512U + lsteps * 4U + 64U;
    }
    return 0;
}

static void heap_collect_full(LmHeap *h) {
    collect_minor(h);
    if (h->inc_phase == INC_IDLE) {
        if (h->old_bytes == 0 && !h->old_pages && !h->old_large) {
            h->old_debt_bytes = 0;
            h->kept_bytes = (int64_t)h->live_bytes + h->outside_bytes;
            return;
        }
        inc_begin_mark(h);
    }
    while (h->inc_phase != INC_IDLE)
        (void)inc_step(h, SIZE_MAX, SIZE_MAX, SIZE_MAX);
    h->old_debt_bytes = 0;
}

static void custom_heap_drain_young(LmHeap *h, bool mark_black) {
    if (h->young_len == 0) return;
    size_t promoted = 0;
    for (size_t i = 0; i < h->young_len; i++) {
        Obj *o = h->young_vec[i];
        o->flags &= (uint8_t)~OBJ_MINOR_MARK;
        o->flags |= OBJ_OLD;
        if (mark_black)
            o->flags |= OBJ_MARKED;
        if (o->size_class == 0xFF) {
            LmLargeHdr *lh = large_hdr(o);
            lh->dirty_lo = INT32_MAX;
            lh->dirty_hi = 0;
            lh->next = h->old_large;
            h->old_large = lh;
        }
        promoted += o->bytes;
    }
    h->young_len = 0;
    h->young_bytes = 0;
    h->young_ext_count = 0;
    h->young_large_count = 0;
    h->old_bytes += promoted;
    clear_remembered(h);
}

// Incremental mark-and-sweep slice for dedicated data heaps (RtTable, RtRegistry).
// Spreads root scanning, child-edge marking, and page sweeping across put/delete ops.
bool lm_step_custom_heap(LmHeap *h, size_t work_units,
                         bool (*mark_step_fn)(void *ud, size_t root_budget), void *ud) {
    if (!h) return true;
    if (work_units == 0) work_units = 1;
    if (h->young_bytes >= h->nursery_limit)
        custom_heap_drain_young(h, h->inc_phase == INC_MARK);

    if (h->inc_phase == INC_IDLE) {
        custom_heap_drain_young(h, false);
        h->inc_phase = INC_MARK;
        h->gray_len = 0;
    }

    if (h->inc_phase == INC_MARK) {
        LmHeap *prev = g_marking_heap;
        g_marking_heap = h;
        h->mark_young_only = false;
        bool roots_done = mark_step_fn ? mark_step_fn(ud, 512U * work_units) : true;
        size_t edge_budget = 2048U * work_units;
        size_t edges = 0;
        while (h->gray_len > 0 && edges < edge_budget) {
            LmGray cur_g = h->gray_vec[--h->gray_len];
            Obj *p = cur_g.obj;
            edges += scan_obj_children_sliced(h, p, &cur_g.cursor, edge_budget - edges);
            if (cur_g.cursor != -1)
                vec_push_gray(&h->gray_vec, &h->gray_len, &h->gray_cap, cur_g);
        }
        g_marking_heap = prev;

        if (roots_done && h->gray_len == 0) {
            custom_heap_drain_young(h, true);
            clear_region_major_marks(h);
            h->sweep_pages = h->old_pages;
            h->old_pages = NULL;
            h->sweep_large = h->old_large;
            h->old_large = NULL;
            for (int c = 0; c < LM_SIZE_CLASSES; c++) {
                h->free_list[c] = NULL;
                h->active_page[c] = NULL;
            }
            h->inc_phase = INC_SWEEP;
        } else {
            return false;
        }
    }

    if (h->inc_phase == INC_SWEEP) {
        (void)inc_step(h, 0, 4U * work_units, 128U * work_units);
    }
    return h->inc_phase == INC_IDLE;
}

// ---------------------------------------------------------------------------
// O(1) deduplicated outer-container tracking for nested allocator scopes
// ---------------------------------------------------------------------------
static inline size_t dirty_hash_ptr(const Obj *p, size_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p * 11400714819323198485ULL;
    return (size_t)((h ^ (h >> 32)) & (uint64_t)mask);
}

static void region_dirty_set_rebuild(LmRegion *reg, size_t new_cap) {
    free(reg->dirty_set);
    reg->dirty_set = (Obj **)calloc(new_cap, sizeof(Obj *));
    if (!reg->dirty_set)
        lm_oom();
    reg->dirty_set_cap = new_cap;
    size_t mask = new_cap - 1U;
    for (size_t i = 0; i < reg->dirty_len; i++) {
        Obj *p = reg->dirty_outer[i];
        size_t idx = dirty_hash_ptr(p, mask);
        while (reg->dirty_set[idx])
            idx = (idx + 1U) & mask;
        reg->dirty_set[idx] = p;
    }
}

static void region_dirty_add(LmRegion *reg, Obj *parent) {
    if (reg->dirty_len > 0 && reg->dirty_outer[reg->dirty_len - 1] == parent)
        return;
    if (!reg->dirty_set) {
        for (size_t i = 0; i < reg->dirty_len; i++) {
            if (reg->dirty_outer[i] == parent)
                return;
        }
        vec_push_obj(&reg->dirty_outer, &reg->dirty_len, &reg->dirty_cap, parent);
        if (reg->dirty_len >= 16)
            region_dirty_set_rebuild(reg, 64);
        return;
    }
    if ((reg->dirty_len + 1U) * 2U > reg->dirty_set_cap)
        region_dirty_set_rebuild(reg, reg->dirty_set_cap * 2U);
    size_t mask = reg->dirty_set_cap - 1U;
    size_t idx = dirty_hash_ptr(parent, mask);
    while (reg->dirty_set[idx]) {
        if (reg->dirty_set[idx] == parent)
            return;
        idx = (idx + 1U) & mask;
    }
    reg->dirty_set[idx] = parent;
    vec_push_obj(&reg->dirty_outer, &reg->dirty_len, &reg->dirty_cap, parent);
}

// Records parent in child's owning region iff parent outlives child (r_parent < r_child).
static void lm_record_dirty_outer(LmHeap *h, Obj *parent, Obj *child) {
    if (!h || h->region_depth <= 0 || child->region_id == 0 || child->region_id == parent->region_id)
        return;
    int r_parent = -1;
    int r_child = -1;
    for (int r = h->region_depth - 1; r >= 0; r--) {
        uint16_t rid = h->regions[r].id;
        if (rid == 0) continue;
        if (rid == child->region_id) r_child = r;
        if (parent->region_id != 0 && rid == parent->region_id) r_parent = r;
    }
    if (r_child >= 0 && r_parent < r_child)
        region_dirty_add(&h->regions[r_child], parent);
}

static inline void lm_check_escape(Obj *parent, V child) {
    if (__builtin_expect(lm_region_depth > 0, 0) && lm_is_managed(child) && child.ptr) {
        Obj *c = (Obj *)child.ptr;
        if (c->region_id != 0 && c->region_id != parent->region_id)
            lm_record_dirty_outer(cur_heap(), parent, c);
    }
}

static inline void lm_check_escape_range(Obj *parent, const V *vals, int n) {
    if (__builtin_expect(lm_region_depth > 0, 0) && vals && n > 0) {
        LmHeap *h = NULL;
        for (int i = 0; i < n; i++) {
            V child = vals[i];
            if (lm_is_managed(child) && child.ptr) {
                Obj *c = (Obj *)child.ptr;
                if (c->region_id != 0 && c->region_id != parent->region_id) {
                    if (!h) h = cur_heap();
                    lm_record_dirty_outer(h, parent, c);
                }
            }
        }
    }
}

// Buffer barrier indices >= 0 identify items, -1 covers a rehash, and
// indices <= -2 identify bins. The metadata tracks only Old -> Young edges.
static inline int buffer_bin_index(int bin) { return -2 - bin; }

static inline void buffer_note_young_edge(Buffer *b, int idx) {
    if (idx >= 0) {
        if (b->dirty_items_hi == 0 || idx < b->dirty_items_lo)
            b->dirty_items_lo = idx;
        if (idx + 1 > b->dirty_items_hi)
            b->dirty_items_hi = idx + 1;
    } else if (idx == -1) {
        b->dirty_bins_all = true;
    } else if (!b->dirty_bins_all) {
        int card = (-2 - idx) / BUFFER_CARD_BINS;
        int word_idx = card / 64;
        BufferCardWord *word = &b->dirty_bin_words[word_idx];
        if (!word->bits) {
            word->next = b->dirty_bin_head;
            b->dirty_bin_head = word_idx + 1;
        }
        word->bits |= UINT64_C(1) << (card % 64);
    }
}

// Unified write barrier for mutable containers (Buffer, set_at, multi-step init):
//   1. Generational: records Old container pointing to Young child in rem_vec (+ dirty_lo/hi).
//   2. Incremental Tri-Color: Yuasa SATB (old_val) + Dijkstra (new_val) during INC_MARK.
//   3. Scoped Region: records longer-lived container storing a younger region child.
static inline void heap_write_barrier_idx(LmHeap *h, Obj *parent, int idx, V old_val, V new_val) {
    if (h->inc_phase == INC_MARK) {
        LmHeap *prev = g_marking_heap;
        g_marking_heap = h;
        h->mark_young_only = false;
        lm_mark(old_val);
        lm_mark(new_val);
        g_marking_heap = prev;
    }
    if ((parent->flags & OBJ_OLD) && lm_is_managed(new_val) && new_val.ptr) {
        Obj *child = (Obj *)new_val.ptr;
        if (child->region_id == 0 && !(child->flags & OBJ_OLD)) {
            if (parent->kind == V_BUFFER) {
                buffer_note_young_edge(parent->buf, idx);
            } else if (parent->size_class == 0xFF) {
                LmLargeHdr *lh = large_hdr(parent);
                if (idx >= 0) {
                    if (idx < lh->dirty_lo) lh->dirty_lo = idx;
                    if (idx + 1 > lh->dirty_hi) lh->dirty_hi = idx + 1;
                } else {
                    lh->dirty_lo = 0;
                    lh->dirty_hi = parent->n;
                }
            }
            if (!(parent->flags & OBJ_REMEMBERED)) {
                parent->flags |= OBJ_REMEMBERED;
                vec_push_obj(&h->rem_vec, &h->rem_len, &h->rem_cap, parent);
            }
        }
    }
    if (h->region_depth > 0 && lm_is_managed(new_val) && new_val.ptr) {
        Obj *child = (Obj *)new_val.ptr;
        if (child->region_id != 0 && child->region_id != parent->region_id)
            lm_record_dirty_outer(h, parent, child);
    }
}

static inline void lm_write_barrier_idx(Obj *parent, int idx, V old_val, V new_val) {
    heap_write_barrier_idx(cur_heap(), parent, idx, old_val, new_val);
}

static inline void lm_init_slot(Obj *parent, int idx, V child) {
    V prev = parent->data[idx];
    parent->data[idx] = child;
    if ((parent->flags & OBJ_OLD) || lm_region_depth > 0 || cur_heap()->inc_phase == INC_MARK)
        lm_write_barrier_idx(parent, idx, prev, child);
}

// Incremental heap reaper: skips slot loops on pure-value pages (ext_count == 0)
// and slices external-heavy teardowns across scheduler turns when siblings are ready.
bool lm_heap_destroy_step(LmHeap *h, size_t budget) {
    if (!h) return true;
    if (lm_thread.heap == h)
        lm_set_heap(NULL);

    if (!h->reap_started) {
        h->reap_started = true;
        h->reap_slot_cursor = 0;
        region_destroy_all(h);
        free(h->regions);
        h->regions = NULL;

        if (h->young_ext_count > 0 || h->young_large_count > 0) {
            for (size_t i = 0; i < h->young_len; i++) {
                Obj *o = h->young_vec[i];
                release_obj_externals(o);
                if (o->size_class == 0xFF)
                    free(large_hdr(o));
            }
        }
        free(h->young_vec);
        h->young_vec = NULL;
        h->young_len = h->young_cap = 0;
        free(h->evac_vec);
        h->evac_vec = NULL;
        h->evac_len = h->evac_cap = 0;
        free(h->minor_vec);
        h->minor_vec = NULL;
        h->minor_len = h->minor_cap = 0;
        free(h->rem_vec);
        h->rem_vec = NULL;
        h->rem_len = h->rem_cap = 0;
        free(h->gray_vec);
        h->gray_vec = NULL;
        h->gray_len = h->gray_cap = 0;
        free(h->reg_marked_vec);
        h->reg_marked_vec = NULL;
        h->reg_marked_len = h->reg_marked_cap = 0;

        // Coalesce sweep lists onto old_pages / old_large for single-stream reaping
        while (h->sweep_pages) {
            LmOldPage *nx = h->sweep_pages->next;
            h->sweep_pages->next = h->old_pages;
            h->old_pages = h->sweep_pages;
            h->sweep_pages = nx;
        }
        while (h->sweep_large) {
            LmLargeHdr *nx = h->sweep_large->next;
            h->sweep_large->next = h->old_large;
            h->old_large = h->sweep_large;
            h->sweep_large = nx;
        }
    }

    size_t work = 0;
    while (h->old_pages && work < budget) {
        LmOldPage *pg = h->old_pages;
        if (pg->ext_count == 0) {
            h->old_pages = pg->next;
            page64k_free(pg);
            work++;
            continue;
        }
        uint16_t step = pg->slot_size;
        uint16_t i = h->reap_slot_cursor;
        while (i < pg->bump_idx && work < budget) {
            Obj *o = (Obj *)(pg->data + (size_t)i * step);
            if (o->kind != 0 && (o->flags & OBJ_OLD))
                release_obj_externals(o);
            i++;
            work++;
            if (pg->ext_count == 0) {
                i = pg->bump_idx;
                break;
            }
        }
        if (i >= pg->bump_idx) {
            h->old_pages = pg->next;
            h->reap_slot_cursor = 0;
            page64k_free(pg);
        } else {
            h->reap_slot_cursor = i;
            break;
        }
    }

    while (h->old_large && work < budget) {
        LmLargeHdr *lh = h->old_large;
        h->old_large = lh->next;
        release_obj_externals(hdr_obj(lh));
        free(lh);
        work++;
    }

    if (h->old_pages || h->old_large)
        return false;

    if (h == &g_root_heap_storage) {
        heap_init_defaults(h, LM_ALLOC_HEAP, 0);
    } else {
        free(h);
    }
    return true;
}

void lm_heap_destroy(LmHeap *h) {
    if (!h) return;
    while (!lm_heap_destroy_step(h, SIZE_MAX)) {}
}

// O(1)-page-splice adoption of a freshly-copied transit heap into target's heap on
// target's owning worker thread (zero second copy, zero shared heap mutation).
size_t lm_heap_adopt_young(LmHeap *dst, LmHeap *src) {
    if (!src) return 0;
    if (!dst || src->young_len == 0) {
        lm_heap_destroy(src);
        return 0;
    }

    LmOldPage *pg = src->old_pages;
    while (pg) {
        LmOldPage *nx = pg->next;
        pg->heap = dst;
        uint8_t cls = pg->class_idx;
        if (pg->bump_idx < pg->cap_slots && !dst->active_page[cls])
            dst->active_page[cls] = pg;
        pg->next = dst->old_pages;
        dst->old_pages = pg;
        pg = nx;
    }
    src->old_pages = NULL;
    for (int c = 0; c < LM_SIZE_CLASSES; c++)
        src->active_page[c] = NULL;

    if (src->young_large_count > 0) {
        size_t seen_large = 0;
        for (size_t i = 0; i < src->young_len; i++) {
            Obj *o = src->young_vec[i];
            if (o->size_class == 0xFF) {
                large_hdr(o)->heap = dst;
                if (++seen_large >= src->young_large_count)
                    break;
            }
        }
    }

    size_t n = src->young_len;
    if (dst->young_len == 0 && dst->young_cap < n) {
        free(dst->young_vec);
        dst->young_vec = src->young_vec;
        dst->young_len = n;
        dst->young_cap = src->young_cap;
        src->young_vec = NULL;
        src->young_len = src->young_cap = 0;
    } else {
        if (dst->young_len + n > dst->young_cap) {
            size_t ncap = dst->young_cap ? dst->young_cap : 64U;
            while (ncap < dst->young_len + n)
                ncap *= 2U;
            Obj **nv = (Obj **)realloc(dst->young_vec, ncap * sizeof(Obj *));
            if (!nv) lm_oom();
            dst->young_vec = nv;
            dst->young_cap = ncap;
        }
        memcpy(dst->young_vec + dst->young_len, src->young_vec, n * sizeof(Obj *));
        dst->young_len += n;
    }

    size_t adopted_bytes = src->young_bytes;
    dst->young_bytes += adopted_bytes;
    dst->live_bytes += adopted_bytes;
    dst->young_ext_count += src->young_ext_count;
    dst->young_large_count += src->young_large_count;
    dst->alloc_seq += src->alloc_seq;

    src->young_len = 0;
    src->young_bytes = 0;
    src->live_bytes = 0;
    src->young_ext_count = 0;
    src->young_large_count = 0;
    lm_heap_destroy(src);
    return adopted_bytes;
}

#define LM_COPY_HEAVY_CONTAINERS 32768U

// ---------------------------------------------------------------------------
// O(1)-hash DAG-preserving cross-heap value copy (zero-copy ArcBlob >= 64 B)
// ---------------------------------------------------------------------------
#define LM_COPY_INLINE_MAX 16
#define LM_COPY_WORK_INLINE 16

typedef struct {
    Obj *src;
    Obj *dst;
} CopyPair;

typedef struct {
    Obj *src;
    Obj *dst;
    int32_t cursor;
} CopyTask;

typedef struct {
    LmHeap *dst_heap;
    CopyPair inline_map[LM_COPY_INLINE_MAX];
    CopyTask inline_work[LM_COPY_WORK_INLINE];
    CopyPair *htab;
    size_t len;
    size_t hcap;
    CopyTask *work;
    size_t work_len;
    size_t work_cap;
    size_t peak_work;
    size_t slice_bytes;
} CopyCtx;

static _Thread_local size_t tl_last_copy_peak_work = 0;

size_t lm_copy_last_peak_work(void) {
    return tl_last_copy_peak_work;
}

static inline void copy_ctx_free(CopyCtx *ctx) {
    if (ctx->work != ctx->inline_work)
        free(ctx->work);
    free(ctx->htab);
}

static inline size_t copy_hash_ptr(const Obj *p, size_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p * 11400714819323198485ULL;
    return (size_t)((h ^ (h >> 32)) & (uint64_t)mask);
}

static void copy_htab_rehash(CopyCtx *ctx, size_t new_cap) {
    CopyPair *nt = (CopyPair *)calloc(new_cap, sizeof(CopyPair));
    if (!nt)
        lm_oom();
    size_t mask = new_cap - 1U;
    if (!ctx->htab) {
        for (size_t i = 0; i < ctx->len; i++) {
            CopyPair kv = ctx->inline_map[i];
            size_t idx = copy_hash_ptr(kv.src, mask);
            while (nt[idx].src)
                idx = (idx + 1U) & mask;
            nt[idx] = kv;
        }
    } else {
        for (size_t i = 0; i < ctx->hcap; i++) {
            if (ctx->htab[i].src) {
                CopyPair kv = ctx->htab[i];
                size_t idx = copy_hash_ptr(kv.src, mask);
                while (nt[idx].src)
                    idx = (idx + 1U) & mask;
                nt[idx] = kv;
            }
        }
        free(ctx->htab);
    }
    ctx->htab = nt;
    ctx->hcap = new_cap;
}

static inline bool copy_lookup(const CopyCtx *ctx, Obj *src, V *out) {
    if (!ctx->htab) {
        for (size_t i = 0; i < ctx->len; i++) {
            if (ctx->inline_map[i].src == src) {
                *out = (V){ src->kind, .ptr = ctx->inline_map[i].dst };
                return true;
            }
        }
        return false;
    }
    size_t mask = ctx->hcap - 1U;
    size_t idx = copy_hash_ptr(src, mask);
    while (ctx->htab[idx].src) {
        if (ctx->htab[idx].src == src) {
            *out = (V){ src->kind, .ptr = ctx->htab[idx].dst };
            return true;
        }
        idx = (idx + 1U) & mask;
    }
    return false;
}

static inline void copy_insert(CopyCtx *ctx, Obj *src, Obj *dst) {
    if (!ctx->htab && ctx->len < LM_COPY_INLINE_MAX) {
        ctx->inline_map[ctx->len++] = (CopyPair){ src, dst };
        return;
    }
    if (!ctx->htab) {
        copy_htab_rehash(ctx, 64U);
    } else if ((ctx->len + 1U) * 2U > ctx->hcap) {
        copy_htab_rehash(ctx, ctx->hcap * 2U);
    }
    size_t mask = ctx->hcap - 1U;
    size_t idx = copy_hash_ptr(src, mask);
    while (ctx->htab[idx].src)
        idx = (idx + 1U) & mask;
    ctx->htab[idx] = (CopyPair){ src, dst };
    ctx->len++;
}

static Obj *alloc_in_persistent_heap(LmHeap *h, int kind, int n, size_t payload_bytes, size_t charged_bytes) {
    size_t total = (sizeof(Obj) + payload_bytes + 15U) & ~(size_t)15U;
    uint8_t cls = 0xFF;
    Obj *o = heap_alloc_persistent_slot(h, total, &cls);
    o->link = NULL;
    o->ptr = NULL;
    o->n = n;
    o->bytes = (uint32_t)charged_bytes;
    o->arity = 0;
    o->kind = (uint8_t)kind;
    o->flags = 0;
    o->region_id = 0;
    o->size_class = cls;
    o->pad_byte = 0;
    vec_push_obj(&h->young_vec, &h->young_len, &h->young_cap, o);
    if (cls == 0xFF)
        h->young_large_count++;
    h->young_bytes += charged_bytes;
    h->live_bytes += charged_bytes;
    return o;
}

static Obj *copy_alloc_obj(CopyCtx *ctx, int kind, int n, size_t payload_bytes, size_t charged_bytes) {
    ctx->slice_bytes += charged_bytes;
    return alloc_in_persistent_heap(ctx->dst_heap, kind, n, payload_bytes, charged_bytes);
}

static void copy_push_work(CopyCtx *ctx, Obj *src, Obj *dst, int32_t cursor) {
    if (ctx->work_len == ctx->work_cap) {
        size_t ncap = ctx->work_cap * 2U;
        CopyTask *nw;
        if (ctx->work == ctx->inline_work) {
            nw = (CopyTask *)malloc(ncap * sizeof(CopyTask));
            if (!nw)
                lm_oom();
            memcpy(nw, ctx->inline_work, ctx->work_len * sizeof(CopyTask));
        } else {
            nw = (CopyTask *)realloc(ctx->work, ncap * sizeof(CopyTask));
            if (!nw)
                lm_oom();
        }
        ctx->work = nw;
        ctx->work_cap = ncap;
    }
    ctx->work[ctx->work_len++] = (CopyTask){ src, dst, cursor };
    if (ctx->work_len > ctx->peak_work)
        ctx->peak_work = ctx->work_len;
}

static V copy_shallow(CopyCtx *ctx, V v) {
    if (!lm_is_managed(v) || !v.ptr)
        return v;
    Obj *src = (Obj *)v.ptr;
    if (src->region_id == 0 && obj_owner_heap(src) == ctx->dst_heap)
        return v;

    V hit;
    if (copy_lookup(ctx, src, &hit))
        return hit;

    LmHeap *dst_h = ctx->dst_heap;
    switch (src->kind) {
    case V_STRING:
    case V_BYTES: {
        size_t n = (size_t)src->n;
        if (src->flags & OBJ_BLOB) {
            // Zero-copy atomic reference count share!
            Obj *o = copy_alloc_obj(ctx, src->kind, src->n, 0, sizeof(Obj) + n + 1);
            o->flags |= OBJ_BLOB;
            o->blob = blob_retain(src->blob);
            heap_note_external(dst_h, o);
            copy_insert(ctx, src, o);
            return (V){ src->kind, .ptr = o };
        }
        Obj *o = copy_alloc_obj(ctx, src->kind, src->n, n + 1, sizeof(Obj) + n + 1);
        memcpy(o->data, src->data, n);
        ((char *)o->data)[n] = '\0';
        copy_insert(ctx, src, o);
        return (V){ src->kind, .ptr = o };
    }
    case V_RESOURCE: {
        Obj *o = copy_alloc_obj(ctx, V_RESOURCE, 0, 0, sizeof(Obj));
        o->arity = src->arity;
        o->ptr = src->ptr;
#ifndef INSTAR_TOOL
        if (retained_resource(src)) {
            resource_retain(src->arity, src->ptr);
            heap_note_external(dst_h, o);
        }
#endif
        copy_insert(ctx, src, o);
        return (V){ V_RESOURCE, .ptr = o };
    }
    case V_TAG:
    case V_LIST:
    case V_TUPLE:
    case V_REF:
    case V_DYN:
    case V_RECORD:
    case V_FN:
    case V_MAP: {
        int n = src->n;
        size_t extra = record_key_bytes(src);
        size_t payload = (size_t)n * sizeof(V) + extra;
        Obj *o = copy_alloc_obj(ctx, src->kind, n, payload, sizeof(Obj) + payload);
        copy_group_layout(o, src, extra);
        if (n > 0) memset(o->data, 0, (size_t)n * sizeof(V));
        copy_insert(ctx, src, o);
        if (n > 0)
            copy_push_work(ctx, src, o, 0);
        return (V){ src->kind, .ptr = o };
    }
    case V_BUFFER: {
        Buffer *sb = src->buf;
        Buffer *db = (Buffer *)calloc(1, sizeof(Buffer));
        if (!db) lm_oom();
#ifdef INSTAR_TOOL
        db->cursor = sb->cursor;
#endif
        size_t extra = sizeof(Buffer);
        if (sb->cap > 0) {
            db->cap = sb->cap;
            db->items = (V *)calloc((size_t)db->cap, sizeof(V));
            extra += (size_t)db->cap * sizeof(V);
        }
        if (sb->buckets > 0) {
            db->buckets = sb->buckets;
            db->used = sb->used;
            db->bins = (Entry *)calloc((size_t)db->buckets, sizeof(Entry));
            size_t card_bytes = buffer_card_words(db->buckets) * sizeof(*db->dirty_bin_words);
            db->dirty_bin_words = zalloc(card_bytes);
            extra += (size_t)db->buckets * sizeof(Entry) + card_bytes;
        }
        if (sb->span_cap > 0) {
            db->span_cap = sb->span_cap;
            db->spans = malloc((size_t)db->span_cap * sizeof(*db->spans));
            memcpy(db->spans, sb->spans, (size_t)db->span_cap * sizeof(*db->spans));
            extra += (size_t)db->span_cap * sizeof(*db->spans);
        }
        Obj *o = copy_alloc_obj(ctx, V_BUFFER, src->n, 0, sizeof(Obj) + extra);
        o->buf = db;
        heap_note_external(dst_h, o);
        copy_insert(ctx, src, o);
        if (src->n > 0 || sb->buckets > 0)
            copy_push_work(ctx, src, o, src->n > 0 ? 0 : -2);
        return (V){ V_BUFFER, .ptr = o };
    }
    default:
        return v;
    }
}

static size_t copy_rollback_young_tail(LmHeap *h, size_t entry_young_len, LmOldPage *entry_old_pages) {
    for (LmOldPage *pg = h->old_pages; pg != entry_old_pages; pg = pg->next)
        pg->pad8[0] = 1;

    size_t freed = 0;
    while (h->young_len > entry_young_len) {
        Obj *o = h->young_vec[--h->young_len];
        size_t b = o->bytes;
        freed += b;
        bool had_ext = (o->flags & OBJ_BLOB) || (o->kind == V_BUFFER && o->buf != NULL)
#ifndef INSTAR_TOOL
                       || retained_resource(o)
#endif
            ;
        release_obj_externals(o);
        if (had_ext && h->young_ext_count > 0)
            h->young_ext_count--;
        o->kind = 0;
        o->flags = 0;
        if (o->size_class < LM_SIZE_CLASSES) {
            uint8_t cls = o->size_class;
            LmOldPage *pg = (LmOldPage *)((uintptr_t)o & LM_PAGE_MASK);
            if (pg->pad8[0]) {
                if (pg->bump_idx > 0)
                    pg->bump_idx--;
            } else {
                o->link = h->free_list[cls];
                h->free_list[cls] = o;
            }
        } else {
            if (h->young_large_count > 0)
                h->young_large_count--;
            free(large_hdr(o));
        }
    }

    while (h->old_pages != entry_old_pages) {
        LmOldPage *pg = h->old_pages;
        h->old_pages = pg->next;
        pg->pad8[0] = 0;
        if (h->active_page[pg->class_idx] == pg)
            h->active_page[pg->class_idx] = NULL;
        page64k_free(pg);
    }

    if (entry_young_len == 0 && h->young_cap > 1024U) {
        free(h->young_vec);
        h->young_vec = NULL;
        h->young_cap = 0;
    }

    if (h->young_bytes >= freed) h->young_bytes -= freed;
    else h->young_bytes = 0;
    if (h->live_bytes >= freed) h->live_bytes -= freed;
    else h->live_bytes = 0;
    return freed;
}

LmCopyStatus lm_copy_to_heap_sliced(LmHeap *dst, V v, V *out_val, size_t *steps_out, size_t *rem_bytes_out,
                                    LmCopyYieldFn yield_fn, void *yield_ud) {
    if (steps_out) *steps_out = 0;
    if (rem_bytes_out) *rem_bytes_out = 0;
    tl_last_copy_peak_work = 0;
    if (!dst) dst = lm_root_heap();
    if (!lm_is_managed(v) || !v.ptr) {
        *out_val = v;
        return LM_COPY_OK;
    }
    Obj *o = (Obj *)v.ptr;
    if (o->region_id == 0 && obj_owner_heap(o) == dst) {
        *out_val = v;
        return LM_COPY_OK;
    }
    size_t entry_young_len = dst->young_len;
    LmOldPage *entry_old_pages = dst->old_pages;
    bool ever_switched = false;
    bool notified_spill = false;
    bool notified_heavy = false;
    CopyCtx ctx;
    ctx.dst_heap = dst;
    ctx.htab = NULL;
    ctx.len = 0;
    ctx.hcap = 0;
    ctx.work = ctx.inline_work;
    ctx.work_len = 0;
    ctx.work_cap = LM_COPY_WORK_INLINE;
    ctx.peak_work = 0;
    ctx.slice_bytes = 0;
    V out = copy_shallow(&ctx, v);
    size_t total_steps = 1;
    size_t batch_steps = 1;
    size_t step_limit = yield_fn ? 64U : SIZE_MAX;

    while (ctx.work_len > 0) {
        size_t task_idx = ctx.work_len - 1U;
        CopyTask task = ctx.work[task_idx];
        Obj *src = task.src;
        Obj *dst_o = task.dst;
        bool need_wb = (dst_o->flags & OBJ_OLD) || (dst->inc_phase == INC_MARK);
        if (src->kind == V_BUFFER) {
            Buffer *sb = src->buf;
            Buffer *db = dst_o->buf;
            if (task.cursor >= 0) {
                while (task.cursor < src->n && batch_steps < step_limit) {
                    int32_t i = task.cursor++;
                    V child = copy_shallow(&ctx, sb->items[i]);
                    db->items[i] = child;
                    if (__builtin_expect(need_wb, 0) && lm_is_managed(child) && child.ptr)
                        heap_write_barrier_idx(dst, dst_o, i, VUNIT, child);
                    batch_steps++;
                    total_steps++;
                    if (ctx.work_len > task_idx + 1U ||
                        (__builtin_expect(ever_switched && !notified_spill, 0) && ctx.htab != NULL))
                        break;
                }
                if (task.cursor >= src->n)
                    task.cursor = (sb->buckets > 0) ? -2 : -1;
            }
            if (task.cursor <= -2 && batch_steps < step_limit && ctx.work_len == task_idx + 1U) {
                int32_t bi = -(task.cursor + 2);
                while (bi < sb->buckets && batch_steps < step_limit) {
                    if (sb->bins[bi].key.kind) {
                        V ck = copy_shallow(&ctx, sb->bins[bi].key);
                        V cv = copy_shallow(&ctx, sb->bins[bi].val);
                        db->bins[bi] = (Entry){ck, cv, sb->bins[bi].hash};
                        if (__builtin_expect(need_wb, 0)) {
                            if (lm_is_managed(ck) && ck.ptr)
                                heap_write_barrier_idx(dst, dst_o, buffer_bin_index(bi), VUNIT, ck);
                            if (lm_is_managed(cv) && cv.ptr)
                                heap_write_barrier_idx(dst, dst_o, buffer_bin_index(bi), VUNIT, cv);
                        }
                        batch_steps += 2U;
                        total_steps += 2U;
                    } else {
                        batch_steps++;
                        total_steps++;
                    }
                    bi++;
                    if (ctx.work_len > task_idx + 1U ||
                        (__builtin_expect(ever_switched && !notified_spill, 0) && ctx.htab != NULL))
                        break;
                }
                task.cursor = (bi >= sb->buckets) ? -1 : -(bi + 2);
            }
            if (task.cursor != -1) {
                ctx.work[task_idx].cursor = task.cursor;
            } else {
                size_t added = ctx.work_len - (task_idx + 1U);
                for (size_t k = 0; k < added; k++)
                    ctx.work[task_idx + k] = ctx.work[task_idx + 1U + k];
                ctx.work_len--;
            }
        } else {
            while (task.cursor < src->n && batch_steps < step_limit) {
                int32_t i = task.cursor++;
                V child = copy_shallow(&ctx, src->data[i]);
                dst_o->data[i] = child;
                if (__builtin_expect(need_wb, 0) && lm_is_managed(child) && child.ptr)
                    heap_write_barrier_idx(dst, dst_o, i, VUNIT, child);
                batch_steps++;
                total_steps++;
                if (ctx.work_len > task_idx + 1U ||
                    (__builtin_expect(ever_switched && !notified_spill, 0) && ctx.htab != NULL))
                    break;
            }
            if (task.cursor < src->n) {
                ctx.work[task_idx].cursor = task.cursor;
            } else {
                size_t added = ctx.work_len - (task_idx + 1U);
                for (size_t k = 0; k < added; k++)
                    ctx.work[task_idx + k] = ctx.work[task_idx + 1U + k];
                ctx.work_len--;
            }
        }

        bool spilled = (ctx.htab != NULL) || (ctx.work != ctx.inline_work);
        bool heavy = (ctx.len >= LM_COPY_HEAVY_CONTAINERS) || (ctx.work_len >= 4096U);
        bool spill_edge = ever_switched && !notified_spill && spilled;
        bool heavy_edge = !notified_heavy && heavy;
        if (batch_steps >= 64U || spill_edge || heavy_edge) {
            int32_t reds = (int32_t)(batch_steps / 64U);
            batch_steps &= 63U;
            if (spill_edge)
                notified_spill = true;
            if (heavy_edge)
                notified_heavy = true;
            if (yield_fn) {
                size_t sb = ctx.slice_bytes;
                ctx.slice_bytes = 0;
                // Charge the final batch even when there is no copy left to suspend.
                LmCopyStatus yst = yield_fn(yield_ud, out, sb, reds, spilled, heavy,
                                            ctx.work_len != 0);
                if (yst == LM_COPY_SWITCHED) {
                    ever_switched = true;
                } else if (yst != LM_COPY_OK) {
                    tl_last_copy_peak_work = ctx.peak_work;
                    copy_ctx_free(&ctx);
                    if (yst == LM_COPY_NEED_SLOT && !ever_switched) {
                        size_t rolled = copy_rollback_young_tail(dst, entry_young_len, entry_old_pages);
                        if (rem_bytes_out) *rem_bytes_out = rolled;
                    }
                    if (steps_out) *steps_out = total_steps;
                    *out_val = VUNIT;
                    return yst;
                }
            }
        }
    }

    if (steps_out) *steps_out = total_steps;
    if (rem_bytes_out) *rem_bytes_out = ctx.slice_bytes;
    tl_last_copy_peak_work = ctx.peak_work;
    copy_ctx_free(&ctx);
    if (!yield_fn && dst == lm_thread.heap && ctx.slice_bytes > 0)
        sync_actor_bytes(dst, (int64_t)ctx.slice_bytes);
    *out_val = out;
    return LM_COPY_OK;
}

V lm_copy_to_heap_counted(LmHeap *dst, V v, size_t *nodes_out) {
    V out = VUNIT;
    (void)lm_copy_to_heap_sliced(dst, v, &out, nodes_out, NULL, NULL, NULL);
    return out;
}

static LmCopyStatus copy_uncharged_noop_yield(void *ud, V partial_root, size_t slice_bytes,
                                              int32_t reductions, bool ctx_spilled, bool ctx_heavy,
                                              bool more_work) {
    size_t *acc = (size_t *)ud;
    (void)partial_root;
    (void)reductions;
    (void)ctx_spilled;
    (void)ctx_heavy;
    (void)more_work;
    *acc += slice_bytes;
    return LM_COPY_OK;
}

V lm_copy_to_heap_uncharged(LmHeap *dst, V v, size_t *bytes_out) {
    V out = VUNIT;
    size_t acc = 0;
    size_t rem = 0;
    (void)lm_copy_to_heap_sliced(dst, v, &out, NULL, &rem, copy_uncharged_noop_yield, &acc);
    if (bytes_out)
        *bytes_out = acc + rem;
    return out;
}

V lm_copy_to_heap(LmHeap *dst, V v) {
    return lm_copy_to_heap_counted(dst, v, NULL);
}
