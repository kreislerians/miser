/* alloc.c -- The allocator: chunks, blocks, holes, and large objects.
 *
 * The heap is a set of 32 KB blocks of 128-byte lines, obtained from
 * the system in chunks. A thread allocates by bumping a pointer
 * through a hole, a run of free lines.
 * Conses live in cons blocks. An object too big for its small region's
 * current hole goes to the medium region, which reuses large enough
 * holes in partially used blocks before taking empty blocks, leaving
 * skipped smaller-hole blocks for small allocations. Objects of
 * LARGE-OBJECT-BYTES and up get their own reservation.
 *
 * A thread allocates in the global heap or, while one is installed, in a
 * local heap (heap.c). Each has blocks and large objects of its own. The
 * thread that holds a local heap refills its regions without the world
 * lock, which only taking blocks from the system's chunks needs.
 */

#include <stdlib.h>

#include "miser.h"

#define MIN_CHUNK_BYTES ((size_t)256 * 1024)
#define MAX_CHUNK_BYTES ((size_t)2 * 1024 * 1024)

void heap_init(void)
{
    memset(&vm.heap, 0, sizeof vm.heap);
    vm.heap.threshold = GC_MIN_THRESHOLD;
    vm.heap.growth = GC_MIN_GROWTH;
    vm.heap.parked_stack_threshold = GC_MIN_THRESHOLD;
}

void large_release(struct large *l)
{
    os_release((char *)l - l->cards, l->bytes);
}

static void free_large(struct large *l)
{
    while (l) {
        struct large *next = l->next;

        large_release(l);
        l = next;
    }
}

void heap_free(void)
{
    struct chunk *c = vm.heap.chunks;
    struct local_heap *h;

    while (c) {
        struct chunk *next = c->next;

        os_release(c->base, c->bytes);
        free(c);
        c = next;
    }
    free_large(vm.heap.global.large);
    for (h = vm.heaps; h; h = h->next) {
        free_large(h->space.large);
    }
    heaps_free();
    gc_free();
    heap_init();
}

/* The bytes of the blocks in use or kept committed, and of the large
 * objects: the memory that the heap holds, less the pages that sweeping
 * released inside partly used blocks. */
size_t heap_committed(void)
{
    struct chunk *c;
    struct large *l;
    struct local_heap *h;
    size_t page = os_page_size();
    size_t bytes = vm.heap.warm_blocks * BLOCK_BYTES;

    for (c = vm.heap.chunks; c; c = c->next) {
        uint64_t used = ~c->free;
        unsigned i, released, p;

        for (i = 0; i < c->nblocks; i++) {
            if (used >> i & 1) {
                /* Less the pages that a trim gave back. */
                released = ((struct block *)(c->base + (size_t)i * BLOCK_BYTES))->released;
                bytes += BLOCK_BYTES;
                for (p = 0; p < 8; p++) {
                    bytes -= (released >> p & 1) * page;
                }
            }
        }
    }
    for (l = vm.heap.global.large; l; l = l->next) {
        bytes += l->bytes;
    }
    for (h = vm.heaps; h; h = h->next) {
        bytes += atomic_load_explicit(&h->large_bytes, memory_order_relaxed);
    }
    return bytes;
}

void heap_reset_regions(struct thread *th)
{
    memset(&th->small, 0, sizeof th->small);
    memset(&th->medium, 0, sizeof th->medium);
    memset(&th->conses, 0, sizeof th->conses);
}

/* Reserve a chunk as large as the heap, between 256 KB and 2 MB, so
 * that a small heap grows in small steps. Fall back to smaller chunks
 * if address space is fragmented or tight. */
static struct chunk *new_chunk(void)
{
    struct chunk *c = malloc(sizeof *c);
    size_t align = os_page_size();
    size_t bytes = MIN_CHUNK_BYTES;
    size_t heap = 0;
    struct chunk *other;

