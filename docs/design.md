# The design of Miser

Miser is a self-hosting implementation of ANSI Common Lisp. Its compiler
targets a single bytecode register machine, favoring code density and
portability over execution speed. Generating bytecode requires no executable
memory.

An executable pairs a [virtual machine](../src/vm) (VM) with a *world*,
a saved Lisp heap with an entry function. The VM implements the
instruction set, memory management, and operating system interface in
ISO C11. The standard world contains the compiler, library, and debugger,
all written in Common Lisp. Only the VM is platform-specific. The same
release world runs on every supported platform.

## Functions and frames

[`compile` and `compile-file`](../src/compiler/compile-file.lisp)
share a compiler. [`eval`](../src/compiler/eval.lisp) handles simple
forms directly and compiles the rest.

The [front end](../src/compiler/convert.lisp) expands macros and resolves
lexical references. Lexical scope alone doesn't tell us which variables
a function must capture:

```lisp
(defun lookup (key alist)
  (labels ((scan (pairs)
             (when pairs
               (when (eq key (caar pairs))
                 (return-from lookup (cdar pairs)))
               (scan (cdr pairs)))))
    (scan alist))
  (error "No entry for ~S." key))
```

`scan` has just one call site in `lookup` and recurs only in tail
position. By default, [contification](../src/compiler/contify.lisp)
turns it into a loop in `lookup`'s frame. Although `key` is free in
`scan`, the loop reads it directly, and `return-from` becomes an
ordinary return.

With `(declare (optimize (debug 2)))` in `lookup`, `scan` gets its
own restartable frame. Its closure now captures `key` and an exit
point for `lookup`'s implicit block. The compiler must therefore decide
which functions share a frame before it
[analyzes captures and nonlocal exits](../src/compiler/analyze.lisp).

A *template* is a heap object holding bytecode, constants, and a frame
size. With nothing to capture, the compiler uses the template itself
as the function. Otherwise it pairs the template with a flat sequence
of captured values to make a closure. Closures that capture the same
assignable binding share a cell.

[Escape analysis](../src/compiler/dx.lisp) then decides which short-lived
objects — conses, `&rest` lists, closures, vectors, value cells, and
exit points — can live on a thread's dynamic-extent stack instead of the
heap. Keeping them on a separate stack preserves the register stack's
uniform tagged words and lets the collector walk active dynamic-extent
allocations directly while ignoring stale pointers left in dead frame
registers. Control-stack entries record the dynamic-extent pointer so
nonlocal exits reclaim it alongside dynamic bindings. Objects that do not
fit fall back to the heap.

## Calls and returns

The [code generator](../src/compiler/codegen.lisp) emits
[symbolic instructions](../src/compiler/instructions.lisp) that name
virtual registers. Before unrelated values can share a stack slot,
[type propagation](../src/compiler/type-propagation.lisp) follows
assignments and branches. Where paths meet, it keeps only facts true
on every incoming path. These facts select instructions, not storage
representations.

Before [warning about a type conflict](../src/compiler/type-conflicts.lisp),
the compiler checks whether the preceding tests rule out that path.
It never uses this narrower view to select instructions. Even a branch
that looks unreachable must contain valid bytecode.

The [allocator](../src/compiler/regalloc.lisp) assigns the registers
stack slots, letting the [assembler](../src/compiler/assemble.lisp)
use short encodings for low register numbers. An implicit accumulator
saves operand bytes and holds the primary return value. Additional
values go in a per-thread buffer.

For an ordinary call, the allocator reserves a frame header above the
values that must survive the call. The caller puts the arguments just
above the header. The [interpreter](../src/vm/interp.c) changes the
frame pointer, making the arguments the callee's first registers
without copying them or recursing in C.

The header holds the caller's function and two fixnums: the return
offset in its bytecode and the index of its frame. The collector can
therefore scan the entire register stack as tagged Lisp values without
stack maps.

On x86-64 and ARM64 the [JIT](../src/vm/jit.c) normally compiles hot
loops and function bodies from the same bytecode. Native code uses the
same tagged frames and bytecode return offsets. Both engines can keep
intermediate results unboxed. If a guard fails, the interpreter must
have the tagged inputs to the instruction it resumes. It can restart
a sequence only if doing so won't repeat an observable effect.

