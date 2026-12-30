/* heap.c -- Local heaps: which stack uses which, the write barrier that
 * shares the objects that leave them, and the primitives.
 *
 * A MISER_WIDETAG_HEAP object, always in the global heap, points to a
 * struct local_heap on vm.heaps. A stack allocates in at most one local
 * heap at a time, whose regions its thread has meanwhile. It holds each
 * heap that one of its forms has entered until the form is left, also
 * while it allocates elsewhere or is suspended. The first stack to
 * allocate in a heap is its home until the stack ends, or until a
 * collection finds that it refers to none of the heap's local objects,
 * and no other stack can enter the heap meanwhile.
 *
 * An object is local to the heap that owns its block until it is shared.
 * Only the heap's home, its other local objects, and its HEAP object
 * refer to a local object, so the home's thread can collect them alone.
 * Whatever would break that shares the object first, and every local
 * object it refers to (gc_share): a store into an object that is not
 * local to the same heap, and anything that hands a value from one stack
 * to another, such as SWITCH-STACK. That happens before the reference
 * exists, so no other thread can be looking at those objects, and only
 * the home's thread reads or writes what records that they are shared.
 *
 * The messages sent to a local heap wait in a second one, its mailbox,
 * which no stack enters and which has no home: see SEND-MESSAGE below.
 */

#include <stdlib.h>
#include <string.h>

#include "miser.h"

/* Count bytes that local heaps allocated towards the next global
 * collection, since only that can free them now. The caller holds the
 * world lock. */
static void count_as_global(size_t bytes)
{
    vm.heap.global.allocated += bytes;
    atomic_fetch_sub_explicit(&vm.local_allocated, bytes, memory_order_relaxed);
}

/* Share v, a local object of h, whose home is the active stack. Return
 * true if it refers to an object on a dynamic-extent stack, since what
 * that one refers to is not shared by this. Add the bytes shared to
 * uncounted: only a global collection frees them now. */
static int share(struct local_heap *h, value v, size_t *uncounted)
{
    int dx;
    size_t bytes = gc_share(h, v, &dx);

    h->shares++;
    h->shared_bytes += bytes;
    *uncounted += bytes;
    return dx;
}

/* Whether v is an object on the dynamic-extent stack of the active stack. */
static int on_dx(const struct thread *th, value v)
{
    return in_dx_active(&th->dx, th->dxp, object_address(v));
}

/* Whether v is such an object, made since anything outside the stack
 * could last refer to one. */
static int dx_private(struct thread *th, value v)
{
    if (!on_dx(th, v)) {
        return 0;
    }
    /* What is gone has left its room to new objects. */
    if ((uintptr_t)th->heaps.dx_seen > (uintptr_t)th->dxp) {
        th->heaps.dx_seen = th->dxp;
    }
    return (uintptr_t)object_address(v) >= (uintptr_t)th->heaps.dx_seen;
}

/* Share v if it is a local object. Return true if v is on the active
 * stack's dynamic-extent stack, or now shared and referring to an object
 * on one: what such objects refer to is not shared by this. */
static int share_value(void *context, value v)
{
    struct thread *th = context;
    struct local_heap *h;

    if (!is_pointer(v)) {
        return 0;
    }
    if (on_dx(th, v)) {
        return 1;
    }
    h = local_heap(th->regs.base, v);
    return h && share(h, v, &th->uncounted);
}

/* Something outside the active stack can now refer to an object on its
 * dynamic-extent stack. Those objects have no mark to say which of them
 * that reaches, or which were here the last time, so share the local
 * objects that any of them refers to. */
static void share_dx(struct thread *th)
{
    gc_trace_dx(th, share_value, th);
    th->heaps.dx_seen = th->dxp;
}

/* Whether the current value of the symbol is a binding of the active
 * stack. The bindings of a main stack stay in effect while its fibers run. */
static int bound_here(const struct thread *th, value symbol)
{
    const value *p;
    unsigned index = tls_index(symbol);

    if (!index || th->tls[index] == MISER_NO_BINDING_MARKER) {
        return 0;
    }
    if (!th->fiber || th->fiber->main) {
        return 1;
    }
    for (p = th->binds.base; p < th->bsp; p += 2) {
        if (p[0] == symbol) {
            return 1;
        }
    }
    return 0;
}

/* Whether v is a number, which can be copied unnoticed. */
static int is_boxed_number(value v)
{
    unsigned w = is_headered(v) ? widetag_of(v) : 0;

    return w >= MISER_WIDETAG_DOUBLE_FLOAT && w <= MISER_WIDETAG_COMPLEX_DOUBLE_FLOAT;
}

/* Whether a reference from object, or from the value of the symbol object
 * if special, is one from the active stack itself. */
static int in_stack(struct thread *th, value object, int special)
{
    return special ? bound_here(th, object) : dx_private(th, object);
}

int heap_refuses(struct thread *th, value object, value v, int special)
{
    struct local_heap *h;

    /* Most often. */
    if (in_only_heap(th, object)) {
        return 0;
    }
    h = value_heap(v);
    if (!h) {
        /* An object on the dynamic-extent stack may hold local objects. */
        if (on_dx(th, v) && !in_stack(th, object, special) &&
            !local_heap(th->regs.base, object)) {
            share_dx(th);
        }
        return 0;
    }
    if (atomic_load_explicit(&h->home, memory_order_relaxed) != th->regs.base) {
        return 0;
    }
    if (value_heap(object) == h && is_unshared(object)) {
        return 0;
    }
    if (!is_unshared(v) || in_stack(th, object, special) || object == h->object) {
        return 0;
    }
    if (is_boxed_number(v)) {
        return 1;
    }
    if (share(h, v, &th->uncounted)) {
        share_dx(th);
    }
    return 0;
}