    if (!c) {
        return 0;
    }
    if (align < BLOCK_BYTES) {
        align = BLOCK_BYTES;
    }
    for (other = vm.heap.chunks; other; other = other->next) {
        heap += other->bytes;
    }
    while (bytes < heap && bytes < MAX_CHUNK_BYTES) {
        bytes *= 2;
    }
    for (;; bytes /= 2) {
        c->base = os_reserve(bytes, align);
        if (c->base) {
            break;
        }
        if (bytes == MIN_CHUNK_BYTES) {
            free(c);
            return 0;
        }
    }
    c->bytes = bytes;
    c->nblocks = (unsigned)(bytes / BLOCK_BYTES);
    c->free = c->nblocks == 64 ? ~(uint64_t)0 : ((uint64_t)1 << c->nblocks) - 1;
    c->warm = 0;
    c->next = vm.heap.chunks;
    vm.heap.chunks = c;
    return c;
}

/* Take an unused block for kind, preferring already committed warm
 * blocks; 0 if there is none. */
static struct block *new_block(int kind)
{
    size_t page = os_page_size();
    struct chunk *c = 0;
    struct block *b;
    uint64_t avail;
    unsigned i = 0;

    if (vm.heap.warm_blocks) {
        for (c = vm.heap.chunks; c && !c->warm; c = c->next) {
        }
    }
    if (!c) {
        for (c = vm.heap.chunks; c && !c->free; c = c->next) {
        }
    }
    if (!c && !(c = new_chunk())) {
        return 0;
    }
    avail = c->warm ? c->warm : c->free;
    while (!(avail >> i & 1)) {
        i++;
    }
    b = (struct block *)(c->base + (size_t)i * BLOCK_BYTES);
    if (c->warm >> i & 1) {
        c->warm &= ~((uint64_t)1 << i);
        vm.heap.warm_blocks--;
    } else if (page <= BLOCK_BYTES) {
        if (os_commit(b, BLOCK_BYTES) != 0) {
            return 0;
        }
    } else {
        /* A page larger than a block, such as a 64 KB page, commits
         * neighboring blocks in the same page; mark free ones warm. */
        unsigned span = (unsigned)(page / BLOCK_BYTES);
        unsigned first = i - i % span, k;

        if (os_commit(c->base + (size_t)first * BLOCK_BYTES, page) != 0) {
            return 0;
        }
        for (k = first; k < first + span && k < c->nblocks; k++) {
            uint64_t bit = (uint64_t)1 << k;

            if (k != i && (c->free & bit) && !(c->warm & bit)) {
                c->warm |= bit;
                vm.heap.warm_blocks++;
            }
        }
    }
    c->free &= ~((uint64_t)1 << i);
    memset(b, 0, sizeof *b);
    b->kind = (unsigned char)kind;
    b->chunk = c;
    return b;
}


/* Whether the local heap h may claim that many bytes more. Another thread
 * can change the limit meanwhile. */
static int within_limit(const struct local_heap *h, size_t bytes)
{
    size_t limit = h->unlimited ? 0 : atomic_load_explicit(&h->limit, memory_order_relaxed);

    return !limit || (bytes <= limit && h->claimed <= limit - bytes);
}

/* A block for the local heap h, which th holds, or 0 if there is none or
 * it would pass the heap's limit. One that th has kept takes no lock. */
static struct block *new_local_block(struct thread *th, struct local_heap *h, int kind)
{
    struct block *b = th->stash;

    if (!within_limit(h, BLOCK_BYTES)) {
        return 0;
    }
    if (b) {
        th->stash = b->next;
        th->stashed--;
        b->next = 0;
        b->kind = (unsigned char)kind;
    } else {
        world_lock();
        b = new_block(kind);
        world_unlock();
    }
    if (b) {
        atomic_store_explicit(&b->heap, h, memory_order_relaxed);
        b->next_owned = h->blocks;
        h->blocks = b;
        h->claimed += BLOCK_BYTES;
    }
    return b;
}

/* Commit the pages that the hole [from, to) overlaps in one call.
 * Committing its already committed end pages preserves their contents. */
static int commit_lines(struct block *b, unsigned from, unsigned to)
{
    size_t page = os_page_size();
    size_t first = from * LINE_BYTES / page;
    size_t last = (to * LINE_BYTES - 1) / page;
    unsigned mask = (2u << last) - (1u << first);

    if (b->released & mask) {
        if (os_commit((char *)b + first * page, (last - first + 1) * page) != 0) {
            return -1;
        }
        b->released = (unsigned char)(b->released & ~mask);
    }
    return 0;
}

/* Collect if it is time; the caller holds the world lock. */
static void collect_if_due(struct thread *th)
{
    if (vm.heap.stress || vm.heap.global.allocated + vm.heap.shared >= vm.heap.threshold) {
        stop_world(th);
        gc_collect_due(th);
        start_world();
    }
}