The VM never saves native code in a tape or world, so a world can move
between VMs [with and without a JIT](manual.md#just-in-time-compilation).

A tail call moves its arguments down and reuses the header, regardless
of the callee's identity or arity (at `debug` 0 and 1, direct tail
self-calls compile to backward jumps instead). The caller must keep its
frame if it has a dynamic binding to restore, a `catch` to honor, a
cleanup to run, or a live dynamic-extent allocation to reclaim.

At `debug` 2, for instance, the compiler wraps `scan`'s body in a
private `catch`, so each recursive call leaves a frame for the
[debugger](../src/conditions/frames.lisp). To restart a call, the
debugger throws a thunk to its `catch`. Ordinary unwinding runs the
intervening cleanups before the thunk calls `scan` again.

VM traps use the same calling convention. Knowing that two operands
are fixnums lets the compiler select a fixnum addition, but doesn't
imply that the sum is a fixnum. On overflow, the VM calls a
[Lisp handler](../src/numbers/arithmetic.lisp)
and resumes at the next instruction with a bignum in the accumulator.

Because Lisp calls do not recurse in C, a thread can swap the four
stacks and interpreter registers it runs on for another
[fiber](../src/vm/fiber.c)'s. A `stack` object wraps each fiber's
suspended context; `SWITCH-STACK` exchanges the active context, swaps
non-main special bindings in and out of the thread's TLS slots (leaving
the thread's own bindings in place underneath), and clears the native
return cache. The collector traces reachable parked stacks and reclaims
unreachable ones automatically, while `RELEASE-STACK` frees them
eagerly. `MISER-FIBER` is built on these primitives in Lisp.

## Tapes and worlds

`compile-file` writes a *tape* of instructions for extending a running
Lisp. A world starts one.

For a global call to `lookup`, the caller's constant pool holds the
symbol, not its current definition. The VM fetches the definition at
each call, except for direct self-calls optimized under CLHS 3.2.2.3
(tail self-calls and statically matched self-calls in general-entry
functions). That definition may predate an `ftype` proclamation, so the
caller checks the primary value before relying on its proclaimed type.

A tape identifies the symbol by package and name. The
[loader](../src/compiler/load.lisp) builds objects as it executes
top-level forms, so a `defpackage` can run before the loader interns
symbols in that package. It needs no compiler.

Creating a tree node can require its children, but initializing each
child can require its parent. For cycles like this, the
[tape writer](../src/compiler/tape.lisp) orders the creation forms from
`make-load-form` first, then places each initialization as early as its
dependencies allow. The loader saves these objects by number, off the
operand stack, so it can create them in a different order than it uses them.

The VM saves the objects reachable from the world's roots, including
the new entry function. Objects reachable only from the saving thread's
stacks are left behind. [Stripping](../src/ext/stripping.lisp) can
temporarily weaken the links from packages to symbols. Otherwise,
keeping `lookup`'s package would keep its definition even if nothing
called it. The [executable writer](../src/ext/executables.lisp) embeds
the new world in a copy of the running VM without invoking a linker.

## The mapped heap

Sharing a world across platforms requires more than portable bytecode.
Even on a 32-bit VM, [Lisp values](../src/vm/value.h) occupy tagged
64-bit little-endian words. [layout.lisp](../src/layout.lisp) defines
the object layouts and instruction set once, for both the compiler and
the VM's [generated headers](../tools/gen-headers.lisp). The VM checks
their fingerprint when loading a world.

Pointers are tagged machine addresses. When the
[image loader](../src/vm/image.c) maps the heap copy-on-write at its
preferred address, processes can share pages without any pointer
fixups. Mapping it elsewhere requires relocating the pointers.

The precise, nonmoving [mark-region collector](../src/vm/gc.c) stops
Lisp threads and marks the fixed-size *lines* occupied by live objects.
Within a heap block it can reclaim only whole lines, but it needs no
space for a second copy of the live heap.