/* Copy the number v to the heap in which th allocates, or return 0. */
static value copy_number(struct thread *th, value v)
{
    size_t words = object_words(obj(v)), i;
    unsigned w = widetag_of(v);
    int has_parts = w == MISER_WIDETAG_RATIO || w == MISER_WIDETAG_COMPLEX_RATIONAL;
    value parts[2];
    value *p;

    if (has_parts) {
        for (i = 0; i < 2; i++) {
            parts[i] = obj(v)[1 + i];
            if (value_heap(parts[i]) && !(parts[i] = copy_number(th, parts[i]))) {
                handle_pop(th, (unsigned)i);
                return 0;
            }
            handle_push(th, parts[i]);
        }
    }
    p = alloc_raw(th, words, obj(v)[0] & ~HEADER_FLAG(MISER_FLAG_LARGE));
    if (has_parts) {
        handle_pop(th, 2);
    }
    if (!p) {
        return 0;
    }
    memcpy(p + 1, has_parts ? parts : obj(v) + 1, (words - 1) * WORD_BYTES);
    return tag_pointer(p, MISER_OBJECT_LOWTAG);
}

value heap_admit_pointer(struct thread *th, value object, value v, int special)
{
    value copy;

    if (!heap_refuses(th, object, v, special)) {
        return v;
    }
    handle_push(th, v);
    handle_push(th, object);
    heap_enter(th);
    copy = copy_number(th, v);
    heap_leave(th);
    handle_pop(th, 2);
    if (!copy) {
        heap_share(th, v);
        return v;
    }
    return copy;
}

void heap_share(struct thread *th, value v)
{
    if (th->guard && share_value(th, v)) {
        share_dx(th);
    }
}

void heap_share_stopped(value v)
{
    struct local_heap *h = value_heap(v);

    if (h && is_unshared(v)) {
        share(h, v, &vm.heap.shared);
    }
}

void heap_share_bindings(struct thread *th)
{
    const value *p;
    int dx = 0;

    for (p = th->binds.base; th->guard && p < th->bsp; p += 2) {
        dx |= share_value(th, th->tls[tls_index(p[0])]);
    }
    if (dx) {
        share_dx(th);
    }
}

/* Share v unless it can be part of an object in the heap where th
 * allocates. Return true if that object would refer to an object on the
 * active stack's dynamic-extent stack from outside the stack's heaps. */
static int share_part(struct thread *th, value v)
{
    struct local_heap *h;

    if (!is_pointer(v)) {
        return 0;
    }
    if (on_dx(th, v)) {
        return !th->heap;
    }
    h = local_heap(th->regs.base, v);
    return h && h != th->heap && share(h, v, &th->uncounted);
}

void heap_share_parts(struct thread *th, const value *v, size_t n, value extra)
{
    int dx = share_part(th, extra);
    size_t i;

    for (i = 0; i < n; i++) {
        dx |= share_part(th, v[i]);
    }
    if (dx) {
        share_dx(th);
    }
}

/* Work out what the stores and the new objects of the active stack must
 * check. */
static void set_guard(struct thread *th)
{
    const struct local_heap *h = th->heaps.home;

    th->guard = !h ? 0
                : h == th->heap && !h->next_at_home ? GUARD_STORES
                : GUARD_STORES | GUARD_OBJECTS;
}

/* Whether the active stack holds h. */
static int holds(const struct thread *th, const struct local_heap *h)
{
    return atomic_load(&h->holder) == th->regs.base;
}

/* Hold h for the active stack, or return 0 if a stack holds it. */
static int claim(struct thread *th, struct local_heap *h)
{
    const value *none = 0;

    return atomic_compare_exchange_strong(&h->holder, &none, th->regs.base);
}

static void unclaim(struct local_heap *h)
{
    atomic_store(&h->holder, 0);
}

/* Hold h for one more form of the active stack, or return 0 if another
 * stack holds it. */
static int hold(struct thread *th, struct local_heap *h)
{
    if (holds(th, h)) {
        h->depth++;
        return 1;
    }
    if (!claim(th, h)) {
        return 0;
    }
    h->depth = 1;
    h->next_held = th->heaps.held;
    th->heaps.held = h;
    return 1;
}

/* Take h, which the active stack holds, from the heaps that its forms have
 * entered. The stack goes on holding it. */
static void forget(struct thread *th, struct local_heap *h)
{
    struct local_heap **link = &th->heaps.held;

    while (*link && *link != h) {
        link = &(*link)->next_held;
    }
    if (*link) {
        *link = h->next_held;
    }
    h->next_held = 0;
    h->depth = 0;
}

/* A form of the active stack that entered h has been left. */
static void drop(struct thread *th, struct local_heap *h)
{
    if (h->depth > 1) {
        h->depth--;
    } else {
        forget(th, h);
        unclaim(h);
    }
}

/* The bytes of the regions that nothing has been allocated in. */
static size_t unused(const struct region *small, const struct region *medium,
                     const struct region *conses)
{
    return (small->limit - small->ptr) + (medium->limit - medium->ptr) +
           (conses->limit - conses->ptr);
}

/* Allocate in h, which th holds, or in the global heap if h is 0. */
static void use(struct thread *th, struct local_heap *h)
{
    struct regions *from = h ? &h->regions : &th->global;
    struct regions *to = th->heap ? &th->heap->regions : &th->global;

    if (h != th->heap) {
        to->small = th->small;
        to->medium = th->medium;
        to->conses = th->conses;
        if (th->heap) {
            atomic_store_explicit(&th->heap->in_use,
                                  th->heap->space.allocated -
                                      unused(&to->small, &to->medium, &to->conses),
                                  memory_order_relaxed);
        }
        th->small = from->small;
        th->medium = from->medium;
        th->conses = from->conses;
        memset(from, 0, sizeof *from);
        th->heap = h;
    }
}