/* Point r at the next hole of at least min_bytes in its block, in
 * another partial block of kind, or in a new block. Untouched partial
 * blocks whose holes are all smaller than a medium request stay on
 * small_partial for small allocations. Return 0, or -1 on OOM. The space
 * is that of the local heap h, or the global one if h is 0. */
static int next_hole(struct thread *th, struct region *r, struct space *space,
                     struct local_heap *h, int kind, size_t min_bytes)
{
    for (;;) {
        struct block *b = r->block;

        if (b) {
            unsigned from = r->line;

            while (from < LINES_PER_BLOCK) {
                unsigned to;

                while (from < LINES_PER_BLOCK && b->lines[from]) {
                    from++;
                }
                for (to = from; to < LINES_PER_BLOCK && !b->lines[to]; to++) {
                }
                if ((size_t)(to - from) * LINE_BYTES >= min_bytes) {
                    if (b->released && commit_lines(b, from, to) != 0) {
                        r->block = 0;
                        return -1;
                    }
                    /* No list holds the block that a region takes holes
                     * from, so the link is free for this one. */
                    if (!b->recent) {
                        b->recent = 1;
                        b->next = space->recent;
                        space->recent = b;
                    }
                    r->ptr = (uintptr_t)b + from * LINE_BYTES;
                    r->limit = (uintptr_t)b + to * LINE_BYTES;
                    r->line = to;
                    space->allocated += (size_t)(to - from) * LINE_BYTES;
                    return 0;
                }
                from = to;
            }
            if (r->line == FIRST_LINE && min_bytes > LINE_BYTES) {
                b->next = space->small_partial;
                space->small_partial = b;
            }
        }
        if (kind == BLOCK_OBJECTS && min_bytes <= LINE_BYTES && space->small_partial) {
            b = space->small_partial;
            space->small_partial = b->next;
        } else if (space->partial[kind]) {
            b = space->partial[kind];
            space->partial[kind] = b->next;
        } else if (!(b = h ? new_local_block(th, h, kind) : new_block(kind))) {
            r->block = 0;
            return -1;
        }
        r->block = b;
        r->line = FIRST_LINE;
    }
}

/* The bytes that a large object's cards take before its prefix. */
static size_t large_cards(size_t bytes)
{
    return (bytes / MISER_CARD_BYTES + WORD_BYTES) / WORD_BYTES * WORD_BYTES;
}

/* Whether a reservation for a large object of this size could exist. */
static int large_fits(size_t bytes)
{
    return bytes <= (size_t)PTRDIFF_MAX - sizeof(struct large) - large_cards(bytes) - os_page_size();
}

static value *alloc_large(struct space *space, struct local_heap *h, size_t bytes)
{
    size_t page = os_page_size();
    size_t cards = large_cards(bytes);
    size_t total;
    char *base;
    struct large *l;

    if (!large_fits(bytes)) {
        return 0;
    }
    total = (cards + sizeof(struct large) + bytes + page - 1) / page * page;
    if (h && !within_limit(h, total)) {
        return 0;
    }
    base = os_reserve(total, page);
    if (!base) {
        return 0;
    }
    if (os_commit(base, total) != 0) {
        os_release(base, total);
        return 0;
    }
    /* New pages are zero: the cards are clean, and it is not marked. */
    l = (struct large *)(base + cards);
    l->next = space->large;
    l->bytes = total;
    l->cards = cards;
    atomic_init(&l->heap, h);
    space->large = l;
    space->allocated += total;
    if (h) {
        h->claimed += total;
        atomic_fetch_add_explicit(&h->large_bytes, total, memory_order_relaxed);
    }
    return (value *)(l + 1);
}

/* Bump a region of th in the space for bytes, or make a large object. */
static value *take_from(struct thread *th, struct space *space, struct local_heap *h,
                        size_t bytes, int cons)
{
    struct region *r;

    if (!cons && bytes >= MISER_LARGE_OBJECT_BYTES) {
        return alloc_large(space, h, bytes);
    }
    r = cons ? &th->conses
        : bytes > LINE_BYTES && th->small.limit - th->small.ptr < bytes ? &th->medium : &th->small;
    if (r->limit - r->ptr >= bytes ||
        next_hole(th, r, space, h, cons ? BLOCK_CONSES : BLOCK_OBJECTS, bytes) == 0) {
        uintptr_t p = r->ptr;

        r->ptr = p + bytes;
        if (vm.heap.stress) {
            r->limit = r->ptr;
        }
        return (value *)p;
    }
    return 0;
}