Tracing the image on every collection would bring in pages the program
never uses. Only a store can make an image object point into the
dynamic heap. When `lookup` is redefined, for example, a
[write barrier](../src/vm/miser.h) marks the region of the image
(*card*) where the symbol now points to the new function. Ordinary
collections treat the image as live and scan only dirty cards for
such pointers. A full collection traces the image as well.

Most objects die soon after they are made, so retracing the whole heap
to free them wastes the work spent on the rest. Moving the survivors
elsewhere would change their addresses. Instead, a mark stays set until
a *major* collection clears them all, and a marked object counts as
*old*. A *minor* collection treats the old objects as live, like the
image. It marks the young objects reachable from the stacks and frees
the others. The same barrier finds the young objects that only old ones
refer to. Each heap block keeps cards in spare room in its header, and
a store into an old object dirties the card where the object starts.
Since that object's mark bit is there too, the collector finds every old
object on a dirty card without parsing the block. After any collection
the survivors are all old, so no heap card stays dirty.

Survivors stay where allocation put them, among the lines that it can
use again. The heap therefore grows by the lines that a minor collection
keeps, not by the bytes that it marks, and that is what counts toward
the next major collection.

## Local heaps

A fiber that serves one request rarely shares what it allocates.
Collecting its garbage shouldn't stop every thread, nor trace a cache
that the request only reads. A [local heap](../src/vm/heap.c) has blocks
of its own, so ownership is a property of an address: a block, or the
header of a large object, names its heap. Nothing moves and no object
grows a word. Switching heaps swaps the allocation regions of the thread,
so the native code that bumps a pointer is the same for both.

Collecting a heap alone is sound if its roots are known. They are one
stack's if no other stack and no object outside the heap refers into it.
The first stack to use a heap becomes its *home*, and no other stack can
enter the heap until that one has ended, or a collection finds that it
refers to nothing in it.

The write barrier sees to the objects. A program cannot be kept from
putting a local object in a table that outlives the request, and refusing
the store would turn every library with a cache into an error. The
barrier *shares* the object instead, as in Domani et al., "Thread-local
heaps for Java" (ISMM 2002). It marks the object, and every local object
that it refers to, in a bitmap that a block gets when its first object is
shared. A shared object stays where it is and is global in all but its
address. Collections of its heap take it to be live and do not trace it,
since it refers only to shared and global objects, and a major
collection frees it. Marking needs no synchronization: until the store
is made, only the home stack can reach the objects.

Handing a value to another stack shares it in the same way: the values of
a fiber switch, the function of a new fiber or thread, a foreign callback.
An object made while one heap is current from another's local objects,
such as a cons that `mapcar` makes in the global heap, has no store to
check, so making it shares them first. Boxed numbers have no identity to
preserve, and the barrier copies them to the global heap.

Most stores in a heap are into its own objects. A stack that is home to
one heap and allocates in it refers to no other heap's local objects, so
whatever it stores in a local object stays in the heap, and the barrier
need only look at the object stored into. Native code asks one shared
routine whether that object's block is the heap's and has shared nothing,
and calls into the VM for the rest.

Objects with dynamic extent are part of their stack, as its registers
are: storing a local object in one shares nothing, and a collection of
the heap takes what they refer to as roots. They have no bitmap, so when
a store or a hand-off lets anything outside the stack refer to one, the
barrier shares what every such object of the stack refers to, and from
then on what is stored in those.

A shared object pins the lines it occupies until a major collection
finds it dead. When a collection of the heap finds a block with nothing
but shared objects left, it hands the block to the global heap, and when
the heap ends, so do all its blocks that have any. A heap that shares
most of what it allocates is worse off than the global heap, so what is
known to outlive the heap is better allocated outside it to begin with.

A marked object is old, and a minor collection trusts that a store is on
record for every young object that an old one refers to. A collection of
one heap marks without looking outside the heap, so what it keeps cannot
count as old. It clears those marks again when it is done, and the next
minor collection traces the objects from their stack. Shared objects
keep their marks, since a collection of the heap never traces them. The
byte of a line tells a shared object from a marked one, and the heap's
own collections leave the lines of shared objects alone, so another
thread that stores into a shared object can tell that it is old while
the heap is being collected around it.