void heap_enter(struct thread *th)
{
    th->entered_from = th->heap;
    th->entered = 1;
    use(th, 0);
}

void heap_leave(struct thread *th)
{
    if (th->entered) {
        th->entered = 0;
        use(th, th->entered_from);
    }
}

/* Let go of the heaps that a stack holds, none of which a thread
 * allocates in. */
static void release_held(struct heap_scope *scope)
{
    struct local_heap *h, *next;

    for (h = scope->held; h; h = next) {
        next = h->next_held;
        h->next_held = 0;
        h->depth = 0;
        unclaim(h);
    }
    scope->held = 0;
}

/* Forget the heaps of a stack that has ended. */
static void scope_ended(struct heap_scope *scope)
{
    struct local_heap *h, *next;

    release_held(scope);
    for (h = scope->home; h; h = next) {
        next = h->next_at_home;
        h->next_at_home = 0;
        atomic_store(&h->home, 0);
    }
    memset(scope, 0, sizeof *scope);
}

void heap_reset(struct thread *th)
{
    heap_leave(th);
    use(th, 0);
    release_held(&th->heaps);
    set_guard(th);
}

void heap_context_ended(struct context *c)
{
    c->heap = 0;
    scope_ended(&c->heaps);
}

void heap_switch(struct thread *th, struct context *from, struct context *to)
{
    struct local_heap *old = th->heap, *new = to ? to->heap : 0;

    /* The strings found in a heap must not be looked for once another
     * thread can collect it. */
    if (th->guard) {
        th->string_cache[0].string = th->string_cache[1].string = 0;
    }
    use(th, new);
    if (from) {
        from->heap = old;
        from->heaps = th->heaps;
    } else {
        scope_ended(&th->heaps);
    }
    memset(&th->heaps, 0, sizeof th->heaps);
    if (to) {
        th->heaps = to->heaps;
        to->heap = 0;
        memset(&to->heaps, 0, sizeof to->heaps);
    }
    set_guard(th);
}

/* Take the blocks and large objects of h from it, and give them to the
 * global heap, for which the caller holds the world lock. */
static void give(struct local_heap *h)
{
    struct block *b, *next;
    struct large *l;
    int k;

    for (k = 0; k < 3; k++) {
        for (b = k < 2 ? h->space.partial[k] : h->space.small_partial; b; b = next) {
            next = b->next;
            b->next = vm.heap.global.partial[b->kind];
            vm.heap.global.partial[b->kind] = b;
        }
    }
    while ((b = h->space.recent) != 0) {
        h->space.recent = b->next;
        b->next = vm.heap.global.recent;
        vm.heap.global.recent = b;
    }
    for (b = h->blocks; b; b = next) {
        next = b->next_owned;
        atomic_store_explicit(&b->heap, 0, memory_order_relaxed);
        block_unshare(b);
    }
    while ((l = h->space.large) != 0) {
        h->space.large = l->next;
        atomic_store_explicit(&l->heap, 0, memory_order_relaxed);
        l->next = vm.heap.global.large;
        vm.heap.global.large = l;
    }
    count_as_global(h->space.allocated + h->live);
    /* A minor collection frees nothing of what the heap's own kept. */
    vm.heap.promoted += h->live;
    memset(&h->space, 0, sizeof h->space);
    memset(&h->regions, 0, sizeof h->regions);
    h->blocks = 0;
    h->claimed = h->live = h->in_use = 0;
    h->last = 0;
    atomic_store(&h->large_bytes, 0);
    atomic_store(&h->messages, 0);
}

/* Remove the heaps that have ended from those of a stack. */
static void prune(struct heap_scope *scope)
{
    struct local_heap **link = &scope->home;

    while (*link) {
        if ((*link)->object) {
            link = &(*link)->next_at_home;
        } else {
            *link = (*link)->next_at_home;
        }
    }
    for (link = &scope->held; *link;) {
        if ((*link)->object) {
            link = &(*link)->next_held;
        } else {
            *link = (*link)->next_held;
        }
    }
}

/* Whether no stack but the active one can refer to h's local objects. */
static int is_private(const struct thread *th, const struct local_heap *h)
{
    const value *home = atomic_load(&h->home);

    return !home || home == th->regs.base;
}

/* End the heap, which th holds, giving what it has to the global heap.
 * If another stack is its home, that one may refer to its local objects,
 * which are global from now on, and its thread must not be telling them
 * from the shared ones meanwhile: the world stops for that, which can let
 * another thread's collection of everything run first. The heap's struct
 * stays until no thread can be looking at it. */
static void end_heap(struct thread *th, struct local_heap *h)
{
    int private = is_private(th, h);

    /* A heap that th alone can reach, and whose collection left nothing,
     * has nothing to give. */
    if (!private || h->blocks || h->space.large) {
        world_lock();
        if (!private) {
            stop_world(th);
            atomic_fetch_add(&vm.heaps_taken, 1);
        }
        give(h);
        if (!private) {
            start_world();
        }
        world_unlock();
    }
    word_store(&obj(h->object)[MISER_HEAP_CONTEXT], 0);
    word_store(&h->object, 0);
    if (atomic_load(&h->home) == th->regs.base) {
        prune(&th->heaps);
        set_guard(th);
    }
    unclaim(h);
}