/* Allocate in the global heap. Its slow path takes the world lock, since
 * its blocks are shared, and so stops if another thread is stopping the
 * world. If the OS refuses memory before the GC threshold, collect with
 * trimming and retry once before reporting exhaustion. */
static value *take(struct thread *th, size_t bytes, int cons)
{
    value *p;

    world_lock();
    world_yield(th);
    collect_if_due(th);
    p = take_from(th, &vm.heap.global, 0, bytes, cons);
    if (!p && large_fits(bytes)) {
        stop_world(th);
        gc_collect_trim(th);
        start_world();
        p = take_from(th, &vm.heap.global, 0, bytes, cons);
    }
    world_unlock();
    return p;
}

/* Whether h has allocated its threshold since its last collection, and as
 * much as that left live, so that the work of collecting a heap that grows
 * is proportional to what it allocates. */
static int is_due(const struct local_heap *h)
{
    size_t threshold = atomic_load_explicit(&h->threshold, memory_order_relaxed);

    return threshold && h->space.allocated >= threshold && h->space.allocated >= h->live;
}

/* Whether a collection of everything may free lines of h's blocks. */
static int has_shared(const struct local_heap *h)
{
    const struct block *b;

    for (b = h->blocks; b && !b->shared; b = b->next_owned) {
    }
    return b != 0;
}

void heap_count(struct thread *th)
{
    world_lock();
    world_yield(th);
    vm.heap.shared += th->uncounted;
    th->uncounted = 0;
    collect_if_due(th);
    world_unlock();
}

/* Allocate in the installed local heap. Its threshold and its limit call
 * for a collection of its local objects. The objects that the thread has
 * shared count towards a global collection, which is the only one to free
 * them, a block's worth at a time. */
static value *take_local(struct thread *th, size_t bytes, int cons)
{
    struct local_heap *h = th->heap;
    size_t before, least = bytes < BLOCK_BYTES ? BLOCK_BYTES : bytes;
    value *p;

    if (th->uncounted >= BLOCK_BYTES) {
        heap_count(th);
    }
    if (vm.heap.stress || is_due(h)) {
        gc_collect_heap(th, h);
    }
    before = h->space.allocated;
    p = take_from(th, &h->space, h, bytes, cons);
    if (!p && large_fits(bytes)) {
        gc_collect_heap(th, h);
        before = h->space.allocated;
        p = take_from(th, &h->space, h, bytes, cons);
        /* Other memory cannot help a heap that is at its limit, unless
         * shared objects that have died take up its blocks. */
        if (!p && (within_limit(h, least) || has_shared(h))) {
            gc_collect_all(th, 0);
            before = h->space.allocated;
            p = take_from(th, &h->space, h, bytes, cons);
        }
    }
    if (!p && th->unwinding) {
        h->unlimited = 1;
        p = take_from(th, &h->space, h, bytes, cons);
        h->unlimited = 0;
    }
    atomic_fetch_add_explicit(&vm.local_allocated, h->space.allocated - before,
                              memory_order_relaxed);
    atomic_store_explicit(&h->in_use, h->space.allocated, memory_order_relaxed);
    return p;
}

value *alloc_slow(struct thread *th, size_t bytes)
{
    return th->heap ? take_local(th, bytes, 0) : take(th, bytes, 0);
}

value *alloc_cons_slow(struct thread *th)
{
    return th->heap ? take_local(th, 2 * WORD_BYTES, 1) : take(th, 2 * WORD_BYTES, 1);
}

static value new_cons(struct thread *th, value a, value d)
{
    value *c = try_alloc_cons(th);

    if (!c) {
        handle_push(th, a);
        handle_push(th, d);
        c = alloc_cons_slow(th);
        handle_pop(th, 2);
        if (!c) {
            return 0;
        }
    }
    return init_cons(c, a, d);
}