So a heap has one generation, and each collection of it traces all that
is live in it. A heap allocates at least as much as that before its next
collection, which keeps the tracing in proportion to the allocation, but
a heap with much long-lived data pays for all of it each time. Such data
is better made outside the heap.

A heap keeps no blocks in reserve. The blocks that a collection of it
empties go to the thread that collected it, up to a megabyte, and from
there to whichever of the thread's heaps next needs one. A thousand
fibers that wait hold what is live in their heaps and nothing else, and
taking a block takes no lock, so a heap can be made, filled, and released
for each request without contending with other threads.

A function of a heap gets native code once it is shared. A collection of
the heap frees local objects while other threads run, and only a stopped
world can discard native code, so code for a local function could outlive
it. A shared function is freed by a major collection, like any other.

Messages between heaps are copies, so that a request and its reply share
nothing. Each heap that is sent to has a *mailbox*: a second heap that no
stack is home to, whose only root is the list of its messages. The sender
copies a message into the mailbox and the receiver copies it out into its
own heap, each holding the mailbox for as long as its copy takes. Neither
allocates in the other's heap, and a sender never waits for the
receiver's collection. Copying once would take a heap for each message
that the receiver takes over whole, which costs a block per message; a
small message is copied twice in less time. A sender collects the mailbox
when it is due, and so does the receiver when it takes the last of many
messages. The mailbox has the limit of its heap, so the messages that
wait take no more memory than the heap may, and the sender of one too
many is told. If another thread ends a heap that the sender's stack still
refers to, the objects that the copy had yet to reach are global from
then on, and the message would hold some of them beside their copies: the
sender makes it again. The copier is in the VM and copies data by its
layout. It shares what has an identity or a state of its own, such as a
function or a weak object. Where the layout does not tell, as for an
instance of a class or a hash table, Lisp code first makes a copy in the
sender's heap that the VM can then treat as data.

A program that never makes a local heap pays almost nothing. The
[JIT](../src/vm/jit.c) emits the barrier only once the first heap exists,
after discarding older code, and even then a thread skips it while its
stack has used no heap. Where the runtime chooses a heap, as below, it
first reads a flag that the first heap sets: switching heaps around each
growth of a string stream took a program without heaps 16% more
instructions to write its strings.

The runtime's own structures need little care. A cache entry or a record
that the runtime makes while a local heap is current is shared when it is
stored, like any other object. The runtime chooses the heap itself in two
cases ([`with-global-heap`](../src/kernel/heaps.lisp), `with-heap-of`).
One is where it allocates as much as a structure is large: the vectors of
a hash table, an adjustable array, or a string builder that grows, and
the lists of finalizers and timeouts when they are rebuilt. Shared, they
would pin most of a request's heap. The other is where what it makes
belongs to every thread and is made under a global lock, or holds a
resource of the operating system: interned symbols, streams on
descriptors, and the records of fibers and threads. Definitions are not
among these. The lock that serializes them also covers the first call of
a generic function on a new class, and allocating outside the heap there
would share the caller's arguments. `load` in a local heap shares the
definitions, a small part of what it allocates, and the rest is collected
with the heap.

## Building the first world

The [host Lisp](../src/bootstrap/host.lisp), SBCL or Clozure CL, loads
Miser's reader and compiler from source. Miser's reader then reads the
target sources, including its own, and the compiler translates them to
tapes. A separate
[compilation environment](../src/bootstrap/xc-environment.lisp) lets
the host run macro expanders without substituting its own macros for
Miser's.

[Genesis](../src/bootstrap/genesis.lisp) reuses the tape loader to
build a simulated heap. It creates packages and installs functions
without executing target bytecode. The *cold world* it writes has an
entry function that runs the remaining load-time forms in order.
The release build runs it once on the VM and saves the initialized
world. [Process initialization](../src/kernel/system.lisp) supplies
the standard streams and platform features at startup.

The two hosts must produce identical tapes and cold worlds. In the
[self-hosting build](../tools/self-host.lisp), the cross-compiled world
must reproduce itself byte for byte.