void heaps_sweep(void)
{
    struct local_heap *h, *next, *last = 0;
    struct thread *t;
    struct fiber *f;
    int ended = 0;

    for (h = vm.heaps; h; h = h->next) {
        if (h->object && !gc_is_live(h->object)) {
            atomic_fetch_add(&vm.heaps_taken, 1);
            give(h);
            h->object = 0;
        }
        ended |= !h->object;
    }
    if (!ended) {
        return;
    }
    for (t = vm.threads; t; t = t->next) {
        prune(&t->heaps);
    }
    for (f = vm.fibers; f; f = f->next) {
        prune(&f->context.heaps);
    }
    for (h = vm.heaps; h; h = next) {
        next = h->next;
        if (h->object) {
            last = h;
            continue;
        }
        if (last) {
            last->next = next;
        } else {
            vm.heaps = next;
        }
        free(h);
    }
}

void heaps_free(void)
{
    struct local_heap *h, *next;

    for (h = vm.heaps; h; h = next) {
        next = h->next;
        free(h);
    }
    vm.heaps = 0;
}

/* Primitives. */

/* The first local heap turns on the checks in native code. */
static void note_first(struct thread *th)
{
    /* Only a stopped world sets it, so it does not change under a thread
     * that runs. */
    if (vm.local_heaps) {
        return;
    }
    world_lock();
    if (!vm.local_heaps) {
        stop_world(th);
        vm.local_heaps = 1;
#ifdef MISER_JIT
        jit_sweep(1, 0);
#endif
        start_world();
    }
    world_unlock();
}

/* What a mailbox allocates before a sender collects it, and what it keeps
 * at most when it is empty, until a collection of everything takes that
 * too. With less than two blocks, every allocation outside a region would
 * collect it. */
#define MAILBOX_THRESHOLD (2 * (size_t)BLOCK_BYTES)

/* MAKE-HEAP: (mailbox threshold limit). */
static int make_heap(struct thread *th, const value *args, value *result)
{
    struct local_heap *h;
    value v;

    if (args[1] != vm.nil && (!is_fixnum(args[1]) || fixnum_value(args[1]) < 0)) {
        return prim_type_error(th, args[1], MISER_CLASS_FIXNUM);
    }
    if (!is_fixnum(args[2]) || fixnum_value(args[2]) < 0) {
        return prim_type_error(th, args[2], MISER_CLASS_FIXNUM);
    }
    note_first(th);
    if (th->uncounted >= BLOCK_BYTES) {
        heap_count(th);
    }
    heap_enter(th);
    v = alloc_object(th, MISER_WIDETAG_HEAP, 0);
    heap_leave(th);
    if (!v || !(h = calloc(1, sizeof *h))) {
        return prim_heap_error(th, sizeof *h);
    }
    h->threshold = args[1] != vm.nil ? (size_t)fixnum_value(args[1])
                   : args[0] == vm.nil ? GC_MIN_THRESHOLD : MAILBOX_THRESHOLD;
    h->limit = (size_t)fixnum_value(args[2]);
    h->object = v;
    word_store(&obj(v)[MISER_HEAP_CONTEXT], (value)(uintptr_t)h);
    h->next = atomic_load(&vm.heaps);
    while (!atomic_compare_exchange_weak(&vm.heaps, &h->next, h)) {
    }
    /* Only a global collection frees it. */
    th->uncounted += sizeof *h;
    *result = v;
    return PRIM_OK;
}

/* Set *h to the local heap of the HEAP object v, or 0 if it has ended. */
static int find_heap(struct thread *th, value v, struct local_heap **h)
{
    if (!is_type(v, MISER_WIDETAG_HEAP)) {
        return prim_type_error(th, v, MISER_CLASS_T);
    }
    *h = heap_struct(v);
    return PRIM_OK;
}

/* Before the active stack, which holds h, allocates in it: become its
 * home if it has none. Return 0 if another stack is. */
static int settle(struct thread *th, struct local_heap *h)
{
    const value *home = atomic_load(&h->home);

    if (!home) {
        /* No store was checked while the stack was home to no heap. */
        if (!th->heaps.home) {
            th->heaps.dx_seen = th->dxp;
        }
        atomic_store(&h->home, th->regs.base);
        h->next_at_home = th->heaps.home;
        th->heaps.home = h;
    }
    return !home || home == th->regs.base;
}

/* Claim h if it is not 0 and no stack holds it. Return 1, or 0 having set
 * *result to the reason. */
static int claim_unused(struct thread *th, struct local_heap *h, value *result)
{
    if (h && !claim(th, h)) {
        *result = make_fixnum(MISER_HEAP_IN_USE);
        return 0;
    }
    if (h && h->object) {
        return 1;
    }
    *result = make_fixnum(MISER_HEAP_DEAD);
    if (h) {
        unclaim(h);
    }
    return 0;
}

/* Hold h for a form of the active stack that is about to allocate in it.
 * Return 0, or why it cannot. */
static int enter(struct thread *th, struct local_heap *h)
{
    int failure;

    if (!h) {
        return MISER_HEAP_DEAD;
    }
    if (!is_private(th, h) || !hold(th, h)) {
        return MISER_HEAP_IN_USE;
    }
    failure = !h->object ? MISER_HEAP_DEAD : !settle(th, h) ? MISER_HEAP_IN_USE : 0;
    if (failure) {
        drop(th, h);
    }
    return failure;
}

/* SWITCH-HEAP: (heap). */
static int switch_heap(struct thread *th, value v, value *result)
{
    struct local_heap *old = th->heap, *h = 0;
    int status = v == vm.nil ? PRIM_OK : find_heap(th, v, &h);
    int failure;

    if (status != PRIM_OK) {
        return status;
    }
    failure = v == vm.nil ? 0 : enter(th, h);
    if (failure) {
        *result = make_fixnum(failure);
        return PRIM_OK;
    }
    use(th, h);
    set_guard(th);
    *result = old ? old->object : vm.nil;
    return PRIM_OK;
}