value make_cons(struct thread *th, value a, value d)
{
    /* What has room is made without a collection. */
    value *cell = th->guard & GUARD_OBJECTS ? 0 : try_alloc_cons(th);

    if (cell) {
        return init_cons(cell, a, d);
    }
    if (th->guard & GUARD_OBJECTS) {
        heap_share_parts(th, &a, 1, d);
    }
    return new_cons(th, a, d);
}

value *dx_alloc_raw(struct thread *th, size_t words, value header)
{
    value *p = th->dxp;

    if (words > DX_MAX_OBJECT_WORDS) {
        return 0;
    }
    if ((size_t)(th->dx.fast - p) < words &&
        stack_reach(&th->dx, p, words) != STACK_OK) {
        return 0;
    }
    th->dxp = p + words;
    p[0] = header | HEADER_FLAG(MISER_FLAG_DX);
    return p;
}

value dx_make_cons(struct thread *th, value a, value d)
{
    value *p = th->dxp;

    if ((size_t)(th->dx.fast - p) < 3 &&
        stack_reach(&th->dx, p, 3) != STACK_OK) {
        return make_cons(th, a, d);
    }
    th->dxp = p + 3;
    return init_dx_cons(p, a, d);
}

static value finish_object(value *p, unsigned widetag, size_t words)
{
    struct shape s;
    size_t i;

    if (widetag == MISER_WIDETAG_TEMPLATE) {
        p[MISER_TEMPLATE_BYTECODE_LENGTH] = make_fixnum(0);
    }
    object_shape(p, &s);
    for (i = 1; i < s.tail_start; i++) {
        p[i] = i < 32 && ((s.tagged | s.weak) >> i & 1) ? vm.nil : 0;
    }
    for (i = s.tail_start; i < s.tail_end; i++) {
        p[i] = vm.nil;
    }
    if (s.tail_end < words && !(p[0] & HEADER_FLAG(MISER_FLAG_LARGE))) {
        memset(p + s.tail_end, 0, (words - s.tail_end) * WORD_BYTES);
    }
    switch (widetag) {
    case MISER_WIDETAG_WEAK_VECTOR:
        p[MISER_WEAK_VECTOR_DEAD_COUNT] = make_fixnum(0);
        break;
    case MISER_WIDETAG_TEMPLATE:
        p[MISER_TEMPLATE_FRAME_SIZE] = make_fixnum(0);
        p[MISER_TEMPLATE_BYTECODE_LENGTH] = make_fixnum(0);
        p[MISER_TEMPLATE_FLAGS] = make_fixnum(0);
        break;
    }
    return tag_pointer(p, widetag == MISER_WIDETAG_TEMPLATE ||
                              widetag == MISER_WIDETAG_CLOSURE ||
                              widetag == MISER_WIDETAG_FUNCALLABLE_INSTANCE
                          ? MISER_FUNCTION_LOWTAG : MISER_OBJECT_LOWTAG);
}

value alloc_object(struct thread *th, unsigned widetag, uint64_t info)
{
    unsigned flags = widetag == MISER_WIDETAG_STRING ? 1u << MISER_FLAG_ASCII : 0;
    value header = make_header(widetag, flags, info);
    size_t words = layout_words(widetag, info);
    value *p;

    if (!words || !(p = alloc_raw(th, words, header))) {
        return 0;
    }
    return finish_object(p, widetag, words);
}

value dx_alloc_object(struct thread *th, unsigned widetag, uint64_t info)
{
    unsigned flags = widetag == MISER_WIDETAG_STRING ? 1u << MISER_FLAG_ASCII : 0;
    value header = make_header(widetag, flags, info);
    size_t words = layout_words(widetag, info);
    value *p;

    if (!words) {
        return 0;
    }
    if (dx_eligible_widetag(widetag) && (p = dx_alloc_raw(th, words, header)) != 0) {
        return finish_object(p, widetag, words);
    }
    if (!(p = alloc_raw(th, words, header))) {
        return 0;
    }
    return finish_object(p, widetag, words);
}

value make_double(struct thread *th, double d)
{
    value v = flonum_encode(d);
    value *p;

    if (v) {
        return v;
    }
    p = alloc_raw(th, 2, make_header(MISER_WIDETAG_DOUBLE_FLOAT, 0, 0));
    if (!p) {
        return 0;
    }
    p[MISER_DOUBLE_FLOAT_BITS] = double_bits(d);
    return tag_pointer(p, MISER_OBJECT_LOWTAG);
}