/* LEAVE-HEAP: (heap). */
static int leave_heap(struct thread *th, value v, value *result)
{
    struct local_heap *left = th->heap, *h = 0;
    int status = v == vm.nil ? PRIM_OK : find_heap(th, v, &h);
    int failure = 0;

    if (status != PRIM_OK) {
        return status;
    }
    if (h && holds(th, h)) {
        /* It has no other home while the stack holds it. */
        settle(th, h);
    } else if (v != vm.nil && (failure = enter(th, h)) != 0) {
        h = 0;
    }
    use(th, h);
    if (left) {
        drop(th, left);
    }
    set_guard(th);
    *result = failure ? make_fixnum(failure) : vm.nil;
    return PRIM_OK;
}

/* Forget the DATA of the heap, if it owns it. */
static void clear_data(struct local_heap *h)
{
    value *data = &obj(h->object)[MISER_HEAP_DATA];

    if (value_heap(word_load(data)) == h) {
        word_store(data, vm.nil);
    }
}

/* RELEASE-HEAP: (heap). */
static int release_heap(struct thread *th, value v, value *result)
{
    struct local_heap *h;
    int status = find_heap(th, v, &h);

    if (status != PRIM_OK) {
        return status;
    }
    if (!h) {
        *result = vm.nil;
        return PRIM_OK;
    }
    if (holds(th, h)) {
        /* Only the form that entered it last may end it, and finds the
         * global heap current afterwards. */
        if (h != th->heap || h->depth != 1) {
            *result = make_fixnum(MISER_HEAP_IN_USE);
            return PRIM_OK;
        }
        use(th, 0);
        forget(th, h);
    } else if (!claim_unused(th, h, result)) {
        return PRIM_OK;
    }
    clear_data(h);
    if (is_private(th, h)) {
        gc_collect_heap(th, h);
    }
    end_heap(th, h);
    set_guard(th);
    *result = vm.t;
    return PRIM_OK;
}

/* COLLECT-HEAP: (heap). */
static int collect_heap(struct thread *th, value v, value *result)
{
    struct local_heap *h;
    int status = find_heap(th, v, &h);

    if (status != PRIM_OK) {
        return status;
    }
    if (h && !is_private(th, h)) {
        *result = vm.nil;
    } else if (h && holds(th, h)) {
        gc_collect_heap(th, h);
        *result = vm.t;
    } else if (claim_unused(th, h, result)) {
        *result = vm.nil;
        if (is_private(th, h)) {
            /* If the stack has nothing of the heap, it is free to go. */
            if (!gc_collect_heap(th, h) && atomic_load(&h->home)) {
                struct local_heap **link = &th->heaps.home;

                while (*link != h) {
                    link = &(*link)->next_at_home;
                }
                *link = h->next_at_home;
                h->next_at_home = 0;
                atomic_store(&h->home, 0);
                set_guard(th);
            }
            *result = vm.t;
        }
        unclaim(h);
    }
    return PRIM_OK;
}

/* Messages.
 *
 * The messages sent to a local heap wait in its mailbox, a heap that is
 * the home of no stack: its DATA is a list of them, and nothing else
 * refers to its objects. A sender holds the mailbox while it copies a
 * message into it, and the receiver while it copies one out into its own
 * heap, so neither allocates in the other's. The mailbox is collected
 * from its DATA, as any heap is, by a sender that finds it due. Only this
 * code handles its objects: a frame that referred to one would have to be
 * its home.
 *
 * Either copy can allocate, and so let a collection run, between any two
 * objects. Each new object is therefore complete at once, with a fixnum
 * in every word that has yet to refer to a copy, and is stored where a
 * collection finds it before the next is made. That collection may leave
 * the earlier copies old, so the stores into them are on record. */

/* How many objects a copy keeps track of in its own frame. */
#define COPY_INLINE 32

enum { COPY_OK, COPY_REFUSED, COPY_NO_MEMORY };

struct copy {
    struct thread *th;
    /* Copy its local objects; or, if 0, those of the heaps that the active
     * stack is home to, and what is on its dynamic-extent stack. */
    struct local_heap *from;
    value refuse;       /* NIL, or a vector of the layouts to stop at */
    int status;
    size_t bytes;       /* what could not be allocated */
    value *copies;      /* a hash table of pairs: an object, and its copy */
    size_t size, count; /* its pairs, a power of two, and those in use */
    value *pending;     /* the pairs whose copy has words to fill */
    size_t depth, room;
    value inline_copies[2 * COPY_INLINE];
    value inline_pending[2 * COPY_INLINE];
};

static void copy_begin(struct copy *c, struct thread *th, struct local_heap *from, value refuse)
{
    c->th = th;
    c->from = from;
    c->refuse = refuse;
    c->status = COPY_OK;
    c->bytes = 0;
    c->copies = c->inline_copies;
    c->size = COPY_INLINE;
    c->count = 0;
    c->pending = c->inline_pending;
    c->depth = 0;
    c->room = COPY_INLINE;
    memset(c->inline_copies, 0, sizeof c->inline_copies);
}

static void copy_end(struct copy *c)
{
    if (c->copies != c->inline_copies) {
        free(c->copies);
    }
    if (c->pending != c->inline_pending) {
        free(c->pending);
    }
}

static value copy_failed(struct copy *c, size_t bytes)
{
    c->status = COPY_NO_MEMORY;
    c->bytes = bytes;
    return make_fixnum(0);
}

/* The pair of v in a table of size pairs, or the free one where it goes. */
static value *copy_pair(value *copies, size_t size, value v)
{
    size_t i = (size_t)(((uint64_t)v >> 3) * UINT64_C(0x9E3779B97F4A7C15) >> 32) & (size - 1);

    while (copies[2 * i] && copies[2 * i] != v) {
        i = (i + 1) & (size - 1);
    }
    return copies + 2 * i;
}

/* Record the copy of v, which has words to fill if parts, in the free
 * pair found for v, and return it. */
static value copy_note(struct copy *c, value *pair, value v, value copy, int parts)
{
    if (2 * (c->count + 1) > c->size) {
        size_t size = 2 * c->size, i;
        value *copies = calloc(2 * size, sizeof *copies);

        if (!copies) {
            return copy_failed(c, 2 * size * sizeof *copies);
        }
        for (i = 0; i < c->size; i++) {
            if (c->copies[2 * i]) {
                pair = copy_pair(copies, size, c->copies[2 * i]);
                pair[0] = c->copies[2 * i];
                pair[1] = c->copies[2 * i + 1];
            }
        }
        if (c->copies != c->inline_copies) {
            free(c->copies);
        }
        c->copies = copies;
        c->size = size;
        pair = copy_pair(copies, size, v);
    }
    if (parts && c->depth == c->room) {
        size_t room = 2 * c->room;
        value *pending = malloc(2 * room * sizeof *pending);

        if (!pending) {
            return copy_failed(c, 2 * room * sizeof *pending);
        }
        memcpy(pending, c->pending, 2 * c->depth * sizeof *pending);
        if (c->pending != c->inline_pending) {
            free(c->pending);
        }
        c->pending = pending;
        c->room = room;
    }
    pair[0] = v;
    pair[1] = copy;
    c->count++;
    if (parts) {
        c->pending[2 * c->depth] = v;
        c->pending[2 * c->depth + 1] = copy;
        c->depth++;
    }
    return copy;
}

/* Whether word i of an object of shape s refers to an object. */
static int copy_refers(const struct shape *s, size_t i)
{
    return (i < 32 && ((s->tagged | s->weak) >> i & 1)) || (i >= s->tail_start && i < s->tail_end);
}

/* Make the copy of the object v where th allocates, and record it in the
 * free pair found for v. */
static value copy_object(struct copy *c, value *pair, value v)
{
    struct thread *th = c->th;
    const value *p = object_address(v);
    struct shape s;
    value *q;
    size_t i, end;
    int parts = 0;

    if (is_cons(v)) {
        if (!(q = try_alloc_cons(th)) && !(q = alloc_cons_slow(th))) {
            return copy_failed(c, 2 * WORD_BYTES);
        }
        return copy_note(c, pair, v, init_cons(q, make_fixnum(0), make_fixnum(0)), 1);
    }
    if (widetag_of(v) == MISER_WIDETAG_SYMBOL) {
        /* It is not interned, and only its name is its own. */
        value symbol = alloc_object(th, MISER_WIDETAG_SYMBOL, header_info(p[0]) & 0xFFFFFFFF);

        if (!symbol) {
            return copy_failed(c, MISER_SYMBOL_FIXED_WORDS * WORD_BYTES);
        }
        obj(symbol)[MISER_SYMBOL_VALUE] = MISER_UNBOUND_MARKER;
        obj(symbol)[MISER_SYMBOL_FUNCTION] = word_load(&vm.roots[MISER_ROOT_UNDEFINED_FUNCTION]);
        return copy_note(c, pair, v, symbol, 1);
    }
    object_shape(p, &s);
    q = alloc_raw(th, s.words,
                  p[0] & ~(HEADER_FLAG(MISER_FLAG_LARGE) | HEADER_FLAG(MISER_FLAG_DX)));
    if (!q) {
        return copy_failed(c, s.words * WORD_BYTES);
    }
    end = s.tail_end > 32 ? s.tail_end : 32;
    if (end > s.words) {
        end = s.words;
    }
    for (i = 1; i < end; i++) {
        if (copy_refers(&s, i)) {
            q[i] = make_fixnum(0);
            parts = 1;
        } else {
            q[i] = p[i];
        }
    }
    memcpy(q + end, p + end, (s.words - end) * WORD_BYTES);
    return copy_note(c, pair, v, tag_pointer(q, MISER_OBJECT_LOWTAG), parts);
}

/* Whether the structure v includes one of those that the copy stops at. */
static int copy_refuses(const struct copy *c, value v)
{
    value layout = obj(v)[MISER_STRUCTURE_INSTANCE_LAYOUT], inherits;
    const value *refuse = obj(c->refuse);
    size_t i, j;

    if (!is_type(layout, MISER_WIDETAG_STRUCTURE_INSTANCE) ||
        header_info(obj(layout)[0]) <= MISER_LAYOUT_INHERITS_SLOT) {
        return 1;
    }
    inherits = obj(layout)[MISER_STRUCTURE_INSTANCE_FIXED_WORDS + MISER_LAYOUT_INHERITS_SLOT];
    if (!is_type(inherits, MISER_WIDETAG_SIMPLE_VECTOR)) {
        return 1;
    }
    for (i = header_length(obj(inherits)[0]); i; i--) {
        for (j = header_length(refuse[0]); j; j--) {
            if (obj(inherits)[i] == refuse[j]) {
                return 1;
            }
        }
    }
    return 0;
}

/* What stands for v in the copy: v itself, or its copy. */
static value copy_value(struct copy *c, value v)
{
    struct thread *th = c->th;
    value *pair;

    if (!is_pointer(v) ||
        (c->from ? value_heap(v) != c->from : !local_heap(th->regs.base, v) && !on_dx(th, v))) {
        return v;
    }
    pair = copy_pair(c->copies, c->size, v);
    if (pair[0] == v) {
        return pair[1];
    }
    if (!c->from && !is_cons(v)) {
        unsigned w = widetag_of(v);

        if (w == MISER_WIDETAG_STRUCTURE_INSTANCE || w == MISER_WIDETAG_STANDARD_INSTANCE) {
            if (c->refuse != vm.nil &&
                (w == MISER_WIDETAG_STANDARD_INSTANCE || copy_refuses(c, v))) {
                c->status = COPY_REFUSED;
                return make_fixnum(0);
            }
        } else if (w > MISER_WIDETAG_COMPLEX_DOUBLE_FLOAT) {
            /* A function, a weak object, a pointer: it has no copy. */
            heap_share(th, v);
            return v;
        }
    }
    return copy_object(c, pair, v);
}

/* Fill the words of copy, the copy of v, that refer to objects. */
static void copy_fill(struct copy *c, value v, value copy)
{
    const value *p = object_address(v);
    value *q = object_address(copy);
    struct shape s;
    size_t i;

    if (is_cons(v)) {
        store_cons(&q[0], copy_value(c, p[0]));
        if (c->status == COPY_OK) {
            store_cons(&q[1], copy_value(c, p[1]));
        }
    } else if (widetag_of(v) == MISER_WIDETAG_SYMBOL) {
        store(q, MISER_SYMBOL_NAME, copy_value(c, p[MISER_SYMBOL_NAME]));
    } else {
        object_shape(p, &s);
        for (i = 1; i < s.words && (i < 32 || i < s.tail_end) && c->status == COPY_OK; i++) {
            if (copy_refers(&s, i)) {
                store(q, i, copy_value(c, p[i]));
            }
        }
    }
}

/* Copy v, and whatever it refers to that is to be copied, where th
 * allocates. The copy is in *root, which a collection must trace, from
 * its first object on: a word of a cons, if in_cons, or else a root.
 * Return the status. */
static int copy_graph(struct copy *c, value v, value *root, int in_cons)
{
    *root = copy_value(c, v);
    if (in_cons) {
        remember_cons(root);
    }
    while (c->status == COPY_OK && c->depth) {
        c->depth--;
        copy_fill(c, c->pending[2 * c->depth], c->pending[2 * c->depth + 1]);
    }
    copy_end(c);
    return c->status;
}

/* Hold the mailbox of the HEAP object v and return it, or 0 if it has
 * ended. A sender or its receiver holds it for as long as a copy takes.
 * That one may be waiting for a collection of everything, which in turn
 * waits for this thread to be safe, and can free a mailbox that has ended
 * while it is. */
static struct local_heap *hold_mailbox(struct thread *th, value v)
{
    struct local_heap *m;
    unsigned tries = 0;

    while ((m = heap_struct(v)) && !claim(th, m)) {
        if (++tries % 64 == 0) {
            enter_safe(th);
            os_thread_yield();
            leave_safe(th);
        }
    }
    if (m && !m->object) {
        unclaim(m);
        return 0;
    }
    return m;
}

/* SEND-MESSAGE: (heap mailbox object refuse). */
static int send_message(struct thread *th, const value *args, value *result)
{
    struct local_heap *h, *m, *old = th->heap;
    struct copy c;
    value *cell, *link;
    size_t taken;
    int status = find_heap(th, args[0], &h);

    if (status == PRIM_OK) {
        status = find_heap(th, args[1], &m);
    }
    if (status == PRIM_OK && args[3] != vm.nil && !is_type(args[3], MISER_WIDETAG_SIMPLE_VECTOR)) {
        status = prim_type_error(th, args[3], MISER_CLASS_T);
    }
    if (status != PRIM_OK) {
        return status;
    }
    *result = make_fixnum(MISER_HEAP_DEAD);
    if (!h || !(m = hold_mailbox(th, args[1]))) {
        return PRIM_OK;
    }
    if (!(h = heap_struct(args[0]))) {
        unclaim(m);
        return PRIM_OK;
    }
    /* The messages that wait for a heap can take as much memory as it. */
    atomic_store_explicit(&m->limit, atomic_load_explicit(&h->limit, memory_order_relaxed),
                          memory_order_relaxed);
    copy_begin(&c, th, 0, args[3]);
    use(th, m);
    if (!(cell = try_alloc_cons(th)) && !(cell = alloc_cons_slow(th))) {
        copy_failed(&c, 2 * WORD_BYTES);
    } else {
        /* The message is in the list while it is made, for a collection
         * of the mailbox to find. */
        link = m->last ? &object_address(m->last)[1] : &obj(args[1])[MISER_HEAP_DATA];
        word_store(link, init_cons(cell, vm.nil, vm.nil));
        if (m->last) {
            remember_cons(link);
        } else {
            remember(obj(args[1]), link);
        }
        /* Where the copy allocates, the world can stop, and a heap that
         * the stack is home to can end: its objects are global from then
         * on, and the rest of the message would refer to those that the
         * first part has copies of. So make the message again. */
        for (;;) {
            taken = atomic_load(&vm.heaps_taken);
            if (copy_graph(&c, args[2], &cell[0], 1) != COPY_OK ||
                taken == atomic_load(&vm.heaps_taken)) {
                break;
            }
            copy_begin(&c, th, 0, args[3]);
        }
        if (c.status == COPY_OK) {
            m->last = tag_pointer(cell, MISER_CONS_LOWTAG);
            atomic_fetch_add(&m->messages, 1);
        } else {
            word_store(link, vm.nil);
        }
    }
    use(th, old);
    unclaim(m);
    /* The heap that has no room is not the one the stack allocates in. */
    *result = c.status == COPY_NO_MEMORY ? make_fixnum((int64_t)c.bytes)
              : c.status == COPY_OK ? vm.t : vm.nil;
    return PRIM_OK;
}

/* RECEIVE-MESSAGE: (mailbox). */
static int receive_message(struct thread *th, value v, value *result)
{
    struct local_heap *m;
    struct copy c;
    value *root, head;
    int status = find_heap(th, v, &m);

    *result = MISER_UNBOUND_MARKER;
    if (status != PRIM_OK || !m || !atomic_load(&m->messages) || !(m = hold_mailbox(th, v))) {
        return status;
    }
    head = word_load(&obj(v)[MISER_HEAP_DATA]);
    if (!is_cons(head)) {
        unclaim(m);
        return PRIM_OK;
    }
    copy_begin(&c, th, m, vm.nil);
    handle_push(th, vm.nil);
    root = &th->handles[th->nhandles - 1];
    if (copy_graph(&c, object_address(head)[0], root, 0) == COPY_OK) {
        value rest = object_address(head)[1];

        *result = *root;
        store(obj(v), MISER_HEAP_DATA, rest);
        atomic_fetch_sub(&m->messages, 1);
        if (!is_cons(rest)) {
            m->last = 0;
            /* What is left of many messages is their memory, which would
             * stay until as many were sent again. */
            if (m->claimed > m->threshold) {
                gc_collect_heap(th, m);
            }
        }
    }
    handle_pop(th, 1);
    unclaim(m);
    return c.status == COPY_NO_MEMORY ? prim_heap_error(th, c.bytes) : PRIM_OK;
}

/* LOCAL-HEAP-STATISTICS: (heap). The heap's struct lasts for as long as
 * this thread does not stop. What another stack has left unused of the
 * heap's regions since it last took a hole counts as allocated. */
static int statistics(struct thread *th, value v, value *result)
{
    uint64_t words[10];
    struct local_heap *h;
    value vector;
    int status = find_heap(th, v, &h);
    size_t i;

    *result = vm.nil;
    if (status != PRIM_OK || !h) {
        return status;
    }
    words[2] = h == th->heap
                   ? h->space.allocated - unused(&th->small, &th->medium, &th->conses)
                   : atomic_load_explicit(&h->in_use, memory_order_relaxed);
    words[0] = h->total_allocated + words[2];
    words[1] = h->live;
    words[3] = h->claimed;
    words[4] = h->collections;
    words[5] = (uint64_t)h->gc_time;
    words[6] = h->shares;
    words[7] = h->shared_bytes;
    words[8] = h->threshold;
    words[9] = h->limit;
    vector = alloc_object(th, MISER_WIDETAG_SIMPLE_VECTOR, 10);
    if (!vector) {
        return prim_heap_error(th, 11 * WORD_BYTES);
    }
    for (i = 0; i < 10; i++) {
        obj(vector)[1 + i] = make_fixnum((int64_t)words[i]);
    }
    *result = vector;
    return PRIM_OK;
}

/* SET-HEAP-LIMITS: (heap threshold limit). */
static int set_limits(struct thread *th, const value *args, value *result)
{
    struct local_heap *h;
    int status = find_heap(th, args[0], &h), i;

    for (i = 1; status == PRIM_OK && i < 3; i++) {
        if (!is_fixnum(args[i]) || fixnum_value(args[i]) < 0) {
            status = prim_type_error(th, args[i], MISER_CLASS_FIXNUM);
        }
    }
    *result = vm.nil;
    if (status == PRIM_OK && h) {
        atomic_store_explicit(&h->threshold, (size_t)fixnum_value(args[1]), memory_order_relaxed);
        atomic_store_explicit(&h->limit, (size_t)fixnum_value(args[2]), memory_order_relaxed);
        *result = vm.t;
    }
    return status;
}

int heap_prim(struct thread *th, unsigned prim, value *args, value *result)
{
    struct local_heap *h;
    int status;

    switch (prim) {
    case MISER_PRIM_MAKE_HEAP:
        return make_heap(th, args, result);
    case MISER_PRIM_CURRENT_HEAP:
        *result = th->heap ? th->heap->object : vm.nil;
        return PRIM_OK;
    case MISER_PRIM_SWITCH_HEAP:
        return switch_heap(th, args[0], result);
    case MISER_PRIM_RELEASE_HEAP:
        return release_heap(th, args[0], result);
    case MISER_PRIM_COLLECT_HEAP:
        return collect_heap(th, args[0], result);
    case MISER_PRIM_OBJECT_HEAP:
        h = th->guard ? local_heap(th->regs.base, args[0]) : 0;
        *result = h ? h->object : vm.nil;
        return PRIM_OK;
    case MISER_PRIM_LOCAL_HEAP_STATISTICS:
        return statistics(th, args[0], result);
    case MISER_PRIM_SET_HEAP_LIMITS:
        return set_limits(th, args, result);
    case MISER_PRIM_SHARE_OBJECT:
        heap_share(th, args[0]);
        *result = args[0];
        return PRIM_OK;
    case MISER_PRIM_SEND_MESSAGE:
        return send_message(th, args, result);
    case MISER_PRIM_RECEIVE_MESSAGE:
        return receive_message(th, args[0], result);
    case MISER_PRIM_MESSAGE_COUNT:
        status = find_heap(th, args[0], &h);
        *result = make_fixnum(h ? (int64_t)atomic_load(&h->messages) : 0);
        return status;
    case MISER_PRIM_LEAVE_HEAP:
        return leave_heap(th, args[0], result);
    case MISER_PRIM_HEAPS_TAKEN:
        *result = make_fixnum((int64_t)atomic_load(&vm.heaps_taken));
        return PRIM_OK;
    default:
        return prim_type_error(th, make_fixnum(prim), MISER_CLASS_FIXNUM);
    }
}
